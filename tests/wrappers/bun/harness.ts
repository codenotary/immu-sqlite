// SPDX-License-Identifier: AGPL-3.0-only
// W5: Bun bun:sqlite + loadable extension, through bindings/node (load()).
// macOS: Bun's default SQLite is Apple's, which cannot load extensions, so
// Database.setCustomSQLite(LIBSQLITE) must come first (README).
// usage: bun harness.ts EXT WRAPPERS_DIR WORK_DIR OUT_FILE LIBSQLITE
import { Database } from "bun:sqlite";
import { readFileSync, rmSync, writeFileSync } from "node:fs";
import { join } from "node:path";
import { load } from "../../../bindings/node/index.mjs";

const [ext, wdir, work, out, lib] = process.argv.slice(2);
Database.setCustomSQLite(lib);
const read = (n: string) => readFileSync(join(wdir, n), "utf8");
const db = join(work, "w5.db");
for (const s of ["", "-wal", "-shm", "-journal"]) rmSync(db + s, { force: true });

function connect(withExt: boolean) {
  const c = new Database(db);
  if (withExt) {
    load(c, ext);
    const setup = read("connect.sql");
    if (setup.replace(/--.*$/gm, "").trim()) c.exec(setup); // bun rejects a comment-only script
  }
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
  catch (e: any) {
    if (String(e.message).includes(want)) console.log("check ok:", sql, "->", e.message);
    else { console.log("CHECK FAIL (wrong error):", sql, "->", e.message); failed++; }
  }
  k.close();
}

c = connect(true);
const rows = c.query(read("report.sql")).all() as { k: string; v: string }[];
let text = `wrapper=bun ${Bun.version} bun:sqlite (setCustomSQLite)\nchecks=${checks.length - failed}/${checks.length}\n`;
for (const r of rows) text += `${r.k}=${r.v}\n`;
writeFileSync(out, text);
process.exit(failed ? 1 : 0);
