// SPDX-License-Identifier: AGPL-3.0-only
// Load the immu-sqlite extension into a connection. Nothing else.
// Works with any object that has loadExtension(path): node:sqlite
// DatabaseSync (open it with { allowExtension: true }), bun:sqlite Database
// (with Database.setCustomSQLite on macOS), better-sqlite3 (untested).
//
//   import { load } from "immu-sqlite";
//   load(db);
//   // loading sets PRAGMA synchronous = FULL and recursive_triggers = ON itself
//
// The binary is: the path argument, $IMMU_SQLITE_EXT, the prebuilt binary
// for this platform in prebuilds/<platform>-<arch>/ (the npm package), or
// immu.{dylib,so,dll} next to this file (a local build copied here).
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";
import { existsSync } from "node:fs";

const HERE = dirname(fileURLToPath(import.meta.url));
const EXT = process.platform === "darwin" ? "dylib" : process.platform === "win32" ? "dll" : "so";

/** Platforms with a prebuilt binary in the npm package, as <platform>-<arch>. */
export const PREBUILT = ["darwin-arm64", "linux-x64", "linux-arm64"];

/** Path of the binary for this platform (the prebuilt one if present). */
export function path() {
  const pre = join(HERE, "prebuilds", `${process.platform}-${process.arch}`, "immu." + EXT);
  return existsSync(pre) ? pre : join(HERE, "immu." + EXT);
}

export function load(db, extPath) {
  const p = extPath || process.env.IMMU_SQLITE_EXT || path();
  if (!extPath && !process.env.IMMU_SQLITE_EXT && !existsSync(p))
    throw new Error(`immu-sqlite: no prebuilt binary for ${process.platform}-${process.arch} ` +
      `(prebuilt: ${PREBUILT.join(", ")}). Build it from source (make loadable) and pass its path or set IMMU_SQLITE_EXT.`);
  db.loadExtension(p);
  if (typeof db.enableLoadExtension === "function") db.enableLoadExtension(false); // node:sqlite
}
