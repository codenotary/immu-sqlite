// SPDX-License-Identifier: AGPL-3.0-only
// W4: node:sqlite + loadable extension, through bindings/node (load()).
// usage: node harness.mjs EXT WRAPPERS_DIR WORK_DIR OUT_FILE
import { DatabaseSync } from "node:sqlite";
import { generateKeyPairSync, sign } from "node:crypto";
import { readFileSync, rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { load } from "../../../bindings/node/index.mjs";

const [ext, wdir, work, out] = process.argv.slice(2);
const read = (n) => readFileSync(join(wdir, n), "utf8");
const db = join(work, "w4.db");
for (const s of ["", "-wal", "-shm", "-journal"]) rmSync(db + s, { force: true });

function connect(withExt) {
  const c = new DatabaseSync(db, { allowExtension: withExt });
  if (withExt) { load(c, ext); c.exec(read("connect.sql")); }
  return c;
}

let c = connect(true);
c.exec(read("scenario.sql"));
c.close();

let failed = 0;
const checks = read("checks.tsv").split("\n").filter((l) => l && !l.startsWith("#")).map((l) => {
  const i = l.indexOf("\t"), j = l.indexOf("\t", i + 1);
  return [l.slice(0, i), l.slice(i + 1, j), l.slice(j + 1)];
});
for (const [conn, expect, sql] of checks) {
  const k = connect(conn === "ext");
  const want = expect.slice("error:".length);
  try { k.exec(sql); console.log("CHECK FAIL (no error):", sql); failed++; }
  catch (e) {
    if (String(e.message).includes(want)) console.log("check ok:", sql, "->", e.message);
    else { console.log("CHECK FAIL (wrong error):", sql, "->", e.message); failed++; }
  }
  k.close();
}

c = connect(true);
const rows = c.prepare(read("report.sql")).all();

// P4: sign a state with Node's own crypto, no C signer. A separate file with
// a pinned key, so the shared scenario stays unsigned.
const sdb = join(work, "w4-sign.db");
for (const s of ["", "-wal", "-shm", "-journal"]) rmSync(sdb + s, { force: true });
const sc = new DatabaseSync(sdb, { allowExtension: true });
load(sc, ext);
sc.exec(`SELECT immu_init('signed'); CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT) STRICT;
         SELECT immu_enable('t'); INSERT INTO t VALUES (1, 'a');`);
const { privateKey, publicKey } = generateKeyPairSync("ec", { namedCurve: "prime256v1" });
const pub = publicKey.export({ type: "spki", format: "der" }).subarray(-65); // 04 || x || y
sc.prepare("SELECT immu_pin_signer(?)").get(pub);
let signChecks = 0, signFailed = 0;
const expectFail = (what, fn, want) => {
  signChecks++;
  try { fn(); console.log("SIGN FAIL (no error):", what); signFailed++; }
  catch (e) {
    if (String(e.message).includes(want)) console.log("sign ok:", what, "->", e.message);
    else { console.log("SIGN FAIL (wrong error):", what, "->", e.message); signFailed++; }
  }
};
expectFail("immu_state() with a pinned key and no signer", () => sc.prepare("SELECT immu_state()").get(), "immu_attach_signature");
const st = sc.prepare("SELECT immu_state('unsigned') AS s").get().s;
const payload = sc.prepare("SELECT immu_state_digest(?, 'payload') AS p").get(st).p;
const der = sign("sha256", payload, privateKey); // ECDSA P-256 over sha256(payload), DER
const p1363 = sign("sha256", payload, { key: privateKey, dsaEncoding: "ieee-p1363" }); // raw r || s, as WebCrypto
const signed = sc.prepare("SELECT immu_attach_signature(?, ?, ?) AS s").get(st, der, pub).s;
signChecks++;
const signed2 = sc.prepare("SELECT immu_attach_signature(?, ?, ?) AS s").get(st, p1363, pub).s;
signChecks++;
const bad = Buffer.from(der); bad[bad.length - 1] ^= 1;
expectFail("a wrong signature", () => sc.prepare("SELECT immu_attach_signature(?, ?, ?)").get(st, bad, pub), "does not verify");
const other = generateKeyPairSync("ec", { namedCurve: "prime256v1" });
expectFail("a key other than the pinned one", () => sc.prepare("SELECT immu_attach_signature(?, ?, ?)").get(
  st, sign("sha256", payload, other.privateKey), other.publicKey.export({ type: "spki", format: "der" }).subarray(-65)),
  "not the pinned signer key");
sc.close();
console.log(`signing: ${signChecks - signFailed}/${signChecks}, raw r||s message ${signed2.length} bytes`);

let text = `wrapper=node ${process.version} node:sqlite\nchecks=${checks.length - failed + signChecks - signFailed}/${checks.length + signChecks}\n`;
for (const r of rows) text += `${r.k}=${r.v}\n`;
text += `signed_state=${Buffer.from(signed).toString("hex").toUpperCase()}\nsigner_pub=${Buffer.from(pub).toString("hex").toUpperCase()}\n`;
writeFileSync(out, text);
process.exit(failed || signFailed ? 1 : 0);
