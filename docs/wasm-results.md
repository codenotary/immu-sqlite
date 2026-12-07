<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# WebAssembly build: results

2026-11-22 · proposal 57 in `docs/plan-changes.md` · how to use it:
`wasm/README.md`

Step 0 of the plan for an e-signature application on Cloudflare: SQLite with immu-sqlite as one WebAssembly
module whose file system is supplied by the host.

Machine: macOS (Darwin 27.2), arm64, Emscripten 7.0.1 (Homebrew), Node
26.13.1, SQLite 3.54.1.

**Tree state.** Another session was changing `src/immu.c`,
`src/immu_index.c` and `tests/test_index.c` (plan-changes 53 and 55,
uncommitted) while this ran. The runs below used commit `e714537` plus
those changes plus this work:

```
31c02150670a1cc594cdff2162c7f24374b16ada1ec6737d34d498c921747727  src/immu.c
7ee4455b7ad0c384febafcf7614f10544bf551dedb3c1ca03928785068a18355  src/immu_index.c
06b25942676536f83901db07c0a8d664b1973e6a9534b3dfaf7d195d22885e0d  src/immu_inspect.c
30b7744091aab91852f19f93dd24581ea6fc50429308aea9340e6839f5102955  src/immu_verify.c
fe6810c4506cab6c08bbc1a83341d957ce7ccec7610849eaa13ff9790946be5e  src/immu_verify.h
7753e8d7f98e78d33f7e0775095767f244755de6ec216010000c1d9139178d7e  build/wasm/immu-sqlite.wasm
```

## What exists

| Item | Where |
| --- | --- |
| SQLite's operating-system layer as imports | `wasm/immu_wasm.c` |
| Loader and API, no dependencies | `wasm/immu-sqlite.mjs` |
| Memory file system (reference host) | `wasm/memvfs.mjs` |
| Import check, run at every build | `wasm/check-imports.mjs` |
| Make rules: `wasm`, `wasm-test`, `wasm-suites` | `wasm/wasm.mk`, included by `Makefile` |
| Tests in Node | `tests/wasm/run.mjs` |
| `IMMU_OMIT_KEYGEN` | `src/immu_verify.c`, `src/immu_verify.h` |

The module is 1,287,773 bytes. It imports the 11 VFS functions, a clock,
an empty environment and two libc stubs; `check-imports.mjs` fails the
build on anything else, so no file or socket call is linked in.

## Checks of the plan's Step 0

**1. immudb's vectors pass in WebAssembly.** `make wasm-suites` compiles
the C suites of `make test`, unchanged, to WebAssembly and runs them in
Node on the real file system:

```
test_hash (sha256 portable): 667 checks, 0 failures
part 3: vector script with the index on (expected bytes recorded from immudb): entries identical
test_index: 12419 checks, 0 failures
test_ledger: 3051 checks, 0 failures
script 1 (transactions.json, 14 txs): identical to immudb
script 2 (sql2.json, 21 txs): identical to immudb
test_sql: 232 checks, 0 failures
test_enable: 120 checks, 0 failures
test_inspect: 267 checks, 0 failures
test_transport: 33 checks, 0 failures
test_adopt: 360 checks, 0 failures
test_proofs: 37 transactions, 1406 vtx, 56 sql entries written to build/wasm/suite/run/proofs/proofs.json; 0 local failures
wasm-suites: the C suites pass as WebAssembly
```

**2. A file written by WebAssembly passes the native checks, and the
reverse. 3. Proofs made on one side verify on the other.** `make
wasm-test`, on the shipped module with the memory file system:

```
scenario: 8 checks per mode, 1 skipped (needs a connection without the extension)
delete: 36 crash points, 2 with the transaction, 34 without
wal: 19 crash points, 5 with the transaction, 14 without
wasm memory after the scenario: 17956864 bytes
ok wasm-test: 220/220 checks
ok   C static, register | sqlite 3.54.1 | tx=4 entries_sha256=7c2e52e742d58ad8 audit_rows=0 checks=9/9 proofs_verified=3/3 sql_verify=4/4
ok   wasm node v26.13.1 immu-sqlite.wasm (WAL, exclusive locking) | sqlite 3.54.1 | tx=4 entries_sha256=7c2e52e742d58ad8 audit_rows=0 checks=38/38 proofs_verified=3/3 sql_verify=4/4 signed_by_wrapper=ok
wrapcheck: 2 outputs verified; tx count and entries identical (entries_sha256 7c2e52e742d58ad8dfaff4815933d997c8a2719eb0352ef4dbe8083d5d65f8be)
```

What the 220 checks cover:

- The wrapper scenario (`tests/wrappers`), in WAL mode and with a rollback
  journal: the same ledger entries in both, and the same as the native C
  wrapper. `wrapcheck` (native, the C verifier) accepts the state and the
  three proofs made in WebAssembly.
- A state signed with WebCrypto (ECDSA P-256, raw `r || s`) is accepted;
  a wrong signature is refused.
- The file image written by WebAssembly, opened by `node:sqlite` with the
  native extension: `immu_check` and `immu_audit` return no rows; the
  native side verifies a WebAssembly proof and rejects it for a different
  row. The native side then appends a transaction; WebAssembly opens that
  file, finds it clean, computes the same Alh and verifies a native proof.
- One changed byte in each copy of a value in the image is found by
  `immu_audit`.
- A crash at every write, truncate, sync and delete of one commit (a
  ledgered and a plain row, the index on): after reopening, `immu_audit`
  and `immu_check` are clean, plain and ledgered rows agree, and a commit
  that had returned is there.
- A host exception inside the file system reaches the caller as the cause
  of an I/O error.

The native suites still pass with `IMMU_OMIT_KEYGEN` in the source:
`make test-core` ended with "test-core: passed (immudb comparisons skipped;
make test runs them)".

## Found on the way

- **Stack overflow without a message.** With Emscripten's default stack of
  64 KiB, `immu_enable` on a file with the index failed with "function
  signature mismatch", and later statements with "out of memory". The
  build sets 1 MiB. The stack actually needed was not measured.
- **WAL needs exclusive locking set before the first read.** Registering
  the extension reads the file, so the pragma cannot come from the
  application; `immu_wasm_open` sets it on every connection.
- **Speed.** `test_index` took 5.1 s as WebAssembly against 2.1 s native
  (one run each, portable SHA-256 in WebAssembly, ARM SHA-256 natively).

## Not covered

- No browser ran the module. A Durable Object did, locally only
  (`wrangler dev`, workerd 2026-11-19): the application's repository (not public), commit `660cd47`,
  1821 checks, results in its README. The same 1821 checks then passed on
  Cloudflare (deployed Worker, 2026-11-22), the crash test at every
  storage operation included; a real machine failure cannot be caused
  from outside and was not tested.
- Durability: the memory file system has none. The crash test shows that
  recovery works through the host interface, not that anything is on disk.
- `make test` in full (with immudb's Go verifier and `immu-ship`) was not
  run for this change; `make test-core` was.
- The plan's separate verifier module (`immu_verify.c` alone as
  WebAssembly) was not built. The same module verifies proofs through the
  pure SQL functions; whether 1.3 MB is acceptable on a verify page is
  open.
- No CI job, no npm package, no size or start-up-time budget.
- `tests/wrappers` check "plain" (a connection without the extension)
  cannot exist in this build and is skipped.
