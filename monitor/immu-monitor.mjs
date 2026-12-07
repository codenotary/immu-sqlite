#!/usr/bin/env node
// SPDX-License-Identifier: AGPL-3.0-only
// immu-monitor: a live flow map of one SQLite / immu-sqlite database
// (monitor/README.md).
//
//   node monitor/immu-monitor.mjs --db app.sqlite [--port 7070] [--udp 7071] [--host 127.0.0.1]
//
// Two sources, merged once a second:
// - The file, read by this process: database and WAL size, frames waiting
//   for a checkpoint (from the -shm header), checkpoints, and for an
//   immu-sqlite ledger the immudb transactions, entries and bytes, the index
//   and the last signed state, plus the extension's immu_check. Reads are short autocommit queries on a
//   read-only connection: the monitor never holds a snapshot open, so it
//   never stops a checkpoint, and it never writes.
// - Probes inside the app (bindings/node/monitor.mjs), one UDP datagram per
//   connection per second: transactions, lock wait, commit time, busy errors,
//   statements and the connection's settings.
// Serves the dashboard on http://HOST:PORT/ and the snapshot on /api/flow.
import http from "node:http";
import dgram from "node:dgram";
import fs from "node:fs";
import { join, dirname, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { DatabaseSync } from "node:sqlite";
import { Recorder, report } from "./recorder.mjs";

const HERE = dirname(fileURLToPath(import.meta.url));
const args = Object.fromEntries(process.argv.slice(2).reduce((a, x, i, all) => {
  if (x.startsWith("--")) a.push([x.slice(2), all[i + 1] && !all[i + 1].startsWith("--") ? all[i + 1] : true]);
  return a;
}, []));
if (args.report) {
  // Report on a recording and exit: no server.
  console.log(`immu-monitor: report written to ${report(resolve(args.report))}`);
  process.exit(0);
}
if ((!args.db && !args.demo) || args.help) {
  console.error("usage: immu-monitor --db FILE [--port 7070] [--udp 7071] [--host 127.0.0.1] [--wal-bound-mib 64] [--ext immu.dylib]\n" +
    "       immu-monitor --demo   (synthetic data with scenarios to poke, no database needed)\n" +
    "       add --record DIR [--label TEXT] to record every second; immu-monitor --report DIR writes DIR/report.md");
  process.exit(args.help ? 0 : 2);
}
const DEMO = !!args.demo;
const DB = DEMO ? "demo.sqlite (synthetic data)" : resolve(args.db);
const STARTED = Date.now();
const PORT = +(args.port || 7070), UDP = +(args.udp || 7071), HOST = args.host || "127.0.0.1";
const WAL_BOUND = (+(args["wal-bound-mib"] || 64)) * 1024 * 1024; // docs/operating-notes.md §2
// The extension, when found, lets the monitor run the extension's own
// readiness check (immu_check) on its read-only connection every 10 s.
const SOEXT = process.platform === "darwin" ? "dylib" : process.platform === "win32" ? "dll" : "so";
const EXT = [args.ext, process.env.IMMU_SQLITE_EXT,
  join(HERE, "..", "prebuilds", `${process.platform}-${process.arch}`, "immu." + SOEXT), // the npm package
  join(HERE, "..", "build", "dist", "immu." + SOEXT)]                                      // a source checkout
  .find((p) => typeof p === "string" && fs.existsSync(p)) || null;
const HIST = 120;

// ---------------------------------------------------------------- the file

const size = (p) => { try { return fs.statSync(p).size; } catch { return null; } };

// WAL-index header (sqlite3 wal.c): mxFrame at 16, szPage at 14, nBackfill
// at 96, native byte order. Read-only; null when there is no -shm.
function readShm() {
  let fd;
  try {
    fd = fs.openSync(DB + "-shm", "r");
    const b = Buffer.alloc(136);
    if (fs.readSync(fd, b, 0, 136, 0) < 136) return null;
    const le = new Uint8Array(new Uint16Array([1]).buffer)[0] === 1;
    const u32 = (o) => (le ? b.readUInt32LE(o) : b.readUInt32BE(o)), u16 = (o) => (le ? b.readUInt16LE(o) : b.readUInt16BE(o));
    const sz = u16(14);
    return { mxFrame: u32(16), nBackfill: u32(96), pageSize: sz === 1 ? 65536 : sz, change: u32(8) };
  } catch { return null; } finally { if (fd !== undefined) fs.closeSync(fd); }
}

let rdb = null, rdbErr = null, extLoaded = false, extErr = null, lastCheck = { at: 0, rows: null, error: null };
function reader() {
  if (rdb) return rdb;
  try {
    rdb = new DatabaseSync(DB, { readOnly: true, allowExtension: !!EXT });
    rdb.exec("PRAGMA busy_timeout = 200");
    extLoaded = false;
    if (EXT) { try { rdb.loadExtension(EXT); extLoaded = true; } catch (e) { extErr = e.message; } }
    rdbErr = null;
  } catch (e) { rdbErr = e.message; rdb = null; }
  return rdb;
}
const one = (sql, ...a) => { const r = reader().prepare(sql).get(...a); return r ? Object.values(r)[0] : null; };

const led = { headTx: null, lastTx: null };
function readLedger() {
  const db = reader();
  if (!db) return { error: rdbErr };
  try {
    if (!one("SELECT 1 FROM sqlite_master WHERE name = '_immu_tx'")) return { enabled: false };
    const meta = Object.fromEntries(db.prepare("SELECT key, value FROM _immu_meta WHERE key IN ('db_name','frozen','frozen_reason','index')").all().map((r) => [r.key, r.value]));
    const head = one("SELECT MAX(tx_id) FROM _immu_tx") || 0;
    let d = { tx: 0, entries: 0, bytes: 0 };
    if (led.headTx !== null && head > led.headTx) {
      // Only the new transactions: indexed by tx_id, so this stays cheap however big the ledger is.
      const r = db.prepare("SELECT COUNT(*) AS tx, COALESCE(SUM(n_entries), 0) AS entries FROM _immu_tx WHERE tx_id > ?").get(led.headTx);
      const by = one("SELECT COALESCE(SUM(length(key) + length(value) + length(hvalue) + 24), 0) FROM _immu_entries WHERE tx_id > ?", led.headTx);
      d = { tx: r.tx, entries: r.entries, bytes: by + r.tx * 200 }; // + about 200 B of _immu_tx row and tree nodes per tx
    }
    led.headTx = head;
    const states = one("SELECT MAX(tx_id) FROM _immu_states");
    // The extension's own check: settings, structure, frozen, backfill, signer,
    // attached ledgers, risky host triggers. Every 10 s; it reads only.
    if (extLoaded && Date.now() - lastCheck.at > 10000) {
      try { lastCheck = { at: Date.now(), rows: db.prepare("SELECT * FROM immu_check").all().map((r) => ({ ...r })), error: null }; }
      catch (e) { lastCheck = { at: Date.now(), rows: null, error: e.message }; }
    }
    return {
      enabled: true, name: meta.db_name, head, frozen: !!+meta.frozen, frozen_reason: meta.frozen_reason || "",
      index: !!+meta.index, tables: one("SELECT COUNT(*) FROM _immu_tables WHERE disabled_tx IS NULL"),
      last_state: states, delta: d,
      check: extLoaded ? { rows: lastCheck.rows, error: lastCheck.error, at: lastCheck.at } : { unavailable: extErr || "extension not found (--ext)" },
    };
  } catch (e) {
    // A schema change or a WAL restart can make a read fail once; reopen next time.
    try { rdb.close(); } catch {}
    rdb = null;
    return { error: e.message };
  }
}

let prevShm = null, prevDbSize = null, walRestartsTotal = 0;
function readFile() {
  const shm = readShm(), dbSize = size(DB), walSize = size(DB + "-wal");
  const f = { db_bytes: dbSize, wal_file_bytes: walSize, wal_mode: !!shm, page_size: shm?.pageSize ?? null };
  if (shm) {
    const frame = shm.pageSize + 24;
    f.wal_frames = shm.mxFrame;
    f.wal_pending_frames = Math.max(0, shm.mxFrame - shm.nBackfill);
    f.wal_pending_bytes = f.wal_pending_frames * frame;
    f.wal_used_bytes = shm.mxFrame * frame; // what the 64 MiB bound applies to (docs/operating-notes.md §2)
    // Frames written and checkpointed since the last read. A smaller mxFrame
    // means the WAL was restarted: everything before was checkpointed.
    let written = 0, ckpt = 0, restarts = 0;
    if (prevShm) {
      if (shm.mxFrame >= prevShm.mxFrame) {
        written = shm.mxFrame - prevShm.mxFrame;
        ckpt = Math.max(0, shm.nBackfill - prevShm.nBackfill);
      } else {
        restarts = 1; written = shm.mxFrame; ckpt = Math.max(0, prevShm.mxFrame - prevShm.nBackfill) + shm.nBackfill;
      }
    }
    f.wal_written_bytes = written * frame;
    f.ckpt_bytes = ckpt * frame;
    f.wal_restarts = restarts;
    walRestartsTotal += restarts;
    f.wal_restarts_total = walRestartsTotal;
  }
  f.db_growth = prevDbSize !== null && dbSize !== null ? dbSize - prevDbSize : 0;
  prevShm = shm; prevDbSize = dbSize;
  return f;
}

// ---------------------------------------------------------------- probes

const probes = new Map(); // id -> { msg, seen }
// Counts are added up as datagrams arrive and turned into rates once per
// tick. Taking only each probe's latest message lost counts: a writer stuck
// in a 10 s busy wait cannot send (node:sqlite is synchronous), so its next
// message covers 10 s and was shown for one second at a tenth of its rate;
// two messages between ticks lost the first. Totals are now exact.
const acc = {}; let accSince = Date.now();
// A checkpoint that waits blocks its own probe too, so its time arrives in a
// single message: the slowest of the last 30 s is kept for the rules.
const recentCk = [];
const udp = dgram.createSocket("udp4");
udp.on("message", (b) => {
  try {
    const m = JSON.parse(b);
    if (m.v !== 1 || !m.id || typeof m.counts !== "object" || !m.counts || typeof m.lat !== "object" || !m.lat) return;
    probes.set(m.id, { msg: m, seen: Date.now() });
    for (const k in m.counts) acc[k] = (acc[k] || 0) + (+m.counts[k] || 0);
    if (m.lat?.checkpoint?.max > 0) recentCk.push({ at: Date.now(), ms: m.lat.checkpoint.max });
  } catch {}
});
udp.on("error", (e) => { console.error(`immu-monitor: UDP ${UDP}: ${e.message}`); });
if (!DEMO) udp.bind(UDP, "127.0.0.1");

function mergeLat(list) {
  const xs = list.filter((l) => l && l.n);
  if (!xs.length) return { n: 0 };
  const n = xs.reduce((a, l) => a + l.n, 0);
  return { n, avg: xs.reduce((a, l) => a + l.avg * l.n, 0) / n, p50: Math.max(...xs.map((l) => l.p50)), p99: Math.max(...xs.map((l) => l.p99)), max: Math.max(...xs.map((l) => l.max)) };
}

function readApp() {
  // A probe whose app is blocked in a busy wait cannot send (node:sqlite is
  // synchronous), so it stays listed for 12 s, longer than a 10 s busy_timeout,
  // and is marked silent instead of vanishing when it matters most.
  const t = Date.now(), live = [];
  for (const [id, p] of probes) {
    if (t - p.seen > 12000) { if (t - p.seen > 60000) probes.delete(id); continue; }
    live.push({ ...p.msg, silent_ms: t - p.seen > 2500 ? t - p.seen : 0 });
  }
  const secs = Math.max(0.2, (t - accSince) / 1000);
  const totals = { ...acc }; for (const k in acc) acc[k] = 0; accSince = t;
  const sum = (k) => (totals[k] || 0) / secs;
  const lat = (k) => mergeLat(live.map((m) => m.lat[k]));
  const silent = live.filter((m) => m.silent_ms).length;
  const writers = live.filter((m) => m.counts.writes > 0 || m.counts.commits > 0).length;
  return {
    probes: live.length, writers, silent,
    ckpt_max_30s: (() => { while (recentCk.length && t - recentCk[0].at > 30000) recentCk.shift(); return recentCk.reduce((a, c) => Math.max(a, c.ms), 0); })(),
    rate: Object.fromEntries(["reads", "writes", "rows_read", "rows_written", "tx", "commits", "rollbacks", "autocommit_writes", "busy", "errors", "publish", "checkpoints"].map((k) => [k, sum(k)])),
    lat: Object.fromEntries(["read", "write", "begin", "commit", "checkpoint", "publish", "tx"].map((k) => [k, lat(k)])),
    open_tx_ms: Math.max(0, ...live.map((m) => m.open_tx_ms || 0)),
    connections: live.map((m) => ({ id: m.id, name: m.name, pid: m.pid, settings: m.settings, tx: m.silent_ms ? 0 : (m.counts.tx || 0) / (m.secs || 1),
      busy: m.counts.busy, silent_ms: m.silent_ms, begin_p99: m.lat.begin?.p99 ?? null, open_tx_ms: m.open_tx_ms })),
  };
}

// ---------------------------------------------------------------- health

const LV = { ok: 0, info: 0, warn: 1, crit: 2 };
let lastCkptAt = Date.now();
// Each finding: level, area, title (what is seen), why (what it means), fix,
// and say (one plain sentence for the mascot's speech bubble).
function health(s) {
  const h = [], add = (level, area, title, why, fix, say) => h.push({ level, area, title, text: title, why, fix, say });
  const { app, file, ledger } = s;
  const exists = s.demo || fs.existsSync(DB);
  // An app started together with the monitor creates the file a moment later:
  // waiting is not an error in the first seconds.
  if (!exists && Date.now() - STARTED < 15000) add("info", "file", `Waiting for ${DB} to appear.`, "The monitor reads the file the app writes; it starts reading once the file exists.", null, "Waiting for the database to show up.");
  else if (!exists) add("crit", "file", `${DB} does not exist.`, "The monitor reads the file the app writes; it waits until the file appears.", "Check --db.", "I can't find the database file. Wrong path?");
  // Right after the app creates the file, the ledger tables or the file itself
  // can be missing for a moment: not worth a warning in the first seconds.
  if (ledger.error && Date.now() - STARTED < 15000) add("info", "ledger", `Waiting for the ledger: ${ledger.error}`, "The app is still creating the database; the monitor retries every second.", null, "Waiting for the ledger to settle.");
  else if (ledger.error) add("warn", "ledger", `Could not read the ledger: ${ledger.error}`, "A schema change or a WAL restart can make one read fail; the monitor retries every second.", null, "I tripped while reading the ledger. Trying again.");
  if (ledger.frozen) add("crit", "ledger", `The ledger is frozen: ${ledger.frozen_reason || "no reason recorded"}.`, "The shipper found a fork or a file behind its replica. Ledgered writes and publication stop until an operator checks it; reads and the audit still work.", "Plan, \"Threat model and anchoring\": compare with the replica, then immu_unfreeze.", "The ledger is frozen. Hands off until someone checks the replica.");
  if (!file.wal_mode && exists) add("warn", "wal", "No WAL index: the database is not in WAL mode, or no connection has it open.", "Without WAL, readers and the writer block each other and the checkpoint figures are unavailable.", "PRAGMA journal_mode = WAL", "No WAL here. Readers and writers will trip over each other.");
  // Passive checkpoints copy frames but never reset the WAL while writes continue,
  // so the WAL in use grows even when little is waiting: the bound is on the WAL in use.
  const ck = { n: app.ckpt_max_30s ? 1 : 0, max: app.ckpt_max_30s || 0 };
  if (file.wal_used_bytes > 4 * WAL_BOUND) {
    // Name the cause the monitor can see: a long open transaction, or a
    // RESTART that keeps waiting while writes run flat out (overnight run,
    // docs/overnight-2026-11-16.md: no long reader, checkpoint p99 10.7 s).
    const reader = app.open_tx_ms > 5000, slowCk = ck.n && ck.max > 1000;
    const why = reader ? `A transaction has been open for ${ms(app.open_tx_ms)}: no checkpoint can reset the WAL past its snapshot, so even a RESTART waits.`
      : slowCk ? `Checkpoints take up to ${ms(ck.max)}: a RESTART waits for readers and writers to move on, and writes keep it from ever finishing. The WAL grows at the write rate meanwhile.`
      : "Passive checkpoints copy pages but never reset the WAL while writes continue, and a long-lived reader stops even a RESTART.";
    const fix = reader ? "Find and end the long-lived transaction; keep read transactions short."
      : slowCk ? "Pace the writers or let the writer queue pause above the bound; give the RESTART a short busy timeout and retry it (docs/plan-changes.md 47)."
      : "Above the bound, run PRAGMA wal_checkpoint(RESTART); find and end long-lived read transactions.";
    const say = reader ? "The WAL is getting really fat. Somebody is holding a read open."
      : slowCk ? "The WAL is getting really fat. Writes are outrunning the checkpointer."
      : "The WAL is getting really fat. The checkpoints can't reset it.";
    add("crit", "wal", `The WAL holds ${mib(file.wal_used_bytes)}, far above the ${mib(WAL_BOUND)} bound (${mib(file.wal_pending_bytes)} not yet checkpointed).`, `${why} Every read then searches a longer WAL.`, fix, say);
  }
  else if (file.wal_used_bytes > 1.25 * WAL_BOUND) add("warn", "wal", `The WAL holds ${mib(file.wal_used_bytes)}, above the ${mib(WAL_BOUND)} bound.`, "Passive checkpoints keep up but never reset the WAL while writes continue.", "Above the bound the checkpointer runs RESTART instead of PASSIVE (docs/operating-notes.md §2).", "The WAL keeps growing. Time for a RESTART checkpoint.");
  // With automatic checkpoints, frames below the threshold wait for the next
  // commit that crosses it: harmless, so only frames above it (or any frames
  // when no connection checkpoints automatically) count as piling up.
  const autoVals = app.connections.map((c) => c.settings?.wal_autocheckpoint).filter((v) => typeof v === "number");
  const autoMax = app.probes && autoVals.length ? Math.max(...autoVals) : 1000; // without a probe: SQLite's default
  if (file.ckpt_bytes > 0 || file.wal_restarts || file.wal_pending_frames <= autoMax) lastCkptAt = s.at;
  else if (s.at - lastCkptAt > 30000)
    add("warn", "wal", `No checkpoint for ${Math.round((s.at - lastCkptAt) / 1000)} s while ${file.wal_pending_frames} frames wait${autoMax ? ` (automatic checkpoints start at ${autoMax})` : ""}.`,
      autoMax ? "An automatic checkpoint runs only inside a commit, so a WAL above the threshold should have been copied back by now. A long-lived read transaction stops it." : "With wal_autocheckpoint = 0 on every connection, only a separate checkpointer copies the WAL into the database. Without one the WAL grows forever.",
      autoMax ? "Find and end long-lived read transactions; run a separate checkpointer (docs/operating-notes.md §2)." : "Run PRAGMA wal_checkpoint(PASSIVE) every second from a separate connection (docs/operating-notes.md §2).",
      "Nobody is checkpointing. The WAL just piles up.");
  if (!app.probes) add("info", "app", "No probe connected: this view shows the file only.", "Lock wait, commit time, busy errors and each connection's settings are only visible inside the app.", "monitor(db) from immu-sqlite/monitor on each connection.", "I can only see the file. Give me the probe and I'll tell you more.");
  for (const c of app.connections) {
    const st = c.settings || {};
    if (st.synchronous != null && st.synchronous < 2 && st.immu) add("crit", "settings", `${c.name} (pid ${c.pid}) runs synchronous = ${["OFF", "NORMAL"][st.synchronous]}.`, "A commit that a power loss could drop must never be published, so ledgered writes on this connection fail.", "PRAGMA synchronous = FULL", `${c.name} turned off durability. Its ledgered writes will fail.`);
  }
  const autockpt = app.connections.filter((c) => c.tx > 0 && (c.settings?.wal_autocheckpoint ?? 0) > 0);
  if (app.writers > 1 && autockpt.length) add("warn", "settings", `${app.writers} writing connections, and ${autockpt.length === app.writers ? "all" : autockpt.length} still run automatic checkpoints in their commits.`, "The commit that crosses 1,000 WAL pages runs the checkpoint itself. The other writers wait for its lock and back off, and the tail grows to hundreds of milliseconds.", "PRAGMA wal_autocheckpoint = 0 on the writers, plus one checkpointer connection (docs/operating-notes.md §2).", "Commits keep stopping to tidy the WAL. Give the checkpointer its own connection.");
  if (ledger.index && app.connections.some((c) => c.settings?.temp_store !== 2 && c.tx > 0)) add("info", "settings", "The current-value index is on and a writer keeps statement journals on disk.", "With the index each row statement journals about 10 pages; above 64 KiB SQLite spills them to a temp file.", "PRAGMA temp_store = MEMORY (docs/operating-notes.md §4).", "My index notes go to disk. Memory would be quicker.");
  if (app.writers > 1) add("info", "app", `${app.writers} connections write.`, "Writers take turns at SQLite's single write lock, and SQLite's busy handler polls with growing sleeps rather than queueing.", "One writer fed by a queue avoids lock waits altogether (docs/operating-notes.md §3).", `${app.writers} writers share one lock. A queue would be calmer.`);
  const lw = app.lat.begin;
  // Who holds the lock. With one writer only a checkpoint can: link them when
  // the slowest wait is about as long as the slowest checkpoint. With several
  // writers, waits of the busy timeout come from the writers starving each
  // other (the busy handler polls rather than queues): with RESTART capped at
  // 0.3 s they stayed at 10.5 s (docs/phase6-results.md, 2026-11-17), so a
  // matching checkpoint time is only both hitting a 10 s timeout.
  const ckLink = app.writers <= 1 && lw.n && ck.n && ck.max > 1000 && lw.max > 0.5 * ck.max && lw.max < 1.5 * ck.max;
  const starve = !ckLink && app.writers > 1;
  if (lw.n && lw.p99 > 1000) add("crit", "locks", `Lock wait p99 ${ms(lw.p99)}: writers queue for the write lock${ckLink ? `, as long as the slowest checkpoint (${ms(ck.max)})` : starve ? `, and ${app.writers} writers starve each other` : ""}.`,
    ckLink ? `The writer waits up to ${ms(lw.max)} and a checkpoint takes up to ${ms(ck.max)}: a RESTART or FULL checkpoint holds off writers while it waits for readers. With one writer, the checkpoint is the likely holder.`
      : starve ? `Writers wait up to ${ms(lw.max)}. SQLite's busy handler polls with growing sleeps rather than queueing, so a writer can lose every attempt until its busy_timeout runs out; a short checkpoint does not change that.`
      : "Most transactions get the lock at once; the slowest wait in BEGIN IMMEDIATE while the busy handler sleeps and retries.",
    ckLink ? "Give the checkpointer's RESTART a short busy timeout and retry it (docs/operating-notes.md §2)."
      : starve ? "One writer fed by a queue; if several writers stay, retry SQLITE_BUSY (docs/operating-notes.md §3)."
      : "Checkpoints off the commit path, one writer with a queue (docs/operating-notes.md §2–3).",
    ckLink ? "The writer waits as long as the checkpoint does. It's hogging the lock." : starve ? "The writers keep elbowing each other away from the lock." : "Writers are queueing behind the lock. Somebody is hogging it.");
  else if (lw.n && lw.p99 > 100) add("warn", "locks", `Lock wait p99 ${ms(lw.p99)}.`, "The slowest writers wait in BEGIN IMMEDIATE for the write lock.", "Checkpoints off the commit path, one writer with a queue (docs/operating-notes.md §2–3).", "Some writers wait in line for the lock.");
  if (app.silent) add("warn", "locks", `${app.silent} connection${app.silent > 1 ? "s have" : " has"} sent nothing for over 2.5 s.`, "A probe sends every second unless its app is blocked; node:sqlite and Python's sqlite3 block the whole thread while the busy handler waits for the lock.", "Look at lock wait and SQLITE_BUSY; a busy_timeout this long freezes the app as well.", "Someone went quiet. Probably stuck waiting for the lock.");
  if (app.rate.busy > 0) add("warn", "locks", `${app.rate.busy.toFixed(1)} SQLITE_BUSY errors per second.`, "A writer gave up waiting for the lock, or a read transaction tried to upgrade to a write after another writer committed.", "busy_timeout, BEGIN IMMEDIATE for write transactions, and retry (docs/operating-notes.md §3).", "Writers bounce off SQLITE_BUSY. Ouch.");
  if (app.open_tx_ms > 5000) add(app.open_tx_ms > 30000 ? "crit" : "warn", "tx", `A transaction has been open for ${ms(app.open_tx_ms)}.`, "An open write transaction holds the write lock; an open read keeps checkpoints from finishing.", "Keep transactions short; never wait for the network inside one.", "Someone opened a transaction and wandered off.");
  for (const r of ledger.check?.rows || [])
    add(r.status === "error" ? "crit" : "warn", "extension", `immu_check ${r.check}${r.table_name ? ` (${r.table_name})` : ""}: ${r.detail}`,
      "The extension's own readiness check, run by the monitor on its read-only connection. Connection settings it reports are the monitor's; structure, frozen, backfill and trigger findings are the file's.",
      r.fix || null, `The extension found a problem: ${r.check}.`);
  if (ledger.check?.error) add("warn", "extension", `immu_check failed: ${ledger.check.error}`, "The monitor could not run the extension's readiness check.", null, "I couldn't run the extension's check.");
  const top = h.reduce((a, x) => Math.max(a, LV[x.level]), 0);
  const items = h.sort((a, b) => LV[b.level] - LV[a.level]);
  // Mood: asleep when nothing has committed for a while and nothing is wrong.
  const idle = !top && (app.probes ? app.rate.tx < 0.2 : !(ledger.delta?.tx > 0) && !(file.wal_written_bytes > 0));
  const say = top ? items[0].say : idle ? "Zzz. Nothing is writing. Wake me when it does." : "Nothing to see here. Go get a coffee.";
  return { items, level: ["ok", "warn", "crit"][top], mood: idle ? "sleep" : ["ok", "warn", "crit"][top], say };
}
const mib = (b) => (b / 1048576).toFixed(b < 10485760 ? 1 : 0) + " MiB";
const ms = (x) => (x >= 1000 ? (x / 1000).toFixed(1) + " s" : x.toFixed(x < 10 ? 1 : 0) + " ms");

// ---------------------------------------------------------------- demo data

// --demo: a believable 4-connection immu-sqlite app, and scenarios that
// break it for 25 s each (POST /api/poke {"scenario": ...}).
const SCEN = { locks: "Lock pile-up", autockpt: "Checkpoint in commits", walfat: "WAL runaway", busy: "Busy storm", frozen: "Frozen ledger", calm: "Calm down" };
const poked = {};
const demo = { head: 48210, walUsed: 9e6, restarts: 0 };
const on = (k) => (poked[k] || 0) > Date.now();
const rnd = (a, b) => a + Math.random() * (b - a);
const lat = (p50, p99, n) => ({ n, avg: p50 * 1.2, p50, p99, max: p99 * 1.6 });
function demoSnapshot() {
  const locks = on("locks"), auto = on("autockpt"), fat = on("walfat"), busy = on("busy"), frozen = on("frozen");
  const commits = frozen ? rnd(2, 4) : locks ? rnd(18, 26) : auto ? rnd(55, 65) : rnd(76, 84);
  const ledgerTx = frozen ? 0 : commits * 0.9, frame = 4096 + 24, written = commits * 26 * frame;
  let ckpt = fat ? 0 : written * rnd(0.9, 1.1), restarts = 0;
  demo.walUsed += written;
  if (!fat && demo.walUsed > WAL_BOUND) { demo.walUsed = written; restarts = 1; demo.restarts++; }
  demo.head += Math.round(ledgerTx);
  const set = (w) => ({ journal_mode: "wal", synchronous: 2, wal_autocheckpoint: auto && w ? 1000 : 0, temp_store: 2, busy_timeout: 10000, page_size: 4096, immu: true, sqlite_version: "3.54.1" });
  const conns = [
    { id: "d1", name: "api", pid: 4242, settings: set(false), tx: 0, busy: 0, begin_p99: null, open_tx_ms: locks ? rnd(8000, 14000) : 0 },
    { id: "d2", name: "writer-1", pid: 4242, settings: set(true), tx: commits / 2, busy: busy ? 3 : 0, begin_p99: locks ? rnd(900, 1800) : auto ? rnd(300, 700) : rnd(8, 20), open_tx_ms: 0 },
    { id: "d3", name: "writer-2", pid: 4242, settings: set(true), tx: commits / 2, busy: busy ? 2 : 0, begin_p99: locks ? rnd(900, 1800) : auto ? rnd(300, 700) : rnd(8, 20), open_tx_ms: 0 },
  ];
  if (!auto) conns.push({ id: "d4", name: "checkpointer", pid: 4242, settings: set(false), tx: 0, busy: 0, begin_p99: null, open_tx_ms: 0 });
  const bp99 = Math.max(...conns.map((c) => c.begin_p99 || 0));
  const file = { db_bytes: 412e6 + demo.head * 900, wal_file_bytes: Math.max(demo.walUsed, 71e6), wal_mode: true, page_size: 4096,
    wal_frames: Math.round(demo.walUsed / frame), wal_pending_frames: fat ? Math.round(demo.walUsed / frame) : Math.round(rnd(20, 140)),
    wal_used_bytes: demo.walUsed, wal_written_bytes: written, ckpt_bytes: ckpt, wal_restarts: restarts, wal_restarts_total: demo.restarts,
    db_growth: commits * 3000 };
  file.wal_pending_bytes = file.wal_pending_frames * frame;
  const ledger = { enabled: true, name: "pharmacy", head: demo.head, frozen, frozen_reason: frozen ? "replica head is ahead of the file (fork?)" : "", index: true, tables: 3,
    last_state: demo.head - 5, check: { rows: frozen ? [{ check: "frozen", status: "error", table_name: null, detail: "ledgered writes and publication are stopped", fix: "compare with the replica, then immu_unfreeze" }] : [], at: Date.now() }, delta: { tx: ledgerTx, entries: ledgerTx * 3.3, bytes: ledgerTx * 3.3 * 330 } };
  const app = { probes: conns.length, writers: 2,
    rate: { reads: rnd(180, 220), writes: commits * 3.3, rows_read: rnd(380, 440), rows_written: commits * 3.3, tx: commits, commits, rollbacks: busy ? rnd(3, 6) : 0, autocommit_writes: rnd(4, 8), busy: busy ? rnd(3, 6) : 0, errors: 0, publish: rnd(0.5, 2), checkpoints: auto ? 0 : 1 },
    lat: { read: lat(0.1, 0.4, 200), write: lat(0.4, 1.5, 260), begin: lat(locks ? 40 : 3, bp99, 80), commit: lat(0.7, auto ? 180 : 3, 80), checkpoint: lat(3, 8, 1), publish: lat(0.04, 0.09, 1), tx: lat(3, locks ? 2400 : 9, 80) },
    open_tx_ms: Math.max(...conns.map((c) => c.open_tx_ms)), connections: conns };
  return { file, ledger, app };
}

// ---------------------------------------------------------------- snapshot loop

let snap = null;
const hist = [];
function tick() {
  const t0 = performance.now();
  const s = { at: Date.now(), db: DB, demo: DEMO ? { scenarios: SCEN, active: Object.keys(poked).filter(on) } : null, started: STARTED,
    wal_bound_bytes: WAL_BOUND, ...(DEMO ? demoSnapshot() : { file: readFile(), ledger: readLedger(), app: readApp() }) };
  s.sqlite_version = s.app.connections.find((c) => c.settings?.sqlite_version)?.settings.sqlite_version ?? null;
  s.health = health(s);
  s.collect_ms = performance.now() - t0;
  hist.push({ at: s.at, commits: s.app.probes ? s.app.rate.commits : s.ledger.delta?.tx ?? 0, ledger_tx: s.ledger.delta?.tx ?? 0,
    lock_p99: s.app.lat.begin.p99 ?? null, commit_p99: s.app.lat.commit.p99 ?? null,
    wal_used: s.file.wal_used_bytes ?? 0, wal_pending: s.file.wal_pending_bytes ?? 0, wal_written: s.file.wal_written_bytes ?? 0, ckpt: s.file.ckpt_bytes ?? 0, level: s.health.level });
  if (hist.length > HIST) hist.shift();
  snap = s;
  if (rec) rec.record(s);
}
const rec = args.record ? new Recorder(resolve(args.record), { db: DB, label: typeof args.label === "string" ? args.label : null, wal_bound_bytes: WAL_BOUND }) : null;
for (const sig of ["SIGINT", "SIGTERM"]) process.on(sig, () => {
  if (rec) { rec.stop(); try { report(rec.dir); } catch (e) { console.error("immu-monitor: report:", e.message); } }
  process.exit(0);
});
tick();
setInterval(tick, 1000);

// ---------------------------------------------------------------- HTTP

const STATIC = { "/": ["index.html", "text/html"], "/flow.js": ["flow.js", "text/javascript"], "/flow.css": ["flow.css", "text/css"] };
http.createServer((req, res) => {
  let url;
  try { url = new URL(req.url, "http://x"); } catch { res.writeHead(400); return res.end("bad request"); }
  if (url.pathname === "/api/poke" && req.method === "POST" && DEMO) {
    let body = "";
    req.on("data", (d) => { body += d; if (body.length > 1000) req.destroy(); });
    req.on("end", () => {
      let k = null; try { k = JSON.parse(body).scenario; } catch {}
      if (k === "calm") for (const x in poked) delete poked[x];
      else if (SCEN[k]) poked[k] = Date.now() + 25000;
      res.writeHead(SCEN[k] ? 200 : 400, { "content-type": "application/json" });
      res.end(JSON.stringify({ ok: !!SCEN[k] }));
    });
    return;
  }
  if (url.pathname === "/api/flow") {
    res.writeHead(200, { "content-type": "application/json", "cache-control": "no-store" });
    return res.end(JSON.stringify({ ...snap, hist }));
  }
  const f = STATIC[url.pathname];
  if (f) {
    res.writeHead(200, { "content-type": f[1] + "; charset=utf-8", "cache-control": "no-store" });
    return res.end(fs.readFileSync(join(HERE, "public", f[0])));
  }
  res.writeHead(404); res.end("not found");
}).listen(PORT, HOST, () => {
  console.log(`immu-monitor: ${DB}`);
  console.log(`  dashboard  http://${HOST}:${PORT}/`);
  if (DEMO) console.log("  demo data: poke it from the page");
  else {
    console.log(`  probes     udp://127.0.0.1:${UDP} (monitor(db) from immu-sqlite/monitor)`);
    console.log(`  extension  ${EXT ? EXT + " (immu_check every 10 s)" : "not found: pass --ext for immu_check"}`);
  }
});
