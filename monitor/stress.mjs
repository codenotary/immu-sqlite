#!/usr/bin/env node
// SPDX-License-Identifier: AGPL-3.0-only
// Stress scenarios for SQLite and immu-sqlite, watched by immu-monitor.
// Each role is its own process with the monitor probe, so a crash scenario
// can kill -9 a writer for real. At the end the database is checked:
//   contract   every committed ledger transaction is exactly one ledger tx
//              (ledger head growth = writer commits + schema changes, within
//              the commits a kill left uncertain)
//   audit      immu_audit finds nothing, immu_check reports nothing
//   integrity  PRAGMA integrity_check is ok
//   proofs     every transaction proof the publishers asked for verified,
//              each from the publisher's previous trusted state
//
//   node monitor/stress.mjs --db FILE --seconds 300 [--scenario NAME | options] [--out result.json]
//   FILE is created new; an existing FILE is deleted only with --overwrite.
//
// Options (a scenario sets them; flags override): --writers N --rate TXS
// (per writer, 0 = as fast as possible) --rows N (rows per transaction)
// --readers N --long-reader SECONDS (hold a read transaction that long, every
// 2x that) --publishers N --schema-every SECONDS --kill-every SECONDS
// --setup default|note --index 0|1 --plain --oversize (one 1,025-row
// transaction that must be refused).
// Checkpoint policy (setup note, operating notes §2 and §3): --ckpt-timeout MS
// is the busy timeout of the RESTART checkpoint (default 10000; a RESTART that
// times out is retried on the next tick); --pause-above MIB pauses every
// writer while the WAL in use is above MIB, until a RESTART succeeds
// (default 0, off).
import { fork } from "node:child_process";
import { DatabaseSync } from "node:sqlite";
import { fileURLToPath } from "node:url";
import { dirname, join, resolve } from "node:path";
import fs from "node:fs";
import { load } from "../bindings/node/index.mjs";
import { monitor } from "../bindings/node/monitor.mjs";

const ROOT = join(dirname(fileURLToPath(import.meta.url)), "..");
const EXT = process.env.IMMU_SQLITE_EXT || join(ROOT, "build/dist/immu." + (process.platform === "darwin" ? "dylib" : "so"));
const WAL_BOUND = 64 * 1024 * 1024;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const LEDGER = "stress";

export const SCENARIOS = {
  "w4-default": { writers: 4, rate: 0, rows: 3, readers: 2, publishers: 1, setup: "default" },
  "w4-note": { writers: 4, rate: 0, rows: 3, readers: 2, publishers: 1, setup: "note" },
  "w1-note": { writers: 1, rate: 0, rows: 3, readers: 2, publishers: 1, setup: "note" },
  "w8-note-batch": { writers: 8, rate: 0, rows: 50, readers: 2, publishers: 1, setup: "note" },
  "w16-note": { writers: 16, rate: 20, rows: 3, readers: 4, publishers: 2, setup: "note" },
  "long-reader": { writers: 2, rate: 0, rows: 5, readers: 1, longReader: 20, publishers: 1, setup: "note" },
  "crash": { writers: 4, rate: 30, rows: 3, readers: 1, publishers: 1, killEvery: 20, setup: "note" },
  "schema": { writers: 2, rate: 30, rows: 3, readers: 1, publishers: 1, schemaEvery: 30, setup: "note" },
  "noindex": { writers: 4, rate: 0, rows: 3, readers: 2, publishers: 1, setup: "note", index: 0 },
  "plain": { writers: 4, rate: 0, rows: 3, readers: 2, publishers: 0, setup: "note", plain: true },
  "oversize": { writers: 2, rate: 20, rows: 3, readers: 0, publishers: 1, setup: "note", oversize: true },
};

function open(file, o, name) {
  const db = new DatabaseSync(file, { allowExtension: !o.plain });
  if (!o.plain) load(db, EXT);
  db.exec("PRAGMA busy_timeout = 10000; PRAGMA journal_mode = WAL; PRAGMA synchronous = FULL");
  if (process.platform === "darwin") db.exec("PRAGMA fullfsync = ON; PRAGMA checkpoint_fullfsync = ON");
  if (o.setup === "note") db.exec("PRAGMA wal_autocheckpoint = 0; PRAGMA temp_store = MEMORY");
  if (name) monitor(db, { name });
  return db;
}
const headTx = (db) => { const r = db.prepare("SELECT hex(immu_head()) AS h").get(); return parseInt(r.h.slice(0, 16), 16); };
const stateTx = (st) => { const b = Buffer.from(st); let i = 0; const rv = () => { let r = 0, s = 0, x; do { x = b[i++]; r += (x & 0x7f) * 2 ** s; s += 7; } while (x & 0x80); return r; };
  while (i < b.length) { const k = rv(), f = Math.floor(k / 8), wt = k & 7; if (wt === 0) { const v = rv(); if (f === 2) return v; } else if (wt === 2) { const n = rv(); i += n; /* not i += rv(): that reads i before rv() moves it */ } else if (wt === 1) i += 8; else if (wt === 5) i += 4; else return 0; } return 0; };

// ---------------------------------------------------------------- roles (child processes)

async function role(r) {
  const o = r.o, db = open(o.file, o, `${r.role}-${r.id}`);
  const send = (m) => process.send?.(m);
  let stop = false;
  process.on("message", (m) => { if (m === "stop") stop = true; });
  let paused = false;
  process.on("message", (m) => { if (m === "pause") paused = true; else if (m === "resume") paused = false; });
  const items = ["aspirin", "ibuprofen", "insulin", "morphine", "amoxicillin", "statin", "salbutamol"];
  if (r.role === "writer") {
    const ins = db.prepare("INSERT INTO orders (writer, item, qty, note) VALUES (?, ?, ?, ?)");
    const upd = db.prepare("UPDATE orders SET qty = qty + 1 WHERE id = ?");
    const del = db.prepare("DELETE FROM orders WHERE id = ?");
    let next = performance.now(), n = 0;
    while (!stop) {
      if (paused) { while (paused && !stop) await sleep(5); next = performance.now(); if (stop) break; }
      if (o.rate) { next += 1000 / o.rate; const w = next - performance.now(); if (w > 0) await sleep(w); else next = performance.now(); }
      else if (++n % 50 === 0) await sleep(0); // let IPC in
      try {
        const tw = performance.now();
        db.exec("BEGIN IMMEDIATE");
        const wait = performance.now() - tw;
        for (let i = 0; i < o.rows; i++) ins.run(r.id, items[(Math.random() * items.length) | 0], 1 + ((Math.random() * 9) | 0), "x".repeat(20 + ((Math.random() * 60) | 0)));
        const maxId = db.prepare("SELECT max(id) AS m FROM orders").get().m || 1;
        if (Math.random() < 0.3) upd.run(1 + Math.floor(Math.random() * maxId));
        if (Math.random() < 0.05) del.run(1 + Math.floor(Math.random() * maxId));
        send({ t: "inflight", v: 1 });
        db.exec("COMMIT");
        send({ t: "commit", w: Math.round(wait) });
      } catch (e) {
        if (db.isTransaction) try { db.exec("ROLLBACK"); } catch {}
        send({ t: "inflight", v: 0 });
        send({ t: "error", code: e.errcode, msg: String(e.message).slice(0, 200) });
        await sleep(5);
      }
    }
  } else if (r.role === "reader") {
    const get = db.prepare("SELECT * FROM orders WHERE id = ?");
    const scan = db.prepare("SELECT item, count(*) AS n, sum(qty) AS q FROM orders WHERE id > ? GROUP BY item");
    let holdNext = Date.now() + (o.longReader || 0) * 1000;
    while (!stop) {
      try {
        if (o.longReader && Date.now() >= holdNext) {
          db.exec("BEGIN"); scan.all(0); // a read transaction: its snapshot stops checkpoints from finishing
          const until = Date.now() + o.longReader * 1000;
          while (!stop && Date.now() < until) { get.get(1 + Math.floor(Math.random() * 1000)); await sleep(50); }
          db.exec("COMMIT"); holdNext = Date.now() + o.longReader * 2000; send({ t: "held" });
        }
        const m = db.prepare("SELECT max(id) AS m FROM orders").get().m || 1;
        get.get(1 + Math.floor(Math.random() * m));
        if (Math.random() < 0.05) scan.all(Math.max(0, m - 500));
      } catch (e) { send({ t: "error", code: e.errcode, msg: String(e.message).slice(0, 200) }); }
      await sleep(10);
    }
  } else if (r.role === "publisher") {
    let trusted = null, since = 0;
    while (!stop) {
      try {
        const head = headTx(db);
        if (head > 1) {
          const tx = Math.max(since + 1 > head ? head : since + 1, head - Math.floor(Math.random() * 50));
          const vtx = db.prepare("SELECT immu_verifiable_tx(?, ?) AS p").get(BigInt(tx), BigInt(Math.min(since, tx))).p;
          const st = db.prepare("SELECT immu_verify_tx(?, ?, ?) AS s").get(vtx, JSON.stringify({ db: LEDGER, tx }), trusted).s;
          if (st) { if (stateTx(st) >= since) { trusted = st; since = stateTx(st); } send({ t: "verified" }); }
          else send({ t: "verify_failed", tx, since });
          if (Math.random() < 0.2) db.prepare("SELECT immu_state('unsigned') AS s").get();
        }
      } catch (e) { send({ t: "error", code: e.errcode, msg: String(e.message).slice(0, 200) }); }
      await sleep(100);
    }
  } else if (r.role === "schema") {
    let k = 0;
    while (!stop) {
      await sleep(o.schemaEvery * 1000);
      if (stop) break;
      try { db.prepare("SELECT immu_alter('orders', ?) AS t").get(`ALTER TABLE orders ADD COLUMN extra${++k} TEXT`); send({ t: "schema" }); }
      catch (e) { send({ t: "error", code: e.errcode, msg: String(e.message).slice(0, 200) }); }
    }
  } else if (r.role === "checkpointer") {
    const page = db.prepare("PRAGMA page_size").get().page_size;
    const pauseAbove = o.pauseAbove * 1024 * 1024;
    let paused = false;
    while (!stop) {
      try {
        const x = db.prepare("PRAGMA wal_checkpoint(PASSIVE)").get(), used = x.log * (page + 24);
        send({ t: "wal", v: used });
        if (pauseAbove && !paused && used > pauseAbove) { paused = true; send({ t: "pause" }); }
        if (used > WAL_BOUND) {
          db.exec(`PRAGMA busy_timeout = ${o.ckptTimeout}`);
          const t = performance.now(); let busy = 1;
          try { busy = db.prepare("PRAGMA wal_checkpoint(RESTART)").get().busy; } finally { db.exec("PRAGMA busy_timeout = 10000"); }
          send({ t: "restart", ms: Math.round(performance.now() - t), busy });
          if (!busy && paused) { paused = false; send({ t: "resume" }); }
        }
      } catch (e) { send({ t: "error", code: e.errcode, msg: String(e.message).slice(0, 200) }); }
      await sleep(paused ? 100 : 1000);
    }
  }
  db.close();
  process.exit(0);
}

// ---------------------------------------------------------------- orchestrator

function parse(argv) {
  const a = {}; for (let i = 0; i < argv.length; i++) if (argv[i].startsWith("--")) { const k = argv[i].slice(2); const v = argv[i + 1] && !argv[i + 1].startsWith("--") ? argv[++i] : true; a[k] = v; }
  return a;
}

async function main() {
  const a = parse(process.argv.slice(2));
  if (!a.db) { console.error("usage: stress.mjs --db FILE --seconds N [--scenario " + Object.keys(SCENARIOS).join("|") + "] [options] [--out FILE]"); process.exit(2); }
  const base = a.scenario ? SCENARIOS[a.scenario] : {};
  if (a.scenario && !base) { console.error("unknown scenario " + a.scenario); process.exit(2); }
  const num = (k, d) => (a[k] !== undefined ? +a[k] : base[k] !== undefined ? base[k] : d);
  const o = { file: resolve(a.db), writers: num("writers", 2), rate: num("rate", 0), rows: num("rows", 3), readers: num("readers", 1),
    longReader: num("long-reader", base.longReader || 0), publishers: num("publishers", 1), schemaEvery: num("schema-every", base.schemaEvery || 0),
    killEvery: num("kill-every", base.killEvery || 0), setup: a.setup || base.setup || "note", index: num("index", base.index ?? 1),
    plain: !!(a.plain || base.plain), oversize: !!(a.oversize || base.oversize),
    ckptTimeout: num("ckpt-timeout", 10000), pauseAbove: num("pause-above", 0) };
  if (o.plain) o.publishers = 0, o.schemaEvery = 0;
  const seconds = +(a.seconds || 60);
  const res = { scenario: a.scenario || "custom", options: o, seconds, started: new Date().toISOString(), commits: 0, uncertain: 0, kills: 0, schema: 0,
    verified: 0, verify_failed: 0, restarts: 0, held: 0, errors: {}, error_samples: [], checks: {},
    restart_busy: 0, wal_used_max: 0, pauses: 0, paused_ms: 0 };
  const waits = [], restartMs = []; let pausedAt = 0;

  // Setup
  if (fs.existsSync(o.file) && !a.overwrite) { console.error(`stress.mjs: ${o.file} exists and would be deleted; pass --overwrite or name a new file`); process.exit(2); }
  for (const s of ["", "-wal", "-shm"]) fs.rmSync(o.file + s, { force: true });
  const db = open(o.file, o, "stress-main");
  db.exec("CREATE TABLE orders (id INTEGER PRIMARY KEY, writer INTEGER NOT NULL, item TEXT NOT NULL, qty INTEGER NOT NULL, note TEXT) STRICT");
  if (!o.plain) {
    db.prepare("SELECT immu_init(?, ?)").get(LEDGER, JSON.stringify({ index: !!o.index }));
    db.prepare("SELECT immu_enable('orders', 'versioned')").get();
  }
  const head0 = o.plain ? 0 : headTx(db);

  // Children
  const kids = new Map(); let seq = 0;
  const spawn = (roleName, id) => {
    const c = fork(fileURLToPath(import.meta.url), ["--role", JSON.stringify({ role: roleName, id, o })], { stdio: ["ignore", "inherit", "inherit", "ipc"], env: process.env });
    const k = { c, role: roleName, id, inflight: 0, key: ++seq };
    c.on("message", (m) => {
      if (m.t === "commit") { res.commits++; k.inflight = 0; if (m.w !== undefined) waits.push(m.w); }
      else if (m.t === "wal") res.wal_used_max = Math.max(res.wal_used_max, m.v);
      else if (m.t === "pause") { res.pauses++; pausedAt = Date.now(); for (const w of kids.values()) if (w.role === "writer") w.c.send("pause"); }
      else if (m.t === "resume") { res.paused_ms += Date.now() - pausedAt; pausedAt = 0; for (const w of kids.values()) if (w.role === "writer") w.c.send("resume"); }
      else if (m.t === "inflight") k.inflight = m.v;
      else if (m.t === "schema") res.schema++;
      else if (m.t === "verified") res.verified++;
      else if (m.t === "verify_failed") { res.verify_failed++; if (res.error_samples.length < 20) res.error_samples.push({ role: roleName, msg: `proof of tx ${m.tx} from ${m.since} did not verify` }); }
      else if (m.t === "restart") { if (m.busy) res.restart_busy++; else res.restarts++; restartMs.push(m.ms); }
      else if (m.t === "held") res.held++;
      else if (m.t === "error") { const key = `${roleName}:${m.code}`; res.errors[key] = (res.errors[key] || 0) + 1; if (res.error_samples.length < 20) res.error_samples.push({ role: roleName, code: m.code, msg: m.msg }); }
    });
    kids.set(k.key, k);
    return k;
  };
  for (let i = 0; i < o.writers; i++) spawn("writer", i);
  for (let i = 0; i < o.readers; i++) spawn("reader", i);
  for (let i = 0; i < o.publishers; i++) spawn("publisher", i);
  if (o.schemaEvery) spawn("schema", 0);
  if (o.setup === "note") spawn("checkpointer", 0);

  const t0 = Date.now(), until = t0 + seconds * 1000;
  let nextKill = o.killEvery ? t0 + o.killEvery * 1000 : Infinity, oversizeDone = false;
  while (Date.now() < until) {
    await sleep(250);
    if (Date.now() >= nextKill) {
      const writers = [...kids.values()].filter((k) => k.role === "writer");
      const k = writers[(Math.random() * writers.length) | 0];
      if (k) {
        // A writer killed between COMMIT and its report: committed or not, we cannot tell.
        k.c.kill("SIGKILL"); res.kills++;
        await new Promise((r) => k.c.once("exit", r));
        if (k.inflight) res.uncertain++;
        kids.delete(k.key);
        const nk = spawn("writer", k.id); if (pausedAt) nk.c.send("pause");
      }
      nextKill += o.killEvery * 1000;
    }
    if (o.oversize && !oversizeDone && Date.now() > t0 + seconds * 500) {
      oversizeDone = true;
      const before = headTx(db);
      try {
        db.exec("BEGIN IMMEDIATE");
        const ins = db.prepare("INSERT INTO orders (writer, item, qty, note) VALUES (99, 'bulk', 1, 'oversize')");
        for (let i = 0; i < 1025; i++) ins.run();
        db.exec("COMMIT");
        res.checks.oversize = { ok: false, detail: "a 1,025-entry transaction committed" };
      } catch (e) {
        if (db.isTransaction) db.exec("ROLLBACK");
        const after = headTx(db);
        res.checks.oversize = { ok: /1,?024|too many|entries/i.test(e.message), detail: String(e.message).slice(0, 160), ledger_unchanged_by_it: after >= before };
      }
    }
  }

  // Stop
  for (const k of kids.values()) k.c.send("stop");
  await Promise.all([...kids.values()].map((k) => new Promise((r) => { const t = setTimeout(() => { k.c.kill("SIGKILL"); r(); }, 15000); k.c.once("exit", () => { clearTimeout(t); r(); }); })));
  for (const k of kids.values()) if (k.inflight) res.uncertain++;
  res.wall_seconds = (Date.now() - t0) / 1000;
  if (pausedAt) res.paused_ms += Date.now() - pausedAt;
  try { res.wal_file_bytes = fs.statSync(o.file + "-wal").size; } catch { res.wal_file_bytes = 0; }
  const pc = (xs, q) => { if (!xs.length) return 0; const s = [...xs].sort((x, y) => x - y); return s[Math.min(s.length - 1, Math.floor(q * s.length))]; };
  res.lock_wait_ms = { p50: pc(waits, 0.5), p99: pc(waits, 0.99), p999: pc(waits, 0.999), max: pc(waits, 1), over_1s: waits.filter((w) => w > 1000).length };
  res.restart_ms = { n: restartMs.length, p50: pc(restartMs, 0.5), p99: pc(restartMs, 0.99), max: pc(restartMs, 1) };

  // Checks
  const tc = Date.now();
  res.checks.integrity = db.prepare("PRAGMA integrity_check").get().integrity_check;
  if (!o.plain) {
    const head1 = headTx(db), grew = head1 - head0, expected = res.commits + res.schema;
    res.ledger = { head_before: head0, head_after: head1, grew };
    // A kill can land between COMMIT and the writer's report, so each kill
    // may hide one commit; nothing else may differ.
    const slack = res.uncertain + res.kills;
    res.checks.contract = { ok: grew >= expected && grew <= expected + slack, expected_min: expected, expected_max: expected + slack, grew };
    res.checks.audit = db.prepare("SELECT \"check\", count(*) AS n, min(detail) AS sample FROM immu_audit GROUP BY 1").all().map((x) => ({ ...x }));
    res.checks.immu_check = db.prepare("SELECT * FROM immu_check").all().map((x) => ({ ...x }));
  }
  res.check_seconds = (Date.now() - tc) / 1000;
  res.db_bytes = fs.statSync(o.file).size;
  db.close();
  const bad = [];
  if (res.checks.integrity !== "ok") bad.push("integrity");
  if (res.checks.contract && !res.checks.contract.ok) bad.push("contract");
  if (res.checks.audit && res.checks.audit.length) bad.push("audit");
  if (res.checks.immu_check && res.checks.immu_check.length) bad.push("immu_check");
  if (res.verify_failed) bad.push("proofs");
  if (res.checks.oversize && !res.checks.oversize.ok) bad.push("oversize");
  res.ok = bad.length === 0; res.failed = bad;
  res.tx_per_s = Math.round((res.commits / res.wall_seconds) * 10) / 10;
  if (a.out) fs.writeFileSync(a.out, JSON.stringify(res, null, 2) + "\n");
  console.log(`stress ${res.scenario}: ${res.ok ? "OK" : "FAILED " + bad.join(",")} · ${res.commits} commits (${res.tx_per_s}/s) · ${res.verified} proofs verified · kills ${res.kills} · WAL max ${(res.wal_used_max / 1048576).toFixed(0)} MiB · lock wait max ${res.lock_wait_ms.max} ms · restarts ${res.restarts} ok ${res.restart_busy} busy · errors ${JSON.stringify(res.errors)}`);
  process.exit(res.ok ? 0 : 1);
}

const ri = process.argv.indexOf("--role");
if (ri >= 0) role(JSON.parse(process.argv[ri + 1]));
else main();
