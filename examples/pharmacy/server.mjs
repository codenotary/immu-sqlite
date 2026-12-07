// SPDX-License-Identifier: AGPL-3.0-only
// Corner Pharmacy: an example app with two levels of verification, each
// table stored where its requirement puts it, all in one SQLite file.
//
//   plain SQLite   shelf stock and counter sales: change all day, no proof
//                  needed (tables products, sales)
//   immu-sqlite    prescriptions and dispensing records: same file, same SQL,
//                  tamper-evident, provable to an inspector
//                  (tables prescriptions, dispenses)
//
// Every database call goes through a trace that records the Node.js code it
// ran and how long it took; the browser shows them live (server-sent events)
// next to the app. POST /api/bench runs a separate read/write/proof benchmark
// on its own file (bench.db).
//
// node:sqlite binds every JS number as REAL; the extension's functions take
// integer keys and transaction ids, so those are passed as BigInt.
//
// usage: node server.mjs   (or run.sh)
// env:   PORT (5180), DATA_DIR, HOST (127.0.0.1; run.sh --lan: 0.0.0.0),
//        IMMU_SQLITE_EXT (default build/dist/immu.dylib or .so),
//        CHECKPOINT_MS (unset: SQLite's auto-checkpoint; a number: a separate
//        passive checkpointer every that many ms, plan-changes 44),
//        WRITER_QUEUE=1 (the counters wait for each other on a shared lock
//        instead of SQLite's busy handler; see counter.mjs),
//        IMMU_INDEX=0 (a new ledger without the current-value index: no
//        "Prove current"; plan-changes 45. It cannot be turned off later),
//        IMMU_MONITOR=1 (the app's and the counters' SQLite connections send
//        their statistics to immu-monitor, monitor/README.md; run.sh --monitor)
import http from "node:http";
import { networkInterfaces } from "node:os";
import { readFileSync, mkdirSync, existsSync } from "node:fs";
import { join, dirname, extname, normalize } from "node:path";
import { fileURLToPath } from "node:url";
import { AsyncLocalStorage } from "node:async_hooks";
import { DatabaseSync } from "node:sqlite";
import { load } from "../../bindings/node/index.mjs";
import { monitor } from "../../bindings/node/monitor.mjs";
import { Worker } from "node:worker_threads";
import { NOTE_SQL, durable, stateTx } from "./counter.mjs";

const HERE = dirname(fileURLToPath(import.meta.url));
const ROOT = join(HERE, "../..");
const PORT = +(process.env.PORT || 5180);
// HOST=0.0.0.0 (run.sh --lan) serves the web UI on the local network. The
// SQLite file never leaves this machine: it is only opened here, browsers
// reach it only through this server's API, and the guard below admits
// private-network clients only.
const HOST = process.env.HOST || "127.0.0.1";
const DATA = process.env.DATA_DIR || join(ROOT, "build/example-pharmacy");
const EXT = process.env.IMMU_SQLITE_EXT || join(ROOT, "build/dist/immu." + (process.platform === "darwin" ? "dylib" : "so"));
const CHECKPOINT_MS = +process.env.CHECKPOINT_MS || 0;
const WRITER_QUEUE = process.env.WRITER_QUEUE === "1";
const writerLock = WRITER_QUEUE ? new SharedArrayBuffer(4) : null;
const LEDGER = "pharmacy";            // immu-sqlite database name (part of every state)

mkdirSync(DATA, { recursive: true });

// ---- traces: every database call, its code and its time ---------------------
const clients = new Set();
// Database time per request (SQLite and immu-sqlite), for proof visits.
const timing = new AsyncLocalStorage();
let seq = 0;
const now = () => process.hrtime.bigint();
const since = (t) => Number(now() - t) / 1e6; // ms

function fmtArg(a) {
  if (a == null) return "null";
  if (Buffer.isBuffer(a) || a instanceof Uint8Array) return `<${a.length}-byte blob>`;
  if (typeof a === "bigint") return a + "n";
  if (typeof a === "string") return JSON.stringify(a.length > 90 ? a.slice(0, 87) + "..." : a);
  return String(a);
}

const stmts = new Map();
function prep(conn, sql) {
  const k = conn === db ? sql : "b:" + sql;
  let s = stmts.get(k);
  if (!s) { s = conn.prepare(sql); stmts.set(k, s); }
  return s;
}

class Trace {
  constructor(store, kind, title, conn = db) {
    Object.assign(this, { store, kind, title, conn, lines: [] });
  }
  sql(method, sql, ...args) {
    const s = prep(this.conn, sql);
    const t = now();
    const r = s[method](...args);
    this.lines.push({ code: `db.prepare(${JSON.stringify(sql.replace(/\s+/g, " "))}).${method}(${args.map(fmtArg).join(", ")})`, ms: since(t) });
    return r;
  }
  exec(sql) {
    const t = now();
    this.conn.exec(sql);
    this.lines.push({ code: `db.exec(${JSON.stringify(sql)})`, ms: since(t) });
  }
  done(note, meta) {
    const op = { id: ++seq, at: Date.now(), store: this.store, kind: this.kind, title: this.title,
      lines: this.lines, ms: this.lines.reduce((a, l) => a + l.ms, 0), note, meta };
    const tm = timing.getStore();
    if (tm && this.store !== "outside") tm.local += op.ms;
    const msg = `data: ${JSON.stringify(op)}\n\n`;
    for (const c of clients) c.write(msg);
    return op;
  }
}

// ---- open the file: plain and ledgered tables side by side ------------------
const dbFile = join(DATA, "app.db");
const fresh = !existsSync(dbFile);
const db = new DatabaseSync(dbFile, { allowExtension: true });
load(db, EXT); // sets synchronous = FULL and recursive_triggers = ON on this connection
if (process.env.IMMU_MONITOR === "1") monitor(db, { name: "app" }); // immu-monitor probe (run.sh --monitor)
db.exec("PRAGMA busy_timeout = 10000; PRAGMA journal_mode = WAL"); // timeout first: the counters and immu-monitor open the same file
if (CHECKPOINT_MS) db.exec("PRAGMA wal_autocheckpoint = 0");
durable(db);
db.exec(`
  -- plain SQLite: no verification needed
  CREATE TABLE IF NOT EXISTS products (
    id INTEGER PRIMARY KEY, name TEXT NOT NULL,
    kind TEXT NOT NULL CHECK (kind IN ('otc', 'rx', 'cd')),   -- counter, prescription, controlled
    price_cents INTEGER NOT NULL, stock INTEGER NOT NULL);
  CREATE TABLE IF NOT EXISTS sales (
    id INTEGER PRIMARY KEY, product_id INTEGER NOT NULL, qty INTEGER NOT NULL,
    cents INTEGER NOT NULL, at TEXT NOT NULL);
  CREATE TABLE IF NOT EXISTS ledger_notes (                    -- what the app did in each ledger tx
    tx_id INTEGER PRIMARY KEY, label TEXT NOT NULL);

  -- immu-sqlite: tamper-evident, same file, ordinary SQL
  CREATE TABLE IF NOT EXISTS prescriptions (
    id INTEGER PRIMARY KEY, patient TEXT NOT NULL, prescriber TEXT NOT NULL,
    product_id INTEGER NOT NULL, qty INTEGER NOT NULL, fills_left INTEGER NOT NULL,
    issued TEXT NOT NULL) STRICT;
  CREATE TABLE IF NOT EXISTS dispenses (
    id INTEGER PRIMARY KEY, rx_id INTEGER NOT NULL, product_id INTEGER NOT NULL,
    qty INTEGER NOT NULL, pharmacist TEXT NOT NULL, at TEXT NOT NULL) STRICT;
`);
// Setup runs at every start: both calls are idempotent.
const INDEX = process.env.IMMU_INDEX !== "0";
db.prepare("SELECT immu_init(?, ?)").get(LEDGER, JSON.stringify({ index: INDEX }));
db.prepare("SELECT immu_enable('prescriptions', 'versioned')").get();
db.prepare("SELECT immu_enable('dispenses', 'append_only')").get();
const notReady = db.prepare("SELECT * FROM immu_check").all();
if (notReady.length) { console.error("immu_check:", notReady); process.exit(1); }

const today = () => new Date().toISOString().slice(0, 19).replace("T", " ");
if (fresh) {
  const p = db.prepare("INSERT INTO products (name, kind, price_cents, stock) VALUES (?, ?, ?, ?)");
  for (const r of [
    ["Ibuprofen 200 mg, 24 tablets", "otc", 499, 140], ["Paracetamol 500 mg, 16 tablets", "otc", 299, 210],
    ["Cetirizine 10 mg, 30 tablets", "otc", 899, 60], ["Vitamin D3 1000 IU, 90 capsules", "otc", 1199, 45],
    ["Amoxicillin 500 mg capsules", "rx", 1450, 600], ["Atorvastatin 20 mg tablets", "rx", 1890, 900],
    ["Lisinopril 10 mg tablets", "rx", 990, 750], ["Morphine sulfate 10 mg tablets", "cd", 2400, 300],
    ["Oxycodone 5 mg tablets", "cd", 2850, 240], ["Methylphenidate 10 mg tablets", "cd", 3100, 360],
  ]) p.run(...r);
  const rx = db.prepare("INSERT INTO prescriptions (patient, prescriber, product_id, qty, fills_left, issued) VALUES (?, ?, ?, ?, ?, ?)");
  db.exec("BEGIN");
  for (const r of [
    ["Maria Lopez", "Dr. R. Weiss", 6, 30, 3], ["Tom Becker", "Dr. A. Nkemelu", 5, 21, 1],
    ["Aisha Khan", "Dr. R. Weiss", 8, 20, 1], ["Jon Park", "Dr. L. Moreau", 10, 30, 2],
    ["Elena Rossi", "Dr. A. Nkemelu", 7, 28, 6],
  ]) rx.run(...r, today());
  db.exec("COMMIT");
}

// Expectation for immu_verify_*: what the verifier holds as true, by column id.
// A real verifier (an inspector's device) holds the catalog itself; here it is
// read once from _immu_columns.
const catalog = {};
for (const t of ["prescriptions", "dispenses"]) {
  const { table_id } = db.prepare("SELECT table_id FROM _immu_tables WHERE name = ?").get(t);
  const cols = db.prepare("SELECT col_id, name, type, pk_pos FROM _immu_columns WHERE table_id = ? AND to_tx IS NULL AND dropped = 0 ORDER BY col_id").all(table_id);
  catalog[t] = { table_id, cols };
}
function expect(table, row) {
  const { table_id, cols } = catalog[table];
  const v = (c) => ({ col_id: c.col_id, type: c.type, value: row[c.name] });
  return JSON.stringify({ db: LEDGER, table_id, key: cols.filter((c) => c.pk_pos != null).map(v), row: cols.map(v) });
}

// Ledger transactions for the live view: id, Alh and what the app did in it.
// The label goes into the plain table ledger_notes inside the same commit:
// after the first ledgered write, max(tx_id) in _immu_tx is the open
// transaction's id.
function ledgerHead() {
  const r = db.prepare("SELECT t.tx_id AS id, n.label FROM _immu_tx t LEFT JOIN ledger_notes n USING (tx_id) ORDER BY t.tx_id DESC LIMIT 1").get();
  return r ? { id: r.id, alh: db.prepare("SELECT lower(hex(immu_tx_alh(?))) AS a").get(BigInt(r.id)).a, label: r.label } : null;
}
if (fresh) db.exec("INSERT OR IGNORE INTO ledger_notes VALUES (1, 'enable prescriptions'), (2, 'enable dispenses'), (3, '5 seed prescriptions')");
function chain() {
  const rows = db.prepare("SELECT t.tx_id, t.n_entries, n.label FROM _immu_tx t LEFT JOIN ledger_notes n USING (tx_id) ORDER BY t.tx_id DESC LIMIT 40").all().reverse();
  return { tampered: tampered ? { ...tampered } : null, txs: rows.map((r) => ({ id: r.tx_id,
    alh: db.prepare("SELECT lower(hex(immu_tx_alh(?))) AS a").get(BigInt(r.tx_id)).a,
    label: r.label || `${r.n_entries} entr${r.n_entries === 1 ? "y" : "ies"}` })) };
}

// Tampering, for the demo: a second connection without the extension edits
// a ledgered row the way an attacker with file access would (drop the
// triggers, update, put the triggers back). immu_audit then reports it.
let tampered = null;
function rawEdit(id, value) {
  const raw = new DatabaseSync(dbFile);
  raw.exec("PRAGMA busy_timeout = 10000");
  const trg = raw.prepare("SELECT name, sql FROM sqlite_master WHERE type = 'trigger' AND tbl_name = 'prescriptions'").all();
  raw.exec("BEGIN IMMEDIATE");
  for (const x of trg) raw.exec(`DROP TRIGGER "${x.name}"`);
  raw.prepare("UPDATE prescriptions SET fills_left = ? WHERE id = ?").run(value, id);
  for (const x of trg) raw.exec(x.sql);
  raw.exec("COMMIT");
  raw.close();
}
function tamper({ id }) {
  if (tampered) throw new Error("already tampered; restore first");
  const row = db.prepare("SELECT id, fills_left FROM prescriptions WHERE id = ?").get(id ?? -1) ||
    // one of the newest, so its ledger transaction is in the live view's chain
    db.prepare("SELECT id, fills_left FROM (SELECT id, fills_left FROM prescriptions ORDER BY id DESC LIMIT 20) ORDER BY random() LIMIT 1").get();
  const t = new Trace("outside", "tamper", "Someone edits the file directly");
  const t0 = now();
  rawEdit(row.id, 99);
  t.lines.push({ code: `$ sqlite3 app.db  # no extension loaded\nDROP TRIGGER _immu_au_prescriptions; ...\nUPDATE prescriptions SET fills_left = 99 WHERE id = ${row.id};\nCREATE TRIGGER _immu_au_prescriptions ...  -- triggers put back`, ms: since(t0) });
  tampered = { id: row.id, was: row.fills_left };
  t.done(`prescription #${row.id}: fills_left ${row.fills_left} → 99, behind the ledger's back`, { rx: row.id });
  return tampered;
}
function restore() {
  if (!tampered) return {};
  const t = new Trace("outside", "tamper", "File restored");
  const t0 = now();
  rawEdit(tampered.id, tampered.was);
  t.lines.push({ code: `$ sqlite3 app.db  # same trick, old value back\nUPDATE prescriptions SET fills_left = ${tampered.was} WHERE id = ${tampered.id};`, ms: since(t0) });
  t.done(`prescription #${tampered.id} back to ${tampered.was}`, { rx: tampered.id, restored: true });
  tampered = null;
  return {};
}

// The inspector's trusted states: each verification starts from the last one
// and moves it forward (consistency proofs), as a long-lived client would.
const trusted = { ledger: null };

// Row ids are handed out here, for the app's own writes and for every
// planned visit, so a visit carries its ids to whichever counter serves it.
const ids = {};
for (const t of ["sales", "prescriptions", "dispenses"]) ids[t] = db.prepare(`SELECT ifnull(max(id), 0) AS m FROM ${t}`).get().m;
const nextId = (t) => ++ids[t];

// ---- app actions -----------------------------------------------------------------
function state() {
  const s = new Trace("sqlite", "read", "Load shelf and counter (plain tables)");
  const products = s.sql("all", "SELECT * FROM products ORDER BY id");
  const sales = s.sql("get", "SELECT count(*) AS n, ifnull(sum(cents), 0) AS cents FROM sales WHERE at >= date('now')");
  s.done();
  const l = new Trace("immu-sqlite", "read", "Load prescriptions and dispensing log (ledgered tables)");
  const prescriptions = l.sql("all", "SELECT p.*, pr.name AS drug, pr.kind FROM prescriptions p JOIN products pr ON pr.id = p.product_id ORDER BY p.id DESC LIMIT 30");
  const dispenses = l.sql("all", `SELECT d.*, pr.name AS drug, pr.kind
    FROM dispenses d JOIN products pr ON pr.id = d.product_id ORDER BY d.id DESC LIMIT 30`);
  const cd = l.sql("get", "SELECT count(*) AS n FROM dispenses d JOIN products pr ON pr.id = d.product_id WHERE pr.kind = 'cd'").n;
  l.done("plain and ledgered tables join like any other");
  const head = db.prepare("SELECT max(tx_id) AS tx FROM _immu_tx").get().tx || 0;
  return { products, sales, prescriptions, dispenses, cd_dispenses: cd, ledger_tx: head, tampered,
    trusted: { ledger: trusted.ledger ? stateTx(trusted.ledger) : 0 } };
}

function sell({ product_id, qty }) {
  const t = new Trace("sqlite", "write", "Counter sale");
  if (!Number.isInteger(qty) || qty < 1) throw new Error("quantity must be a whole number, 1 or more");
  t.exec("BEGIN IMMEDIATE");
  try {
    const p = t.sql("get", "SELECT kind, price_cents, stock FROM products WHERE id = ?", product_id);
    if (!p || p.kind !== "otc") throw new Error("only counter (OTC) products are sold without a prescription");
    if (p.stock < qty) throw new Error(`only ${p.stock} in stock`);
    t.sql("run", "UPDATE products SET stock = stock - ? WHERE id = ?", qty, product_id);
    const at = today();
    const id = nextId("sales");
    t.sql("run", "INSERT INTO sales (id, product_id, qty, cents, at) VALUES (?, ?, ?, ?, ?)", id, product_id, qty, qty * p.price_cents, at);
    t.exec("COMMIT");
    plan.applied({ stock: [[product_id, -qty]] });
    var cents = qty * p.price_cents;
  } catch (e) { t.exec("ROLLBACK"); t.done("rolled back: " + e.message); throw e; }
  t.done("plain SQLite: no ledger, no proof");
  return { cents };
}

function prescribe({ patient, prescriber, product_id, qty, fills }) {
  const t = new Trace("immu-sqlite", "write", "New prescription");
  const p = db.prepare("SELECT kind FROM products WHERE id = ?").get(product_id);
  if (!p || p.kind === "otc") throw new Error("pick a prescription product");
  if (!patient || !prescriber || !(qty > 0) || !(fills > 0)) throw new Error("patient, prescriber, quantity and fills are required");
  t.exec("BEGIN IMMEDIATE");
  try {
    var id = nextId("prescriptions");
    t.sql("run", "INSERT INTO prescriptions (id, patient, prescriber, product_id, qty, fills_left, issued) VALUES (?, ?, ?, ?, ?, ?, ?)",
      id, patient, prescriber, product_id, qty, fills, today());
    t.sql("run", NOTE_SQL, `prescription #${id}`);
    t.exec("COMMIT");
  } catch (e) { t.exec("ROLLBACK"); t.done("rolled back: " + e.message); throw e; }
  t.done("one SQLite commit = one immudb-format transaction (plus its note, a plain row)", { tx: ledgerHead() });
  plan.applied({ rx: { id, product_id, qty, fills_left: fills, kind: p.kind, patient } });
  return { id };
}

function dispense({ rx_id, pharmacist }) {
  const t = new Trace("immu-sqlite", "write", `Dispense prescription #${rx_id}`);
  let id, cd, qty, product;
  t.exec("BEGIN IMMEDIATE");
  try {
    const rx = t.sql("get", "SELECT p.*, pr.kind, pr.name AS drug, pr.stock FROM prescriptions p JOIN products pr ON pr.id = p.product_id WHERE p.id = ?", rx_id);
    if (!rx) throw new Error("no such prescription");
    if (rx.fills_left < 1) throw new Error("no fills left on this prescription");
    if (rx.stock < rx.qty) throw new Error(`only ${rx.stock} in stock`);
    const at = today();
    t.sql("run", "UPDATE products SET stock = stock - ? WHERE id = ?", rx.qty, rx.product_id);           // plain
    id = nextId("dispenses"); qty = rx.qty; product = rx.product_id;
    t.sql("run", "INSERT INTO dispenses (id, rx_id, product_id, qty, pharmacist, at) VALUES (?, ?, ?, ?, ?, ?)",
      id, rx_id, rx.product_id, rx.qty, pharmacist, at);                                                  // ledgered
    t.sql("run", "UPDATE prescriptions SET fills_left = fills_left - 1 WHERE id = ?", rx_id);           // ledgered
    t.sql("run", NOTE_SQL, `dispense #${id}`);                                                           // plain
    cd = rx.kind === "cd";
    t.exec("COMMIT");
  } catch (e) { t.exec("ROLLBACK"); t.done("rolled back: " + e.message); throw e; }
  t.done("stock (plain) and dispense + prescription (ledgered) in one commit",
    { tx: ledgerHead(), plain: true, cd });
  plan.applied({ stock: [[product, -qty]], fills: [[rx_id, -1]], dispense: id });
  return { id };
}

function verifyDispense({ id }) {
  const t = new Trace("immu-sqlite", "proof", `Prove dispense #${id} to an inspector`);
  const row = t.sql("get", "SELECT * FROM dispenses WHERE id = ?", id);
  if (!row) throw new Error("no such dispense");
  const since = trusted.ledger ? stateTx(trusted.ledger) : 0;
  const proof = t.sql("get", "SELECT immu_verifiable_sql_get('dispenses', ?, ?) AS p", BigInt(id), BigInt(since)).p;
  const st = t.sql("get", "SELECT immu_verify_sql_entry(?, ?, ?) AS state", proof, expect("dispenses", row), trusted.ledger).state;
  if (!st) { const e = db.prepare("SELECT immu_verify_error() AS e").get().e; t.done("NOT verified: " + e, { ok: false }); return { ok: false, error: e }; }
  trusted.ledger = st;
  t.done(`verified: row is in the ledger, consistent with trusted tx ${since} → ${stateTx(st)}`, { ok: true, trusted: stateTx(st) });
  return { ok: true, proof_bytes: proof.length, from: since, to: stateTx(st) };
}

function verifyPrescription({ id }) {
  const t = new Trace("immu-sqlite", "proof", `Prove prescription #${id} is current`);
  const row = t.sql("get", "SELECT * FROM prescriptions WHERE id = ?", id);
  if (!row) throw new Error("no such prescription");
  const since = trusted.ledger ? stateTx(trusted.ledger) : 0;
  const msg = t.sql("get", "SELECT immu_verifiable_latest('prescriptions', ?, ?) AS m", BigInt(id), BigInt(since)).m;
  const r = t.sql("get", "SELECT immu_verify_latest(?, ?, 1, ?) AS r", msg, expect("prescriptions", row), trusted.ledger).r;
  if (!r) { const e = db.prepare("SELECT immu_verify_error() AS e").get().e; t.done("NOT verified: " + e, { ok: false, rx: id }); return { ok: false, error: e }; }
  const out = JSON.parse(r);
  trusted.ledger = Buffer.from(out.state, "hex");
  t.done(`${out.status}, ${out.strength} by the index: ${row.fills_left} fills left is the latest value (entry tx ${out.entry_tx})`,
    { ok: true, trusted: stateTx(trusted.ledger), entry_tx: out.entry_tx });
  return { ok: true, ...out, proof_bytes: msg.length };
}

// Morning delivery: low stock topped up (plain SQLite).
function restock() {
  const t = new Trace("sqlite", "write", "Wholesaler delivery");
  t.exec("BEGIN IMMEDIATE");
  try {
    var low = t.sql("all", "SELECT id, stock FROM products WHERE stock < 120");
    t.sql("run", "UPDATE products SET stock = stock + 240 WHERE stock < 120");
    t.exec("COMMIT");
  } catch (e) { t.exec("ROLLBACK"); t.done("rolled back: " + e.message); throw e; }
  t.done(`${low.length} products restocked; plain table, no proof needed`);
  plan.applied({ stock: low.map((p) => [p.id, 240]) });
  return { restocked: low.length };
}

function audit() {
  const t = new Trace("immu-sqlite", "proof", "Audit the whole file");
  const rows = t.sql("all", "SELECT * FROM immu_audit");
  t.done(rows.length ? rows.map((r) => `${r.check}: ${r.table_name} #${r.pk} (tx ${r.tx_id}): ${r.detail}`).join("; ")
    : "0 findings: every ledgered row matches the ledger", { findings: rows.map((r) => ({ tx: r.tx_id, table: r.table_name, pk: r.pk, check: r.check })) });
  return { findings: rows };
}

// ---- two counters ----------------------------------------------------------------
// The pharmacy has two counters, and each counter is its own writer: its own
// SQLite connection to app.db, in its own worker thread (counter.mjs). A
// visit is planned once (plan below), with its row ids fixed, and then
// served by whichever counter is free.
function broadcast(obj) {
  const msg = `data: ${JSON.stringify(obj)}\n\n`;
  for (const c of clients) c.write(msg);
}
const counterStats = {};
let rushing = null; // the running rush, if any
let statsTimer = null;
function counterSnapshot() { return Object.values(counterStats).map(({ counter, busy, served, ms, errors }) => ({ counter, busy, served, ms, errors })); }
function pushCounters() { // at most every 100 ms
  if (statsTimer) return;
  statsTimer = setTimeout(() => { statsTimer = null; broadcast({ counters: counterSnapshot() }); }, 100);
}
class Counter {
  constructor(counter) {
    this.pending = new Map(); this.n = 0;
    counterStats[counter] = { counter, busy: false, served: 0, ms: 0, errors: 0 };
    this.w = new Worker(new URL("./counter.mjs", import.meta.url), { workerData: { role: "counter", counter, dbFile, ext: EXT,
      checkpointer: !!CHECKPOINT_MS, writerLock } });
    this.ready = new Promise((res, rej) => { this.w.once("error", rej); this.onReady = res; });
    this.w.on("message", (m) => {
      if (m.ready) return this.onReady();
      if (m.op) {
        const op = { id: ++seq, at: Date.now(), ...m.op, bulk: !!rushing };
        if (rushing && op.kind === "write") rushing.tx[op.store] = (rushing.tx[op.store] || 0) + 1;
        broadcast(op);
      }
      if (m.done) { this.pending.get(m.id)(m.done); this.pending.delete(m.id); }
    });
  }
  send(msg) { const id = ++this.n; return new Promise((res) => { this.pending.set(id, res); this.w.postMessage({ id, ...msg }); }); }
  run(visit) { return this.send({ visit }); }
  runBatch(visits) { return this.send({ visits }); }
}
const counters = { 1: new Counter(1), 2: new Counter(2) };
await Promise.all(Object.values(counters).map((c) => c.ready));
let ckpt = null;
if (CHECKPOINT_MS) {
  ckpt = new Worker(new URL("./counter.mjs", import.meta.url), { workerData: { role: "checkpointer", dbFile, every: CHECKPOINT_MS } });
  await new Promise((res) => ckpt.once("message", res));
}
const ckptStats = () => (ckpt ? new Promise((res) => { ckpt.once("message", (m) => res(m.stats)); ckpt.postMessage({ stats: true }); }) : null);

// Visits: planned once, served by one of the counters. The plan keeps its
// own model of stock and fills, so every planned visit is valid in whatever
// order the two counters serve them; stock from a delivery and a new
// prescription count for later visits only once they have been served.
const FIRST = ["Ava", "Ben", "Chloé", "Diego", "Emma", "Farid", "Grace", "Hiro", "Ines", "Jonas", "Kemi", "Lars", "Mia", "Noah", "Olu", "Priya", "Quinn", "Rosa", "Sven", "Tara", "Umar", "Vera", "Wen", "Yusuf", "Zoe"];
const LAST = ["Adams", "Berg", "Costa", "Diallo", "Eriksen", "Fischer", "García", "Hansen", "Ito", "Kowalski", "Lindgren", "Moreau", "Nakamura", "Okafor", "Petrov", "Rossi", "Schmidt", "Tanaka", "Novak", "Weber", "Yilmaz", "Zimmer"];
const DOCS = ["Dr. R. Weiss", "Dr. A. Nkemelu", "Dr. L. Moreau", "Dr. S. Haddad"];
const STAFF = ["A. Okafor", "J. Lindqvist", "M. Haddad"];
const pickOne = (a) => a[Math.floor(Math.random() * a.length)];
const plan = {
  m: null, visits: new Map(), vid: 0,
  init() {
    this.m = {
      products: new Map(db.prepare("SELECT id, name, kind, price_cents, stock FROM products").all().map((p) => [p.id, p])),
      rx: new Map(db.prepare("SELECT p.id, p.product_id, p.qty, p.fills_left, p.patient, pr.kind FROM prescriptions p JOIN products pr ON pr.id = p.product_id").all()
        .map((r) => [r.id, { ...r, ready: true }])),
      dispenses: db.prepare("SELECT id FROM dispenses ORDER BY id DESC LIMIT 200").all().map((d) => d.id),
    };
  },
  // The app's own writes (buttons) change the same stock and fills.
  applied({ stock = [], fills = [], rx, dispense }) {
    if (!this.m) return;
    for (const [id, d] of stock) this.m.products.get(id).stock += d;
    for (const [id, d] of fills) { const r = this.m.rx.get(id); if (r) r.fills_left += d; }
    if (rx) this.m.rx.set(rx.id, { ...rx, ready: true });
    if (dispense) this.m.dispenses.push(dispense);
  },
  make(kind, pharmacist) {
    if (!this.m) this.init();
    const m = this.m, at = today(), x = { vid: ++this.vid, kind, at, pharmacist: pharmacist || pickOne(STAFF) };
    const products = [...m.products.values()];
    const disp = (rx, p) => ({ id: nextId("dispenses"), rx_id: rx.id, product_id: p.id, qty: rx.qty, cd: p.kind === "cd" });
    if (kind === "refill") {
      const rxs = [...m.rx.values()].filter((r) => r.ready && r.fills_left > 0 && r.id !== tampered?.id && m.products.get(r.product_id).stock >= r.qty);
      if (!rxs.length) return this.make("newrx", pharmacist);
      const r = pickOne(rxs), p = m.products.get(r.product_id);
      x.disp = disp(r, p);
      r.fills_left--; p.stock -= r.qty;
      x.say = { patient: r.patient.split(" ")[0], fills_after: r.fills_left };
    } else if (kind === "newrx" || kind === "cd") {
      const want = kind === "cd" ? "cd" : "rx", qty = pickOne([14, 20, 21, 28, 30]);
      const ps = products.filter((p) => p.kind === want && p.stock >= Math.max(30, qty));
      if (!ps.length) throw new Error("out of stock until the next delivery");
      const p = pickOne(ps), fills = 1 + Math.floor(Math.random() * 3);
      const r = { id: nextId("prescriptions"), patient: `${pickOne(FIRST)} ${pickOne(LAST)}`, prescriber: pickOne(DOCS), product_id: p.id, qty, fills_left: fills, issued: at };
      x.rx = r; x.disp = disp(r, p);
      m.rx.set(r.id, { id: r.id, product_id: p.id, qty, fills_left: fills - 1, patient: r.patient, kind: p.kind, ready: false });
      p.stock -= qty;
      x.say = { product: p.name };
    } else if (kind === "otc") {
      const ps = products.filter((p) => p.kind === "otc" && p.stock > 0);
      if (!ps.length) throw new Error("out of stock until the next delivery");
      const p = pickOne(ps);
      x.sale = { id: nextId("sales"), product_id: p.id, qty: 1, cents: p.price_cents };
      p.stock -= 1;
      x.say = { product: p.name, cents: p.price_cents };
    } else if (kind === "restock") {
      x.restock = products.filter((p) => p.stock < 120).map((p) => ({ id: p.id, add: 240 }));
      x.say = { n: x.restock.length };
    } else if (kind === "inspector" || kind === "audit") {
      x.dispense_id = m.dispenses.length ? pickOne(m.dispenses.slice(-60)) : null;
    } else throw new Error("unknown visit " + kind);
    this.visits.set(x.vid, x);
    return x;
  },
  complete(vid, error) {
    const x = this.visits.get(vid), m = this.m;
    this.visits.delete(vid);
    if (!x || !m || error) return;
    if (x.rx) { const r = m.rx.get(x.rx.id); if (r) r.ready = true; }
    if (x.disp) m.dispenses.push(x.disp.id);
    if (x.restock) for (const r of x.restock) m.products.get(r.id).stock += r.add;
  },
};
const visitOut = (x) => ({ vid: x.vid, kind: x.kind, say: x.say, cd: !!x.disp?.cd, dispense_id: x.dispense_id ?? x.disp?.id });

// Proof visits (inspector, auditor) are reads and proofs, not writes: they
// run on the app's own connection, timed the same way.
async function proofVisit(x) {
  if (!x.dispense_id) return { ms: 0, ok: true, text: "Nothing dispensed yet" };
  const tm = { local: 0 };
  const r = await timing.run(tm, () => (x.kind === "audit" ? audit() : verifyDispense({ id: x.dispense_id })));
  if (x.kind === "audit") return { ms: tm.local, ok: !r.findings.length, text: r.findings.length ? `immu_audit: ${r.findings.length} finding(s) ✕` : "immu_audit: 0 findings ✓" };
  return { ms: tm.local, ok: r.ok, text: r.ok ? "Proof verified ✓" : "Proof FAILED ✕" };
}

async function serve({ counter, vid }) {
  const x = plan.visits.get(vid);
  if (!x || !counters[counter]) throw new Error("no such visit or counter");
  const st = counterStats[counter];
  st.busy = true; pushCounters();
  let r;
  try {
    r = x.kind === "inspector" || x.kind === "audit" ? await proofVisit(x) : await counters[counter].run(x);
  } catch (e) { r = { ms: 0, error: e.message }; }
  st.busy = false; st.served++; st.ms += r.ms; if (r.error) st.errors++;
  plan.complete(vid, r.error);
  pushCounters();
  return { ok: !r.error && r.ok !== false, ...r };
}

// A day starts from the database as it is.
async function startDay() {
  if (rushing) throw new Error("a rush is running");
  plan.visits.clear();
  plan.init();
  for (const c of Object.values(counterStats)) Object.assign(c, { served: 0, ms: 0, errors: 0 });
  broadcast({ counters: counterSnapshot() });
  return { ok: true };
}

// Rush: n customers arrive at once, and the two counters serve them in real
// time, as fast as the database allows: every commit durable, nothing scaled
// or delayed. counters: 1 serves with one counter, to measure what the
// second adds. batch: k > 1 lets each counter serve up to k waiting
// customers in one transaction (group commit).
async function serveBatch(counter, xs) {
  const st = counterStats[counter];
  st.busy = true; pushCounters();
  const r = await counters[counter].runBatch(xs);
  st.busy = false; st.served += xs.length; st.ms += r.ms; if (r.error) st.errors += xs.length;
  for (const x of xs) plan.complete(x.vid, r.error);
  pushCounters();
  return r;
}
async function rush({ n = 200, counters: nc = 2, batch = 1 }) {
  batch = Math.max(1, Math.min(50, batch | 0));
  nc = nc === 1 ? 1 : 2;
  if (rushing) throw new Error("a rush is already running");
  n = Math.max(20, Math.min(1000, n | 0));
  if (!plan.m) plan.init();
  // Setup, not timed: a delivery big enough for the rush.
  const top = [...plan.m.products.values()].map((p) => ({ id: p.id, add: Math.max(0, (p.kind === "otc" ? n : 4 * n) - p.stock) })).filter((t) => t.add > 0);
  if (top.length) {
    db.exec("BEGIN IMMEDIATE");
    for (const t of top) db.prepare("UPDATE products SET stock = stock + ? WHERE id = ?").run(t.add, t.id);
    db.exec("COMMIT");
    for (const t of top) plan.m.products.get(t.id).stock += t.add;
  }
  const list = [];
  for (let i = 0; i < n; i++) {
    const x = Math.random(), kind = x < 0.42 ? "otc" : x < 0.68 ? "refill" : x < 0.88 ? "newrx" : "cd";
    try { list.push(plan.make(kind)); } catch { list.push(plan.make("otc")); }
  }
  for (const c of Object.values(counterStats)) Object.assign(c, { served: 0, ms: 0, errors: 0 }); // this rush's counts
  const t0 = now();
  const res = { served: 0, ms: null, errors: 0, lockms: 0 };
  rushing = { tx: {} };
  const progress = (done) => broadcast({ rush: { n, batch, elapsed: since(t0), done, ...res, tx: rushing.tx, kinds: list.reduce((a, x) => ((a[x.kind] = (a[x.kind] || 0) + 1), a), {}) }, counters: counterSnapshot() });
  progress(false);
  const tick = setInterval(() => progress(false), 150);
  try {
    let i = 0;
    await Promise.all([1, 2].slice(0, nc).map(async (k) => {
      while (i < list.length) {
        const xs = list.slice(i, i + batch); i += xs.length;
        const r = batch > 1 ? await serveBatch(k, xs) : await serve({ counter: k, vid: xs[0].vid });
        res.served += xs.length; res.lockms += r.lockms || 0; if (r.error) res.errors += xs.length;
      }
    }));
    res.ms = since(t0);
  } finally { clearInterval(tick); }
  progress(true);
  const out = { n, batch, counters: nc, ...res, tx: rushing.tx, writer_queue: WRITER_QUEUE, checkpointer: CHECKPOINT_MS ? { every_ms: CHECKPOINT_MS, ...(await ckptStats()) } : null };
  rushing = null;
  return out;
}

// ---- benchmark -------------------------------------------------------------------
let bdb = null;
function benchDb() {
  if (bdb) return bdb;
  bdb = new DatabaseSync(join(DATA, "bench.db"), { allowExtension: true });
  load(bdb, EXT);
  bdb.exec("PRAGMA journal_mode = WAL");
  durable(bdb);
  bdb.prepare("SELECT immu_init('bench')").get();
  bdb.exec(`CREATE TABLE IF NOT EXISTS plain_rows (id INTEGER PRIMARY KEY, v TEXT NOT NULL) STRICT;
            CREATE TABLE IF NOT EXISTS ledger_rows (id INTEGER PRIMARY KEY, v TEXT NOT NULL) STRICT;`);
  bdb.prepare("SELECT immu_enable('ledger_rows')").get();
  return bdb;
}

let benching = false;
async function bench({ n = 200 }) {
  if (benching) throw new Error("a benchmark is already running");
  benching = true;
  try {
    n = Math.max(20, Math.min(2000, n | 0));
    const b = benchDb();
    const q = (sql) => prep(b, sql);
    const value = JSON.stringify({ site: "corner-pharmacy", drug: "Morphine sulfate 10 mg tablets", qty: 20, pharmacist: "A. Okafor", at: today(), pad: "x".repeat(40) });
    const base = (q("SELECT ifnull(max(id), 0) AS m FROM plain_rows").get().m) + 1;
    const WARM = 10;
    const ids = Array.from({ length: n + WARM }, (_, i) => base + i); // the last WARM ids are warm-up rows
    const pick = () => ids[(Math.random() * n) | 0];
    const results = [];
    const run = async (workload, store, code, fn) => {
      for (let i = 0; i < WARM; i++) await fn(n + i, true);
      const ts = [];
      const t0 = now();
      for (let i = 0; i < n; i++) { const t = now(); await fn(i, false); ts.push(Number(now() - t) / 1e3); }
      const wall = since(t0);
      ts.sort((a, b) => a - b);
      results.push({ workload, store, code, n, median_us: ts[n >> 1], p95_us: ts[Math.floor(n * 0.95)], ops_s: Math.round(n / (wall / 1000)) });
    };
    // write: one durable single-row commit each
    const ledgerTx = [];
    await run("write", "sqlite", `db.prepare("INSERT INTO plain_rows (id, v) VALUES (?, ?)").run(id, value)`,
      (i) => q("INSERT INTO plain_rows (id, v) VALUES (?, ?)").run(ids[i], value));
    await run("write", "immu-sqlite", `db.prepare("INSERT INTO ledger_rows (id, v) VALUES (?, ?)").run(id, value)`,
      (i, w) => { q("INSERT INTO ledger_rows (id, v) VALUES (?, ?)").run(ids[i], value);
        if (!w) ledgerTx.push(q("SELECT max(tx_id) AS t FROM _immu_tx").get().t); });
    // read: point read by key
    await run("read", "sqlite", `db.prepare("SELECT v FROM plain_rows WHERE id = ?").get(id)`,
      () => q("SELECT v FROM plain_rows WHERE id = ?").get(pick()));
    await run("read", "immu-sqlite", `db.prepare("SELECT v FROM ledger_rows WHERE id = ?").get(id)`,
      () => q("SELECT v FROM ledger_rows WHERE id = ?").get(pick()));
    // proof: fetch a transaction or a row with its proof and verify it
    const { table_id } = q("SELECT table_id FROM _immu_tables WHERE name = 'ledger_rows'").get();
    const benchExpect = (id, v) => JSON.stringify({ db: "bench", table_id,
      key: [{ col_id: 1, type: "INTEGER", value: id }],
      row: [{ col_id: 1, type: "INTEGER", value: id }, { col_id: 2, type: "VARCHAR", value: v }] });
    const pickOf = (a) => a[(Math.random() * a.length) | 0];
    await run("prove + verify tx", "immu-sqlite",
      `db.prepare("SELECT immu_verify_tx(immu_verifiable_tx(?, 0), ?, NULL)").get(BigInt(tx), expect)`,
      () => { const tx = pickOf(ledgerTx); const r = q("SELECT immu_verify_tx(immu_verifiable_tx(?, 0), ?, NULL) AS s").get(BigInt(tx), JSON.stringify({ db: "bench", tx })); if (!r.s) throw new Error("bench proof failed"); });
    await run("prove + verify row", "immu-sqlite",
      `db.prepare("SELECT immu_verify_sql_entry(immu_verifiable_sql_get('ledger_rows', ?, 0), ?, NULL)").get(BigInt(id), expect)`,
      () => { const id = pick();
        const r = q("SELECT immu_verify_sql_entry(immu_verifiable_sql_get('ledger_rows', ?, 0), ?, NULL) AS s").get(BigInt(id), benchExpect(id, value));
        if (!r.s) throw new Error("bench row proof failed"); });
    return { n, results, node: process.version, sqlite: db.prepare("SELECT sqlite_version() AS v").get().v,
      immu: JSON.parse(db.prepare("SELECT immu_version() AS v").get().v).version, platform: `${process.platform} ${process.arch}` };
  } finally { benching = false; }
}

// ---- HTTP ------------------------------------------------------------------------
const TYPES = { ".html": "text/html; charset=utf-8", ".js": "text/javascript", ".css": "text/css", ".svg": "image/svg+xml" };
const routes = {
  "GET /api/state": () => state(),
  "POST /api/sell": (b) => sell(b),
  "POST /api/prescribe": (b) => prescribe(b),
  "POST /api/dispense": (b) => dispense(b),
  "POST /api/verify/dispense": (b) => verifyDispense(b),
  "POST /api/verify/prescription": (b) => verifyPrescription(b),
  "POST /api/restock": () => restock(),
  "POST /api/audit": () => audit(),
  "GET /api/chain": () => chain(),
  "POST /api/tamper": (b) => tamper(b),
  "POST /api/restore": () => restore(),
  "POST /api/bench": (b) => bench(b),
  "POST /api/day": () => startDay(),
  "POST /api/visit": (b) => visitOut(plan.make(b.kind, b.pharmacist)),
  "POST /api/serve": (b) => serve(b),
  "POST /api/rush": (b) => rush(b),
};

// ---- middleware: LAN-only guard and access log ------------------------------------
function privateAddr(a = "") {
  a = a.replace(/^::ffff:/, "");
  if (a === "::1" || a.startsWith("127.")) return true;
  if (/^10\./.test(a) || /^192\.168\./.test(a) || /^169\.254\./.test(a)) return true;
  const m = /^172\.(\d+)\./.exec(a);
  if (m && +m[1] >= 16 && +m[1] <= 31) return true;
  return /^f[cd][0-9a-f]{2}:/i.test(a) || /^fe[89ab][0-9a-f]:/i.test(a); // IPv6 ULA, link-local
}
const seen = new Set();
const middleware = [
  (req, res) => {
    const ip = req.socket.remoteAddress;
    if (privateAddr(ip)) return true;
    res.writeHead(403, { "content-type": "text/plain" });
    res.end("Corner Pharmacy serves the local network only.\n");
    console.log(`refused ${ip} ${req.method} ${req.url}`);
    return false;
  },
  (req) => {
    const ip = req.socket.remoteAddress.replace(/^::ffff:/, "");
    if (!seen.has(ip)) { seen.add(ip); console.log(`client ${ip} connected`); }
    return true;
  },
];

http.createServer(async (req, res) => {
  for (const mw of middleware) if (!mw(req, res)) return;
  let url;
  try { url = new URL(req.url, "http://x"); } catch { res.writeHead(400); return res.end("bad request"); }
  if (url.pathname === "/api/events") {
    res.writeHead(200, { "content-type": "text/event-stream", "cache-control": "no-cache", connection: "keep-alive" });
    res.write(": hello\n\n");
    clients.add(res);
    req.on("close", () => clients.delete(res));
    return;
  }
  const route = routes[`${req.method} ${url.pathname}`];
  if (route) {
    let body = "";
    for await (const c of req) body += c;
    try {
      const tm = { local: 0 };
      let out = await timing.run(tm, () => route(body ? JSON.parse(body) : {}, url.searchParams));
      if (out && typeof out === "object" && !Array.isArray(out) && url.pathname !== "/api/state") out = { ...out, timing: tm };
      res.writeHead(200, { "content-type": "application/json" });
      res.end(JSON.stringify(out ?? {}, (k, v) => (Buffer.isBuffer(v) || v instanceof Uint8Array ? `<${v.length} bytes>` : typeof v === "bigint" ? Number(v) : v)));
    } catch (e) {
      res.writeHead(400, { "content-type": "application/json" });
      res.end(JSON.stringify({ error: e.message }));
    }
    return;
  }
  if (url.pathname === "/how-it-works.svg") { // the diagram lives in docs/, one copy for both
    res.writeHead(200, { "content-type": "image/svg+xml" });
    res.end(readFileSync(join(ROOT, "docs/how-it-works.svg")));
    return;
  }
  const file = normalize(join(HERE, "public", url.pathname === "/" ? "index.html" : url.pathname));
  if (!file.startsWith(join(HERE, "public")) || !existsSync(file)) { res.writeHead(404); res.end("not found"); return; }
  res.writeHead(200, { "content-type": TYPES[extname(file)] || "application/octet-stream" });
  res.end(readFileSync(file));
}).listen(PORT, HOST, () => {
  console.log(`Corner Pharmacy on http://127.0.0.1:${PORT}  (SQLite ${db.prepare("SELECT sqlite_version() AS v").get().v}; ${dbFile})`);
  if (HOST !== "127.0.0.1" && HOST !== "localhost") {
    const lan = Object.values(networkInterfaces()).flat().filter((i) => i && i.family === "IPv4" && !i.internal && privateAddr(i.address));
    for (const i of lan) console.log(`  on your network:  http://${i.address}:${PORT}`);
    console.log("  the database stays on this machine; only private-network clients are admitted");
  }
});

for (const sig of ["SIGINT", "SIGTERM"]) process.on(sig, async () => { for (const c of Object.values(counters)) c.w.terminate(); ckpt?.terminate(); db.close(); bdb?.close(); process.exit(0); });
