#!/usr/bin/env node
// SPDX-License-Identifier: AGPL-3.0-only
// A small load to try immu-monitor with: writers on one immu-sqlite file,
// each connection with the probe.
//
//   node monitor/demo-load.mjs --db /tmp/demo.sqlite [--writers 2] [--rate 20] [--rows 3]
//        [--setup default|note] [--seconds 0] [--plain]
//
// --setup default: SQLite's automatic checkpoints in the writers' commits.
// --setup note:    docs/operating-notes.md (wal_autocheckpoint = 0 on the
//                  writers, a separate checkpointer: PASSIVE every second,
//                  RESTART above 64 MiB, temp_store = MEMORY).
// --rate is transactions per second per writer; --seconds 0 runs until Ctrl-C.
import { Worker, isMainThread, workerData } from "node:worker_threads";
import { DatabaseSync } from "node:sqlite";
import { fileURLToPath } from "node:url";
import { dirname, join, resolve } from "node:path";
import { load } from "../bindings/node/index.mjs";
import { monitor } from "../bindings/node/monitor.mjs";

const ROOT = join(dirname(fileURLToPath(import.meta.url)), "..");
const EXT = process.env.IMMU_SQLITE_EXT || join(ROOT, "build/dist/immu." + (process.platform === "darwin" ? "dylib" : "so"));
const WAL_BOUND = 64 * 1024 * 1024;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

function open(file, plain, setup) {
  const db = new DatabaseSync(file, { allowExtension: true });
  if (!plain) load(db, EXT);
  db.exec("PRAGMA journal_mode = WAL; PRAGMA synchronous = FULL; PRAGMA busy_timeout = 10000");
  if (setup === "note") db.exec("PRAGMA wal_autocheckpoint = 0; PRAGMA temp_store = MEMORY");
  return db;
}

if (isMainThread) {
  const a = Object.fromEntries(process.argv.slice(2).reduce((acc, x, i, all) => {
    if (x.startsWith("--")) acc.push([x.slice(2), all[i + 1] && !all[i + 1].startsWith("--") ? all[i + 1] : true]);
    return acc;
  }, []));
  if (!a.db) { console.error("usage: demo-load.mjs --db FILE [--writers 2] [--rate 20] [--rows 3] [--setup default|note] [--seconds 0] [--plain]"); process.exit(2); }
  const file = resolve(a.db), plain = !!a.plain, setup = a.setup || "default";
  const writers = +(a.writers || 2), rateTx = +(a.rate || 20), rows = +(a.rows || 3), seconds = +(a.seconds || 0);

  const db = open(file, plain, setup);
  db.exec("CREATE TABLE IF NOT EXISTS orders (id INTEGER PRIMARY KEY, writer INTEGER NOT NULL, item TEXT NOT NULL, qty INTEGER NOT NULL, note TEXT) STRICT");
  if (!plain && !db.prepare("SELECT 1 FROM sqlite_master WHERE name = '_immu_tx'").get()) {
    db.prepare("SELECT immu_init('demo', '{\"index\": true}')").get();
    db.prepare("SELECT immu_enable('orders', 'versioned')").get();
  }
  monitor(db, { name: "main" });
  console.log(`demo-load: ${file} · ${plain ? "plain SQLite" : "immu-sqlite"} · ${writers} writers × ${rateTx} tx/s × ${rows} rows · setup ${setup}`);

  if (setup === "note") {
    // The checkpointer of docs/operating-notes.md §2, on its own connection.
    const ck = open(file, plain, "default");
    monitor(ck, { name: "checkpointer" });
    const pageSize = ck.prepare("PRAGMA page_size").get().page_size;
    setInterval(() => {
      const r = ck.prepare("PRAGMA wal_checkpoint(PASSIVE)").get();
      if (r.log * (pageSize + 24) > WAL_BOUND) ck.prepare("PRAGMA wal_checkpoint(RESTART)").get();
    }, 1000);
  }
  const ws = [];
  for (let w = 0; w < writers; w++) ws.push(new Worker(fileURLToPath(import.meta.url), { workerData: { file, plain, setup, w, rateTx, rows } }));
  // A reader in the main thread: one indexed lookup every 50 ms.
  const rd = db.prepare("SELECT * FROM orders WHERE id = ?");
  setInterval(() => { rd.get(1 + Math.floor(Math.random() * 1000)); }, 50);
  if (seconds) setTimeout(() => { for (const w of ws) w.terminate(); process.exit(0); }, seconds * 1000);
} else {
  const { file, plain, setup, w, rateTx, rows } = workerData;
  const db = open(file, plain, setup);
  monitor(db, { name: "writer-" + w });
  const ins = db.prepare("INSERT INTO orders (writer, item, qty, note) VALUES (?, ?, ?, ?)");
  const upd = db.prepare("UPDATE orders SET qty = qty + 1 WHERE id = ?");
  const items = ["aspirin", "ibuprofen", "insulin", "morphine", "amoxicillin"];
  let next = performance.now();
  for (;;) {
    next += 1000 / rateTx;
    try {
      db.exec("BEGIN IMMEDIATE");
      for (let i = 0; i < rows; i++) ins.run(w, items[(Math.random() * items.length) | 0], 1 + ((Math.random() * 5) | 0), "x".repeat(40));
      if (Math.random() < 0.3) upd.run(1 + Math.floor(Math.random() * 1000));
      db.exec("COMMIT");
    } catch (e) {
      if (db.isTransaction) db.exec("ROLLBACK");
    }
    const wait = next - performance.now();
    if (wait > 0) await sleep(wait); else next = performance.now();
  }
}
