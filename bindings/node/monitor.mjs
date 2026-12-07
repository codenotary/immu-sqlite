// SPDX-License-Identifier: AGPL-3.0-only
// In-app probe for immu-monitor (monitor/README.md).
//
//   import { monitor } from "immu-sqlite/monitor";
//   const db = new DatabaseSync("app.sqlite", { allowExtension: true });
//   load(db);
//   monitor(db, { name: "api" });   // once per connection
//
// It wraps the connection's exec() and prepare() and counts, per second:
// statements, rows, transactions (BEGIN/COMMIT/ROLLBACK and autocommit
// writes), the time spent in BEGIN (lock wait), COMMIT and checkpoints, and
// SQLITE_BUSY errors. Once a second it sends one JSON datagram to the
// monitor (UDP, localhost:7071 by default) and never waits for an answer:
// with no monitor running, the datagram is dropped and the app is unchanged.
// It writes nothing to the database and changes no setting; it reads the
// connection's pragmas once, at start, to report them.
//
// Works with node:sqlite DatabaseSync; any object with exec() and prepare()
// returning statements with run/get/all/iterate (better-sqlite3) also works.
import dgram from "node:dgram";

const now = () => performance.now();

// Per-interval latency samples: count, sum, max and a bounded sample for p99.
class Lat {
  constructor() { this.reset(); }
  reset() { this.n = 0; this.sum = 0; this.max = 0; this.s = []; }
  add(ms) {
    this.n++; this.sum += ms; if (ms > this.max) this.max = ms;
    if (this.s.length < 2000) this.s.push(ms); else { const j = Math.floor(Math.random() * this.n); if (j < 2000) this.s[j] = ms; } // reservoir
  }
  out() {
    if (!this.n) return { n: 0 };
    const s = this.s.slice().sort((a, b) => a - b), q = (p) => s[Math.min(s.length - 1, Math.floor(p * s.length))];
    return { n: this.n, avg: this.sum / this.n, p50: q(0.5), p99: q(0.99), max: this.max };
  }
}

function kind(sql) {
  const m = /^\s*(?:--[^\n]*\n\s*)*([A-Za-z]+)(?:\s+([A-Za-z]+))?(?:\s+([A-Za-z_]+))?/.exec(sql);
  if (!m) return "other";
  const k = m[1].toUpperCase(), k2 = (m[2] || "").toUpperCase();
  if (k === "BEGIN") return "begin";
  if (k === "COMMIT" || k === "END") return "commit";
  if (k === "ROLLBACK") return k2 === "TO" ? "other" : "rollback";
  if (k === "SELECT" || k === "VALUES") return /\bimmu_(verifiable|state|export|latest_claim|proof)/i.test(sql) ? "publish" : "read";
  if (k === "WITH") return /\b(INSERT|UPDATE|DELETE|REPLACE)\b/i.test(sql) ? "write" : "read";
  if (k === "INSERT" || k === "UPDATE" || k === "DELETE" || k === "REPLACE" || k === "UPSERT") return "write";
  if (k === "PRAGMA" && /wal_checkpoint/i.test(sql)) return "checkpoint";
  return "other";
}

const BUSY = 5, LOCKED = 6;

export function monitor(db, opts = {}) {
  const host = opts.host || process.env.IMMU_MONITOR_HOST || "127.0.0.1";
  const port = +(opts.port || process.env.IMMU_MONITOR_PORT || 7071);
  const interval = opts.intervalMs || 1000;
  const id = `${process.pid}:${opts.name || "db"}:${Math.random().toString(36).slice(2, 6)}`;
  const c = { reads: 0, writes: 0, rows_read: 0, rows_written: 0, tx: 0, commits: 0, rollbacks: 0, autocommit_writes: 0,
    busy: 0, errors: 0, publish: 0, checkpoints: 0 };
  const lat = { read: new Lat(), write: new Lat(), begin: new Lat(), commit: new Lat(), checkpoint: new Lat(), publish: new Lat(), tx: new Lat() };
  let txStart = 0; // when the open transaction began (0: none)
  let settingsDirty = false;
  const inTx = () => (typeof db.isTransaction === "boolean" ? db.isTransaction : txStart > 0);

  function settings() {
    const p = (q) => { try { const r = origPrepare.call(db, q.endsWith(")") ? `SELECT ${q}` : `PRAGMA ${q}`).get(); return r ? Object.values(r)[0] : null; } catch { return null; } };
    const s = { journal_mode: p("journal_mode"), synchronous: p("synchronous"), wal_autocheckpoint: p("wal_autocheckpoint"),
      temp_store: p("temp_store"), busy_timeout: p("busy_timeout"), page_size: p("page_size"), cache_size: p("cache_size") };
    try { s.immu = !!origPrepare.call(db, "SELECT 1 FROM sqlite_master WHERE name = '_immu_tx'").get(); } catch { s.immu = false; }
    s.sqlite_version = p("sqlite_version()") ?? null;
    return s;
  }

  // Runs one call, timing it and classifying it by its SQL.
  function track(sql, fn) {
    const k = kind(sql), was = inTx(), t = now();
    if (k === "other" && /^\s*PRAGMA\s+[\w.]+\s*=/i.test(sql)) settingsDirty = true; // re-read at the next send
    let r;
    try { r = fn(); }
    catch (e) {
      const code = e.errcode & 0xff;
      if (code === BUSY || code === LOCKED) c.busy++; else c.errors++;
      if (k === "begin") lat.begin.add(now() - t); // lock wait that ended in SQLITE_BUSY
      throw e;
    }
    const ms = now() - t;
    switch (k) {
      case "begin": lat.begin.add(ms); txStart = Date.now(); break;
      case "commit": lat.commit.add(ms); c.commits++; c.tx++; if (txStart) lat.tx.add(Date.now() - txStart); txStart = 0; break;
      case "rollback": c.rollbacks++; txStart = 0; break;
      case "read": c.reads++; lat.read.add(ms); if (Array.isArray(r)) c.rows_read += r.length; else if (r) c.rows_read++; break;
      case "publish": c.publish++; lat.publish.add(ms); break;
      case "checkpoint": c.checkpoints++; lat.checkpoint.add(ms); break;
      case "write":
        c.writes++; lat.write.add(ms); c.rows_written += (r && typeof r.changes === "number" ? r.changes : 0);
        if (!was) { c.autocommit_writes++; c.tx++; c.commits++; lat.commit.add(ms); }
        break;
    }
    return r;
  }

  const origExec = db.exec, origPrepare = db.prepare;
  db.exec = function (sql) {
    // exec may hold several statements; classify by the first and count the rest as other.
    return track(sql, () => origExec.call(db, sql));
  };
  db.prepare = function (sql, ...rest) {
    const st = origPrepare.call(db, sql, ...rest);
    for (const m of ["run", "get", "all", "iterate"]) {
      const f = st[m];
      if (typeof f !== "function") continue;
      // iterate stays lazy: it is counted, and timed only up to the first row.
      if (m === "iterate") st[m] = function (...a) { return track(sql, () => f.apply(st, a)); };
      else st[m] = function (...a) { return track(sql, () => f.apply(st, a)); };
    }
    return st;
  };

  const sock = dgram.createSocket("udp4");
  sock.on("error", () => {});
  sock.unref();
  let set = settings(), ticks = 0, last = now();
  const timer = setInterval(() => {
    if (++ticks % 30 === 0 || settingsDirty) { set = settings(); settingsDirty = false; } // settings can change at run time
    const t = now(), secs = (t - last) / 1000; last = t;
    const msg = { v: 1, id, name: opts.name || "db", pid: process.pid, secs, settings: set, counts: { ...c },
      lat: Object.fromEntries(Object.entries(lat).map(([k, l]) => [k, l.out()])),
      open_tx_ms: txStart && inTx() ? Date.now() - txStart : 0, mem: process.memoryUsage().rss };
    for (const k in c) c[k] = 0;
    for (const l of Object.values(lat)) l.reset();
    const b = Buffer.from(JSON.stringify(msg));
    sock.send(b, port, host, () => {});
  }, interval);
  timer.unref();

  return {
    id,
    stop() { clearInterval(timer); db.exec = origExec; db.prepare = origPrepare; try { sock.close(); } catch {} },
  };
}
