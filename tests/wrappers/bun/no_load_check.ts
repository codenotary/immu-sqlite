// SPDX-License-Identifier: AGPL-3.0-only
// Negative case N2 (phase5.md §2): Bun's default SQLite on macOS (Apple's)
// cannot load extensions. Passes when loadExtension fails with that message.
// Run from a directory without a libsqlite3.dylib (Bun picks one up from the
// working directory, phase5.md E5).
import { Database } from "bun:sqlite";
const ext = process.argv[2];
const db = new Database(":memory:");
const v = (db.query("select sqlite_version() v").get() as { v: string }).v;
try {
  db.loadExtension(ext);
  console.log(`UNEXPECTED: default bun:sqlite (SQLite ${v}) loaded the extension; update the docs`);
  process.exit(1);
} catch (e: any) {
  if (String(e.message).includes("does not support dynamic extension loading")) {
    console.log(`expected failure (SQLite ${v}):`, e.message);
    process.exit(0);
  }
  console.log("UNEXPECTED error:", e.message);
  process.exit(1);
}
