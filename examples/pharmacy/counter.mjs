// SPDX-License-Identifier: AGPL-3.0-only
// One pharmacy counter: its own writer, in its own worker thread.
//
// The counter has its own SQLite connection to app.db, with the extension
// loaded and the same durability settings as the app (synchronous = FULL,
// fullfsync on macOS, WAL). It serves one customer at a time: a visit
// planned by the server (server.mjs), with its row ids fixed in advance, so
// the two counters can serve the planned visits in any order. Each database
// call is traced (code and time) and posted to the main thread, which
// forwards it to the browser.
//
// Contention is SQLite's own: two writers wait for the write lock
// (busy_timeout), or for the shared writer queue with WRITER_QUEUE=1.
import { parentPort, workerData, isMainThread } from "node:worker_threads";
import { DatabaseSync } from "node:sqlite";
import { load } from "../../bindings/node/index.mjs";
import { monitor } from "../../bindings/node/monitor.mjs";

export const NOTE_SQL = "INSERT INTO ledger_notes (tx_id, label) SELECT max(tx_id), ? FROM _immu_tx";
// macOS: fsync() does not reach the disk; F_FULLFSYNC does. Every connection
// to app.db and bench.db uses it, so every commit is durable.
export function durable(conn) {
  if (process.platform === "darwin") conn.exec("PRAGMA fullfsync = ON; PRAGMA checkpoint_fullfsync = ON");
}
// The transaction id of an ImmutableState (protobuf field 2, a varint).
export function stateTx(st) {
  const b = Buffer.from(st);
  let i = 0;
  const rv = () => { let r = 0n, s = 0n, x; do { x = b[i++]; r |= BigInt(x & 0x7f) << s; s += 7n; } while (x & 0x80); return r; };
  while (i < b.length) {
    const k = Number(rv()), f = k >> 3, wt = k & 7;
    if (wt === 0) { const v = rv(); if (f === 2) return Number(v); }
    else if (wt === 2) { const n = Number(rv()); i += n; } // not i += rv(): that reads i before rv() moves it
    else if (wt === 1) i += 8;
    else if (wt === 5) i += 4;
    else throw new Error("protobuf wire type " + wt);
  }
  return 0;
}

// The checkpointer (CHECKPOINT_MS set): a connection of its own that copies
// committed WAL pages into app.db with PASSIVE checkpoints, so no counter's
// commit runs a checkpoint while the other counter waits for the lock
// (plan-changes 44, step 2; docs/phase6-soak.md §11). It never blocks a
// writer and changes nothing about durability: every commit still syncs
// the WAL.
if (!isMainThread && workerData?.role === "checkpointer") {
  const db = new DatabaseSync(workerData.dbFile);
  db.exec("PRAGMA busy_timeout = 0");
  durable(db);
  if (process.env.IMMU_MONITOR === "1") monitor(db, { name: "checkpointer" }); // immu-monitor probe
  let n = 0, ms = 0;
  setInterval(() => {
    const t = process.hrtime.bigint();
    try { db.prepare("PRAGMA wal_checkpoint(PASSIVE)").get(); n++; ms += Number(process.hrtime.bigint() - t) / 1e6; } catch {}
  }, workerData.every);
  parentPort.on("message", (m) => { if (m.stats) parentPort.postMessage({ stats: { n, ms } }); });
  parentPort.postMessage({ ready: true });
}

if (!isMainThread && workerData?.role === "counter") {
  const { counter, dbFile, ext, checkpointer, writerLock } = workerData;
  // Writer queue (WRITER_QUEUE=1): the counters share one lock word. A
  // counter takes it before BEGIN IMMEDIATE and sleeps in Atomics.wait until
  // the holder's COMMIT wakes it, instead of SQLite's busy handler, which
  // polls with growing sleeps (P6-2 finding 1). Same transactions, same
  // durability; only how a waiting writer waits changes.
  const lock = writerLock ? new Int32Array(writerLock) : null;
  const acquire = () => { while (Atomics.compareExchange(lock, 0, 0, 1) !== 0) Atomics.wait(lock, 0, 1); };
  const release = () => { Atomics.store(lock, 0, 0); Atomics.notify(lock, 0, 1); };
  const name = "counter " + counter;
  const now = () => process.hrtime.bigint();
  const since = (t) => Number(now() - t) / 1e6;
  const fmtArg = (a) => (a == null ? "null" : typeof a === "bigint" ? a + "n" : typeof a === "string" ? JSON.stringify(a.length > 90 ? a.slice(0, 87) + "..." : a) : String(a));

  const db = new DatabaseSync(dbFile, { allowExtension: true });
  load(db, ext);               // synchronous = FULL, recursive_triggers = ON
  db.exec("PRAGMA busy_timeout = 10000; PRAGMA journal_mode = WAL");
  if (checkpointer) db.exec("PRAGMA wal_autocheckpoint = 0"); // the checkpointer does it
  durable(db);
  // immu-monitor probe (IMMU_MONITOR=1). It adds a few microseconds per
  // statement, so it is off for the measurements in the README.
  if (process.env.IMMU_MONITOR === "1") monitor(db, { name });
  const stmts = new Map();
  const prep = (sql) => { let s = stmts.get(sql); if (!s) { s = db.prepare(sql); stmts.set(sql, s); } return s; };

  // A Trace adds its time to the running visit's tally.
  class Trace {
    constructor(store, kind, title) { Object.assign(this, { store, kind, title, lines: [] }); }
    sql(method, sql, ...args) {
      const t = now();
      const r = prep(sql)[method](...args);
      this.lines.push({ code: `db.prepare(${JSON.stringify(sql.replace(/\s+/g, " "))}).${method}(${args.map(fmtArg).join(", ")})`, ms: since(t) });
      return r;
    }
    exec(sql) { const t = now(); db.exec(sql); this.lines.push({ code: `db.exec(${JSON.stringify(sql)})`, ms: since(t) }); }
    done(note, meta) {
      const op = { store: this.store, kind: this.kind, title: this.title, lines: this.lines, ms: this.lines.reduce((a, l) => a + l.ms, 0),
        note, meta, counter };
      v.ms += op.ms;
      parentPort.postMessage({ op });
      return op;
    }
  }
  let v; // the running visit's tally

  // One SQLite write transaction on this counter's connection. BEGIN
  // IMMEDIATE takes the write lock up front; a second writer waits for it
  // (busy_timeout) instead of failing on upgrade.
  function local(t, fn) {
    if (lock) {
      const t0 = now(); acquire(); const w = since(t0);
      t.lines.push({ code: "acquire(writerLock)  // Atomics.wait until the other counter commits", ms: w });
      v.lockms += w;
    }
    try { return localTx(t, fn); } finally { if (lock) release(); }
  }
  function localTx(t, fn) {
    const b0 = now();
    t.exec("BEGIN IMMEDIATE");
    v.lockms += since(b0);
    try { const r = fn(); t.exec("COMMIT"); return r; }
    catch (e) { if (db.isTransaction) t.exec("ROLLBACK"); throw e; }
  }
  const head = (tx, label) => ({ id: tx, alh: db.prepare("SELECT lower(hex(immu_tx_alh(?))) AS a").get(BigInt(tx)).a, label });

  // ---- one customer ------------------------------------------------------------
  const S = {
    otc(x) {
      const t = new Trace("sqlite", "write", `Counter sale (${name})`);
      local(t, () => {
        const p = t.sql("get", "SELECT kind, price_cents, stock FROM products WHERE id = ?", x.sale.product_id);
        if (!p || p.kind !== "otc") throw new Error("not a counter product");
        if (p.stock < x.sale.qty) throw new Error(`only ${p.stock} in stock`);
        t.sql("run", "UPDATE products SET stock = stock - ? WHERE id = ?", x.sale.qty, x.sale.product_id);
        t.sql("run", "INSERT INTO sales (id, product_id, qty, cents, at) VALUES (?, ?, ?, ?, ?)", x.sale.id, x.sale.product_id, x.sale.qty, x.sale.qty * p.price_cents, x.at);
      });
      t.done("plain SQLite: no ledger, no proof");
    },
    prescribe(x) {
      const t = new Trace("immu-sqlite", "write", `New prescription (${name})`);
      const r = x.rx;
      const tx = local(t, () => {
        t.sql("run", "INSERT INTO prescriptions (id, patient, prescriber, product_id, qty, fills_left, issued) VALUES (?, ?, ?, ?, ?, ?, ?)",
          r.id, r.patient, r.prescriber, r.product_id, r.qty, r.fills_left, r.issued);
        t.sql("run", NOTE_SQL, `prescription #${r.id}`);
        return t.sql("get", "SELECT max(tx_id) AS tx FROM _immu_tx").tx; // this commit's ledger tx (we hold the write lock)
      });
      t.done("one SQLite commit = one immudb-format transaction", { tx: head(tx, `prescription #${r.id}`) });
    },
    dispense(x) {
      const d = x.disp;
      const t = new Trace("immu-sqlite", "write", `Dispense prescription #${d.rx_id} (${name})`);
      const tx = local(t, () => {
        const rx = t.sql("get", "SELECT p.fills_left, pr.stock FROM prescriptions p JOIN products pr ON pr.id = p.product_id WHERE p.id = ?", d.rx_id);
        if (!rx) throw new Error("no such prescription");
        if (rx.fills_left < 1) throw new Error("no fills left on this prescription");
        if (rx.stock < d.qty) throw new Error(`only ${rx.stock} in stock`);
        t.sql("run", "UPDATE products SET stock = stock - ? WHERE id = ?", d.qty, d.product_id);                          // plain
        t.sql("run", "INSERT INTO dispenses (id, rx_id, product_id, qty, pharmacist, at) VALUES (?, ?, ?, ?, ?, ?)",
          d.id, d.rx_id, d.product_id, d.qty, x.pharmacist, x.at);                                                       // ledgered
        t.sql("run", "UPDATE prescriptions SET fills_left = fills_left - 1 WHERE id = ?", d.rx_id);                      // ledgered
        t.sql("run", NOTE_SQL, `dispense #${d.id}`);                                                                      // plain
        return t.sql("get", "SELECT max(tx_id) AS tx FROM _immu_tx").tx;
      });
      t.done("stock (plain) and dispense + prescription (ledgered) in one commit", { tx: head(tx, `dispense #${d.id}`), plain: true, cd: d.cd });
    },
    restock(x) {
      if (!x.restock.length) return; // nothing below the reorder level: no write
      const t = new Trace("sqlite", "write", `Wholesaler delivery (${name})`);
      local(t, () => { for (const r of x.restock) t.sql("run", "UPDATE products SET stock = stock + ? WHERE id = ?", r.add, r.id); });
      t.done(`${x.restock.length} products restocked; plain table, no proof needed`);
    },
  };

  function serve(x) {
    if (x.kind === "otc") S.otc(x);
    else if (x.kind === "restock") S.restock(x);
    else {
      if (x.rx) S.prescribe(x);
      S.dispense(x);
    }
  }

  // ---- group commit: several visits in one transaction ------------------
  // Used by POST /api/rush with batch > 1: the same statements as the single
  // visits, all of a batch in one SQLite transaction (= one immudb-format
  // transaction). A new prescription and its dispense are in that same
  // transaction. The planner made every visit valid in any order, so a batch
  // fails only on a real error, and then as a whole.
  function body(t, x) {
    if (x.kind === "otc") {
      const s = x.sale;
      const p = t.sql("get", "SELECT kind, price_cents, stock FROM products WHERE id = ?", s.product_id);
      if (!p || p.kind !== "otc" || p.stock < s.qty) throw new Error("counter sale not possible");
      t.sql("run", "UPDATE products SET stock = stock - ? WHERE id = ?", s.qty, s.product_id);
      t.sql("run", "INSERT INTO sales (id, product_id, qty, cents, at) VALUES (?, ?, ?, ?, ?)", s.id, s.product_id, s.qty, s.qty * p.price_cents, x.at);
      return;
    }
    if (x.kind === "restock") { for (const r of x.restock) t.sql("run", "UPDATE products SET stock = stock + ? WHERE id = ?", r.add, r.id); return; }
    if (x.rx) { const r = x.rx;
      t.sql("run", "INSERT INTO prescriptions (id, patient, prescriber, product_id, qty, fills_left, issued) VALUES (?, ?, ?, ?, ?, ?, ?)",
        r.id, r.patient, r.prescriber, r.product_id, r.qty, r.fills_left, r.issued); }
    const d = x.disp;
    const rx = t.sql("get", "SELECT p.fills_left, pr.stock FROM prescriptions p JOIN products pr ON pr.id = p.product_id WHERE p.id = ?", d.rx_id);
    if (!rx || rx.fills_left < 1 || rx.stock < d.qty) throw new Error(`dispense #${d.id} not possible`);
    t.sql("run", "UPDATE products SET stock = stock - ? WHERE id = ?", d.qty, d.product_id);
    t.sql("run", "INSERT INTO dispenses (id, rx_id, product_id, qty, pharmacist, at) VALUES (?, ?, ?, ?, ?, ?)", d.id, d.rx_id, d.product_id, d.qty, x.pharmacist, x.at);
    t.sql("run", "UPDATE prescriptions SET fills_left = fills_left - 1 WHERE id = ?", d.rx_id);
  }
  function serveBatch(all) {
    const xs = all.filter((x) => !(x.kind === "restock" && !x.restock.length)); // empty deliveries write nothing
    if (!xs.length) return;
    const t = new Trace("immu-sqlite", "write", `Batch of ${xs.length} customers (${name})`);
    const tx = local(t, () => {
      const before = t.sql("get", "SELECT ifnull(max(tx_id), 0) AS m FROM _immu_tx").m;
      for (const x of xs) body(t, x);
      const after = t.sql("get", "SELECT ifnull(max(tx_id), 0) AS m FROM _immu_tx").m;
      if (after === before) return null; // counter sales only: nothing ledgered
      t.sql("run", "INSERT OR IGNORE INTO ledger_notes (tx_id, label) VALUES (?, ?)", after, `batch of ${xs.length} (${name})`);
      return after;
    });
    const h = tx ? head(tx, `batch of ${xs.length} (${name})`) : null;
    t.done(`${xs.length} customers in one commit${tx ? ` = ledger tx ${tx}` : ", plain tables only"}`, h ? { tx: h, plain: true } : {});
  }

  // One customer (or one batch) at a time: messages are handled in order.
  parentPort.on("message", (m) => {
    if (m.close) { db.close(); process.exit(0); }
    v = { ms: 0, lockms: 0 };
    const t0 = now();
    let error = null;
    try { m.visits ? serveBatch(m.visits) : serve(m.visit); } catch (e) { error = e.message; }
    parentPort.postMessage({ id: m.id, done: { ms: v.ms, wall: since(t0), lockms: v.lockms, error } });
  });
  parentPort.postMessage({ ready: true });
}
