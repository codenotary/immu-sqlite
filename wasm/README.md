<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# WebAssembly build

SQLite 3.54.1 with immu-sqlite compiled in, as one WebAssembly module with
no operating system underneath. The host supplies the file system. Status:
proposal (plan-change 57), tested in Node only; results in
`docs/wasm-results.md`.

```
make wasm         # build/wasm/immu-sqlite.wasm (1.3 MB), immu-sqlite.mjs, memvfs.mjs
make wasm-test    # scenario, native cross-checks, crash tests, in Node
make wasm-suites  # the C test suites, compiled to WebAssembly
```

They need Emscripten (`emcc`) and Node 22.13 or later and are not part of
`make test`.

## Files

| File | What |
| --- | --- |
| `immu_wasm.c` | SQLite's operating-system layer: every VFS method is an import |
| `immu-sqlite.mjs` | Loader and a small synchronous API (`open`, `all`, `get`, `value`, `exec`) |
| `memvfs.mjs` | A file system in memory: the reference host, used by the tests |
| `check-imports.mjs` | Build check: the module imports nothing the loader does not supply |
| `wasm.mk` | The make rules |

## Use

```js
import { instantiate } from "./immu-sqlite.mjs";
import { MemVfs } from "./memvfs.mjs";

const sqlite = await instantiate(wasmBytesOrModule, new MemVfs());
const db = sqlite.open("app.db");
db.exec("SELECT immu_init('app'); CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT) STRICT; SELECT immu_enable('t')");
db.exec("INSERT INTO t VALUES (?, ?)", [1, "a"]);
const proof = db.value("SELECT immu_verifiable_sql_get('t', 1, 0)");
```

The extension is registered on every connection; there is nothing to load.

## What the host must know

- **Durability is the host's statement.** `xSync` is passed to the host's
  `sync()`. immu-sqlite publishes states for committed transactions and
  relies on `synchronous = FULL` meaning "on disk". On `memvfs.mjs` it does
  not. A host that publishes states must make `sync()` true, or hold every
  reply until its storage has confirmed the writes.
- **One connection per file at a time.** The VFS has no locks and no shared
  memory. Every connection runs in exclusive locking mode, which is also
  what makes WAL possible. Both journal modes pass the tests.
- **No group commit.** It needs storage that reports power-safe overwrite;
  the host claims nothing unless it calls `setDeviceCharacteristics`.
- **No key generation or signing in the module** (`IMMU_OMIT_KEYGEN`). Sign
  with the host's ECDSA P-256: `immu_state_digest(state, 'payload')`, sign
  with SHA-256, `immu_attach_signature`. WebCrypto's raw `r || s` signature
  is accepted as it is.
- **Integers.** A JS number that is an integer is bound as INTEGER, so keys
  and transaction ids need no `BigInt` (unlike `node:sqlite`). INTEGER
  results outside the safe range come back as `bigint`.
- **Temporary files are kept in memory** (`SQLITE_TEMP_STORE=3`).
- **Stack.** 1 MiB. Emscripten's default of 64 KiB overflowed in
  `immu_enable` with the index, and showed as "function signature mismatch".
