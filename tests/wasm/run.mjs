// SPDX-License-Identifier: AGPL-3.0-only
// Tests of the WebAssembly build (wasm/README.md), run by `make wasm-test`.
// usage: node run.mjs IMMU_SQLITE_WASM NATIVE_LOADABLE WRAPPERS_DIR WORK_DIR
//
//  1. The wrapper scenario (tests/wrappers: scenario.sql, checks.tsv,
//     report.sql, unchanged) in WAL mode (every connection of this build
//     uses exclusive locking). The report
//     goes to WORK_DIR/WWASM.out; `make wasm-test` then runs the native
//     tests/wrappers/wrapcheck on it, which verifies the state and the
//     proofs made here with the C verifier.
//  2. The same scenario with a rollback journal (the scenario's WAL pragma
//     removed): same ledger entries.
//  3. Native <-> WebAssembly on one file image, both directions: structure
//     check, audit, proofs made on one side verified on the other, a
//     transaction appended natively and read back here.
//  4. A changed byte in the file image is found by immu_audit here.
//  5. A crash at every write, truncate, sync and delete of a commit, in both
//     journal modes: after reopening, the ledger is clean and holds the
//     transaction if and only if the commit had returned.
//  6. A host exception in the VFS reaches the caller as the error's cause.
import { readFileSync, writeFileSync, rmSync } from "node:fs";
import { join } from "node:path";
import { DatabaseSync } from "node:sqlite";
import { webcrypto } from "node:crypto";
import { instantiate, SqliteError } from "../../wasm/immu-sqlite.mjs";
import { MemVfs } from "../../wasm/memvfs.mjs";
import { load } from "../../bindings/node/index.mjs";

const [wasmPath, nativeExt, wdir, work] = process.argv.slice(2);
const wasm = await WebAssembly.compile(readFileSync(wasmPath));
const read = (n) => readFileSync(join(wdir, n), "utf8");
const hex = (b) => Buffer.from(b).toString("hex").toUpperCase();

let checks = 0, failed = 0;
function check(ok, what, detail = "") {
  checks++;
  if (ok) return;
  failed++;
  console.log("FAIL:", what, detail);
}
function expectError(what, fn, want) {
  try { fn(); check(false, what, "(no error)"); }
  catch (e) { check(String(e.message).includes(want), what, "-> " + e.message); }
}

const tsv = read("checks.tsv").split("\n").filter((l) => l && !l.startsWith("#")).map((l) => {
  const i = l.indexOf("\t"), j = l.indexOf("\t", i + 1);
  return [l.slice(0, i), l.slice(i + 1, j), l.slice(j + 1)];
});

// ---- 1 and 2: the wrapper scenario -----------------------------------------
// "plain" connections (the extension not loaded) do not exist in this build:
// it is compiled in. That one check is skipped and counted as skipped.
async function scenario(mode) {
  const vfs = new MemVfs(), sqlite = await instantiate(wasm, vfs);
  // The rollback-journal run drops the scenario's PRAGMA journal_mode = WAL;
  // everything else is unchanged.
  const connect = () => sqlite.open("w.db");
  let db = connect();
  const sql = read("scenario.sql");
  db.exec(mode === "wal" ? sql : sql.replace("PRAGMA journal_mode = WAL;", ""));
  db.close();
  let skipped = 0;
  for (const [conn, expect, sql] of tsv) {
    if (conn !== "ext") { skipped++; continue; }
    const k = connect();
    expectError(`${mode}: ${sql}`, () => k.exec(sql), expect.slice("error:".length));
    k.close();
  }
  db = connect();
  const report = Object.fromEntries(db.all(read("report.sql")).map((r) => [r.k, r.v]));
  db.close();
  check(report.journal_mode === (mode === "wal" ? "wal" : "delete"), `${mode}: journal mode`, report.journal_mode);
  check(report.synchronous === "2", `${mode}: synchronous is FULL`, report.synchronous);
  check(report.audit_rows === "0" && report.check_rows === "0", `${mode}: audit and check are clean`);
  check(report.rows === "1:acme:130.0,3:initech:42.0", `${mode}: rows`, report.rows);
  check(report.tx_count === "4", `${mode}: four transactions (immu_enable and three commits)`, report.tx_count);
  for (const k of ["sqlverify_live", "sqlverify_deleted", "sqlverify_since2"]) check(report[k] !== "NULL" && report[k].length > 0, `${mode}: ${k} verifies`);
  check(report.sqlverify_wrong === "NULL", `${mode}: a wrong expectation does not verify`);
  return { report, skipped, vfs, sqlite };
}

const walRun = await scenario("wal");
const delRun = await scenario("delete");
check(walRun.report.entries === delRun.report.entries, "the two journal modes produce the same ledger entries");

// Signing as a Worker would: WebCrypto ECDSA P-256, raw r || s.
const signRun = await (async () => {
  const sqlite = await instantiate(wasm, new MemVfs()), db = sqlite.open("s.db");
  db.exec(`SELECT immu_init('signed'); CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT) STRICT;
           SELECT immu_enable('t'); INSERT INTO t VALUES (1, 'a');`);
  const key = await webcrypto.subtle.generateKey({ name: "ECDSA", namedCurve: "P-256" }, true, ["sign", "verify"]);
  const pub = new Uint8Array(await webcrypto.subtle.exportKey("raw", key.publicKey)); // 04 || x || y
  db.exec("SELECT immu_pin_signer(?)", [pub]);
  expectError("immu_state() with a pinned key and no signer", () => db.value("SELECT immu_state()"), "immu_attach_signature");
  const st = db.value("SELECT immu_state('unsigned')");
  const payload = db.value("SELECT immu_state_digest(?, 'payload')", [st]);
  const sig = new Uint8Array(await webcrypto.subtle.sign({ name: "ECDSA", hash: "SHA-256" }, key.privateKey, payload));
  const signed = db.value("SELECT immu_attach_signature(?, ?, ?)", [st, sig, pub]);
  check(signed instanceof Uint8Array && signed.length > st.length, "a WebCrypto signature is accepted");
  const bad = sig.slice(); bad[bad.length - 1] ^= 1;
  expectError("a wrong signature", () => db.value("SELECT immu_attach_signature(?, ?, ?)", [st, bad, pub]), "does not verify");
  db.close();
  return { signed, pub };
})();

let out = `wrapper=wasm node ${process.version} immu-sqlite.wasm (WAL, exclusive locking)\n`;
const scenarioChecks = checks - failed;
out += `checks=${scenarioChecks}/${checks}\n`;
for (const [k, v] of Object.entries(walRun.report)) out += `${k}=${v}\n`;
out += `signed_state=${hex(signRun.signed)}\nsigner_pub=${hex(signRun.pub)}\n`;
writeFileSync(join(work, "WWASM.out"), out);

// ---- 3: native <-> WebAssembly on one file image ------------------------------
const EXPECT_LIVE = `json_object('db', 'wrappers', 'table_id', 1,
  'key', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 1)),
  'row', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 1),
                    json_object('col_id', 2, 'type', 'VARCHAR', 'value', 'acme'),
                    json_object('col_id', 3, 'type', 'FLOAT', 'value', 130.0)))`;
const image = delRun.vfs.export("w.db");
check(!delRun.vfs.exists("w.db-journal"), "no journal is left after close");
const nativeFile = join(work, "from-wasm.db");
for (const s of ["", "-wal", "-shm", "-journal"]) rmSync(nativeFile + s, { force: true });
writeFileSync(nativeFile, image);
const ndb = new DatabaseSync(nativeFile, { allowExtension: true });
load(ndb, nativeExt);
const n1 = (sql, ...p) => Object.values(ndb.prepare(sql).get(...p) ?? {})[0];
check(n1("SELECT count(*) FROM immu_check") === 0, "native: immu_check is clean on the file written by WebAssembly");
check(n1("SELECT count(*) FROM immu_audit") === 0, "native: immu_audit is clean on the file written by WebAssembly");
// A proof made by WebAssembly, verified natively.
const wdb0 = delRun.sqlite.open("w.db");
const wasmProof = wdb0.value("SELECT immu_verifiable_sql_get('orders', 1, 0)");
wdb0.close();
check(n1(`SELECT immu_verify_sql_entry(?, ${EXPECT_LIVE}, NULL) IS NOT NULL`, wasmProof) === 1, "native verifies a proof made by WebAssembly");
check(n1(`SELECT immu_verify_sql_entry(?, ${EXPECT_LIVE.replace("130.0", "131.0")}, NULL) IS NULL`, wasmProof) === 1, "native rejects it for a different row");
// Native appends a transaction and makes a proof.
ndb.exec("INSERT INTO orders VALUES (5, 'native', 5.5)");
const nativeProof = n1("SELECT immu_verifiable_sql_get('orders', 1, 0)");
const nativeState = n1("SELECT hex(immu_tx_alh(4))");
ndb.close();
const back = new MemVfs();
back.import("w.db", readFileSync(nativeFile));
const bsql = await instantiate(wasm, back), bdb = bsql.open("w.db");
check(bdb.value("SELECT count(*) FROM immu_check") === 0, "wasm: immu_check is clean on the file written natively");
check(bdb.value("SELECT count(*) FROM immu_audit") === 0, "wasm: immu_audit is clean on the file written natively");
check(bdb.value("SELECT customer FROM orders WHERE id = 5") === "native", "wasm reads the row written natively");
check(bdb.value("SELECT hex(immu_tx_alh(4))") === nativeState, "both sides compute the same Alh for transaction 4");
check(bdb.value(`SELECT immu_verify_sql_entry(?, ${EXPECT_LIVE}, NULL) IS NOT NULL`, [nativeProof]) === 1, "wasm verifies a proof made natively");
check(bdb.value(`SELECT immu_verify_sql_entry(?, ${EXPECT_LIVE.replace("acme", "acmf")}, NULL) IS NULL`, [nativeProof]) === 1, "wasm rejects it for a different row");
bdb.close();

// ---- 4: a changed byte in the image --------------------------------------------
{
  const img = back.export("w.db"), needle = Buffer.from("initech");
  const at = Buffer.from(img).indexOf(needle);
  check(at > 0, "the image holds the customer name");
  let found = 0, total = 0;
  // Every occurrence: the table row and the ledger entry (and the index copy).
  for (let i = Buffer.from(img).indexOf(needle); i >= 0; i = Buffer.from(img).indexOf(needle, i + 1)) {
    total++;
    const t = new MemVfs(), copy = img.slice();
    copy[i] ^= 0x01;
    t.import("w.db", copy);
    const s = await instantiate(wasm, t), d = s.open("w.db");
    if (d.value("SELECT count(*) FROM immu_audit") > 0) found++;
    d.close();
  }
  check(total >= 2 && found === total, "immu_audit finds a changed byte in every copy of a value", `${found}/${total}`);
}

// ---- 5: a crash at every file operation of a commit ----------------------------
class CrashVfs {
  constructor(inner) { this.inner = inner; this.ops = 0; this.crashAt = 0; }
  #tick() { this.ops++; if (this.crashAt && this.ops >= this.crashAt) throw new Error("crash"); }
  open(name, flags) {
    const f = this.inner.open(name, flags), self = this;
    return f && {
      read: (b, o) => f.read(b, o), size: () => f.size(), close: () => f.close(),
      write(b, o) { self.#tick(); f.write(b, o); },
      truncate(n) { self.#tick(); f.truncate(n); },
      sync(fl) { self.#tick(); f.sync(fl); },
    };
  }
  delete(name) { this.#tick(); this.inner.delete(name); }
  exists(name) { return this.inner.exists(name); }
}

async function crashRuns(mode) {
  const setup = async (vfs) => {
    const s = await instantiate(wasm, vfs), d = s.open("c.db");
    if (mode === "wal") d.exec("PRAGMA journal_mode = WAL");
    return d;
  };
  const TX = "BEGIN; INSERT INTO orders VALUES (:n, 'c', 1.0); INSERT INTO plain VALUES (:n, 'p'); COMMIT";
  let runs = 0, committed = 0, lost = 0;
  for (let crashAt = 1; ; crashAt++) {
    const mem = new MemVfs(), vfs = new CrashVfs(mem);
    let d = await setup(vfs);
    d.exec(`SELECT immu_init('crash', '{"index":true}');
            CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT NOT NULL, total REAL) STRICT;
            CREATE TABLE plain (id INTEGER PRIMARY KEY, v TEXT);
            SELECT immu_enable('orders')`);
    d.exec(TX.replaceAll(":n", "1"));
    vfs.ops = 0; vfs.crashAt = crashAt;
    let returned = false;
    try { d.exec(TX.replaceAll(":n", "2")); returned = true; } catch (e) { if (!(e instanceof SqliteError)) throw e; }
    const opsOfCommit = vfs.ops;
    // The crash: the instance and its connection are dropped without a
    // close; a new instance opens what the file system holds.
    vfs.crashAt = 0;
    d = await setup(new CrashVfs(mem));
    const tx = d.value("SELECT count(*) FROM _immu_tx"), rows = d.value("SELECT count(*) FROM orders"), plain = d.value("SELECT count(*) FROM plain");
    const clean = d.value("SELECT count(*) FROM immu_audit") === 0 && d.value("SELECT count(*) FROM immu_check") === 0;
    d.close();
    runs++;
    if (rows === 2) committed++;
    if (returned && rows !== 2) lost++;
    check(clean, `${mode}: crash at operation ${crashAt}: the ledger is clean after reopening`);
    check(rows === plain && tx === rows + 1 && (rows === 1 || rows === 2), `${mode}: crash at operation ${crashAt}: plain rows, ledgered rows and transactions agree`, `${rows}/${plain}/${tx}`);
    check(!(returned && rows !== 2), `${mode}: crash at operation ${crashAt}: a commit that returned is there`);
    if (returned && crashAt > opsOfCommit) break; // the crash point is past the commit
  }
  check(lost === 0, `${mode}: no acknowledged commit was lost`);
  return `${mode}: ${runs} crash points, ${committed} with the transaction, ${runs - committed} without`;
}
const crashDelete = await crashRuns("delete");
const crashWal = await crashRuns("wal");

// ---- 6: a host exception is reported with its cause -----------------------------
{
  const mem = new MemVfs(), vfs = new CrashVfs(mem), s = await instantiate(wasm, vfs), d = s.open("e.db");
  d.exec("CREATE TABLE t (x)");
  vfs.ops = 0; vfs.crashAt = 1;
  let err;
  try { d.exec("INSERT INTO t VALUES (1)"); } catch (e) { err = e; }
  check(err instanceof SqliteError && err.cause?.message === "crash", "a VFS exception is the cause of the SqliteError", String(err));
  check((err?.code & 0xff) === 10, "and SQLite reports an I/O error", String(err?.code));
}

console.log(`scenario: ${tsv.length - walRun.skipped} checks per mode, ${walRun.skipped} skipped (needs a connection without the extension)`);
console.log(crashDelete);
console.log(crashWal);
console.log(`wasm memory after the scenario: ${walRun.sqlite.memoryBytes} bytes`);
console.log(`${failed ? "FAILED" : "ok"} wasm-test: ${checks - failed}/${checks} checks`);
process.exit(failed ? 1 : 0);
