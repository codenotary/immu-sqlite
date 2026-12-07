// SPDX-License-Identifier: AGPL-3.0-only
// Build check: the module may import only what wasm/immu-sqlite.mjs supplies.
// An import of a file or socket call would mean that code reaching the
// operating system (for example micro-ecc's /dev/urandom) was linked in.
// usage: node check-imports.mjs MODULE.wasm
import { readFileSync } from "node:fs";

const allowed = new Set([
  ...["open", "close", "read", "write", "truncate", "sync", "size", "delete", "access", "now", "random"].map((n) => "immu.vfs_" + n),
  ...["clock_time_get", "environ_sizes_get", "environ_get", "fd_close"].map((n) => "wasi_snapshot_preview1." + n),
  "env.emscripten_notify_memory_growth",
]);
const module = new WebAssembly.Module(readFileSync(process.argv[2]));
const extra = WebAssembly.Module.imports(module).map((i) => i.module + "." + i.name).filter((n) => !allowed.has(n));
if (extra.length) {
  console.error("check-imports: unexpected imports: " + extra.join(" "));
  process.exit(1);
}
console.log(`check-imports: ${WebAssembly.Module.imports(module).length} imports, all supplied by the loader`);
