<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Phase 5 decisions: reach (distribution, loading, wrappers, wide tables, WASM)

Design review, 15 Nov 2026. Scope: plan, "Build phases", Phase 5 ("Wide
tables, WASM build, bindings for common languages; exit test: runs unchanged
under the main SQLite wrappers"), judged against the owner's goal of "a very
simple integration into existing SQLite deployments".

Every decision weighs three things: **(S)** app-developer simplicity, meaning how
many lines and steps adoption takes; **(C)** correctness and safety, meaning loud
failure and the `synchronous`, `recursive_triggers` and `trusted_schema`
requirements; **(P)** portability and maintenance cost.

Nothing in `docs/plan.md`, `src/` or the Makefile was changed. Experiments ran
in `build/decisions/` against the tree as of 17:00–17:12 (`src/immu.c` grew
from 1,869 to 2,079 lines during the review because Phase 1 work was running at
the same time). The commands and their output are in each section's Evidence
and in the appendix. Points that change the plan are listed as proposals
P1–P9 at the end. Under CLAUDE.md they belong in `docs/plan-changes.md`, and
the owner decides on them.

## Summary

| # | Decision |
| --- | --- |
| 1 | Two forms built from one tree: `src/` stays the development form; a script generates a single-file amalgamation `immu.c` (verifier and micro-ecc inlined, BSD-2 notice in its header) plus a standalone `immu_verify.c`. CI builds and tests both |
| 2 | Two loading paths only: static (`immu_register(db)` per connection) and loadable (`immu.{so,dylib,dll}`, entry `sqlite3_immu_init`). `sqlite3_auto_extension` is documented as non-Apple only. Thin per-language packages ship the binary and a `load(conn)` call and nothing else. The exit test is seven offline environments plus four required negative cases (table in §2) |
| 3 | `immu_register` also raises `main.synchronous` to `FULL` when it is lower. It already turns on `recursive_triggers`. Admin and publication functions become `SQLITE_DIRECTONLY`. `immu_record` stays not-innocuous until it validates itself (P1). The structural checks run at publication time, so a migration tool that bypasses `immu_alter` fails loudly |
| 4 | No chunked `immu_record`. Recommended: `immu_record(table_id, op, pk...)` reads the row itself (P1), which removes the width limit. Fallback if P1 is rejected: `immu_enable` rejects calls over 127 arguments, because a wider trigger makes the whole file unreadable on 127-limit builds |
| 5 | WASM is deferred out of the v1 deliverables. It cannot be built or tested on this machine without downloads. v1 stays WASM-clean (portable SHA-256, no threads, randomness only from `sqlite3_randomness`), and a CI compile check guards that |
| 6 | Adoption is three SQL statements, with no new `immu_open` helper: `immu_init` and `immu_enable` become idempotent, `mode` defaults to `versioned`, every rejection message names the fix, and a new `immu_check` table-valued function reports problems. Signing from wrappers goes through a pure `immu_attach_signature` (P4) |
| 7 | `make amalgamation`, `make loadable`, `make dist`, `make test-dist` and `make wrappers`. Semver `IMMU_VERSION`, separate from the ledger format version. Only the entry point is exported. Each release carries LICENSE, NOTICE (micro-ecc) and an SPDX SBOM. Linux and Windows artefacts come from CI, not from cross-builds |

Two correctness findings came out of the experiments. They are reported here
rather than fixed (no `src/` edits):

- **F1, wrong ledger under ATTACH (silent).** Main and an attached file are
  both ledgered. A row written to `aux.orders` is recorded in **main's** ledger,
  because the internal SQL uses unqualified `_immu_*` names. Evidence E10. P1
  or schema-qualified internal SQL (P2) turns this into a loud error.
- **F2, `SQLITE_OMIT_VIRTUALTABLE` build fails under `-Werror`.** `cache_clear`
  is unused there. The plan says this build is supported, but it has never been
  compiled. Evidence E12.

## 1. Distribution form

**Options**

- (a) Ship `src/` as it is: `immu.c`, `immu.h`, `immu_verify.c`,
  `immu_verify.h` and `vendor/micro-ecc/` (seven files).
- (b) Make `src/immu.c` itself one hand-maintained file that contains everything.
- (c) Keep `src/` for development and **generate** an amalgamation: one
  `immu.c` with the verifier and micro-ecc inlined, plus a standalone
  `immu_verify.c`/`.h` for verifier-only users.
- (d) Header-only library.

**Arguments**

- (S) "Copy one `.c` and one `.h` into your build" is the shortest possible
  integration story for C, Swift/iOS, Android NDK, Rust `cc`, Go cgo and
  `sqlite3_wasm_extra_init.c`. Option (a) makes every integrator reproduce the
  include path for `vendor/micro-ecc` and the `uECC_*` defines that
  `immu_verify.c` sets before it includes `uECC.c`. The plan's decision table
  already promises "one `immu.c` + `immu.h`".
- (C) Option (b) puts more than 6,000 lines of unrelated code in one file and
  makes vendored code hard to tell apart from ours. The micro-ecc files must
  stay byte-identical to the hashed upstream tarball (`src/vendor/micro-ecc/README.md`),
  and an amalgamation keeps that property because the script copies them
  verbatim. A generated file can drift from `src/`, so CI must rebuild and test it.
- (P) SQLite itself takes route (c), with development sources and a generated
  amalgamation, so integrators already know the pattern. Option (d) breaks the
  loadable-extension build (`SQLITE_EXTENSION_INIT1` must be defined in exactly
  one translation unit) and the separate `immu_verify` use.

**Decision: (c).** `src/` remains the four files CLAUDE.md names. A release
contains `immu.c` + `immu.h` (complete extension) and `immu_verify.c` +
`immu_verify.h` (verifier and primitives, no SQLite), all four generated.
The CLAUDE.md wording "Final deliverables are `src/immu.c`..." needs the owner
to confirm that the generated files count as the deliverable (P8).

**Spec**

- `tools/amalgamate.py`, Python 3 standard library only, run with `python3 -I`.
  It inlines every quoted `#include` that resolves to a file next to the
  including file, once per file, and leaves `immu.h`, `sqlite3.h` and
  `sqlite3ext.h` as includes. Includes in disabled branches whose target does
  not exist (`asm_arm.inc`, `asm_avr.inc`, `app_error.h`, `nrf_crypto_rng.h`)
  stay as they are. Each part is marked with `begin/end <file>` lines.
- The output header contains `SPDX-License-Identifier: AGPL-3.0-only AND BSD-2-Clause`,
  the full micro-ecc `LICENSE.txt` text, `IMMU_VERSION`, the git commit, and
  the SHA-256 of every input file. It has no timestamp, so two runs give
  identical bytes.
- `immu.c` contains `immu_verify.h`, `immu_verify.c` with micro-ecc, then
  `immu.c`. `immu_verify.c` contains `immu_verify.h` and `immu_verify.c` with
  micro-ecc. The generated files are build output under `build/dist/` and are
  not committed.
- CI and `make test-dist` build each generated file in three ways: static with
  `-DSQLITE_CORE`, loadable without it, and with `-DIMMU_PORTABLE_SHA256`.
  `test_ledger`, `test_proofs` and the immudb Go checker run against the static
  amalgamation build exactly as they run against `src/`. A check also fails if
  any exported symbol lacks the `immu_`/`sqlite3_immu_` prefix.
- Fix before release: `uECC_sign_with_k` is exported without the prefix
  (`nm` in E1). Add it to the renaming list in `immu_verify.c`.

**Evidence:** E1 (the prototype amalgamation is 6,343 lines and 236 KB, builds
loadable, static and portable with `-Wall -Wextra -Werror -pedantic`, and
passes the Python scenario).

## 2. Loading paths and minimal adoption per environment

**Options**

- Static: (i) `immu_register(db)` on every connection, or (ii)
  `sqlite3_auto_extension(sqlite3_immu_init)` once per process.
- Loadable: `immu.{so,dylib,dll}` with entry `sqlite3_immu_init`.
- Per-language "bindings": (A) none, document the raw wrapper calls only;
  (B) thin packages (PyPI, npm, crates.io, Go module, Maven, NuGet) that ship
  the binary or the amalgamation and expose `load(conn)`; (C) rich bindings
  with a language API for states and proofs.

**Arguments**

- (S) Everything already works through SQL (plan, "SQL API"), so the
  language-specific part is only "get the extension into the connection".
  Option (B) turns that into one call and spares the user from finding a
  binary for their platform. Option (C) duplicates the SQL API in N languages.
- (C) `sqlite3_auto_extension` is **ignored without an error on Apple's system
  SQLite**: the SDK marks it deprecated with "Process-global auto extensions
  are not supported on Apple platforms", and in our test the functions were
  never registered (E4). Recommending it as the main path would leave
  connections unprotected without any message. They would still fail closed on
  ledgered writes ("no such function: immu_record"), but that is a confusing
  first experience. `immu_register(db)` per connection works everywhere.
- (C) The loadable entry point is derived from the file name. `immu_amalg.dylib`
  made SQLite look for `sqlite3_immuamalg_init` and fail. The file must be
  called `immu.*` or `libimmu.*` (E1).
- (P) Several popular runtimes cannot load extensions at all. macOS
  `/usr/bin/python3` 3.9.6 has no `enable_load_extension`. Bun's default
  `bun:sqlite` on macOS uses the system library ("does not support dynamic
  extension loading"). `/usr/bin/sqlite3` has no `.load`. ncruces/go-sqlite3 is
  WASM and cannot load native code. Android's framework SQLite cannot either.
  These need a different SQLite (bundled or custom), and the documentation
  must say which one.
- (P) Apple system SQLite has a more serious limit: `sqlite3_set_clientdata`
  is `API_AVAILABLE(macos(26.0), ios(26.0), ...)` in the SDK headers (E7). An
  iOS app with a deployment target below 26 cannot use the system SQLite with
  the extension as it is written. The plan pins SQLite 3.44 or later only for
  `sqlite3_set_clientdata`. Without it, the remaining floor is 3.37 for
  `STRICT`, which also brings in Ubuntu 22.04-era system SQLite (P3; distro
  versions are from memory and not verified offline).

**Decision.** Two paths:

- **Static:** `immu_register(db)` after every open. `sqlite3_auto_extension`
  is documented as a convenience for non-Apple platforms only.
- **Loadable:** `immu.so`, `immu.dylib` or `immu.dll`.

Bindings are option (B): thin packages with no logic beyond loading, built in
Phase 5 but **not published** until the relicensing question is settled.
Rich bindings (C) are rejected.

**Spec: adoption per environment**

| Environment | Path | Steps per connection | Status here |
| --- | --- | --- | --- |
| C / C++ | static amalgamation | `immu_register(db)` | tested (E2, E4) |
| C, non-Apple | static | `sqlite3_auto_extension((void(*)(void))sqlite3_immu_init)` once | tested on pinned SQLite (E4) |
| Swift / macOS / iOS | static, system SQLite (OS 26+) or bundled amalgamation | `immu_register(db)` | macOS run tested (E6); iOS simulator compile only (E7) |
| Python `sqlite3` | loadable | `enable_load_extension(True); load_extension(path); enable_load_extension(False)` | tested, Python 3.13 (E3); macOS system Python cannot (E3) |
| Python pools (SQLAlchemy) | loadable | the same in an `event.listen(engine, "connect", ...)` handler | not tested |
| Node `node:sqlite` | loadable | `new DatabaseSync(p, {allowExtension: true}); db.loadExtension(path)` | tested, Node 24.15 (E3) |
| Node `better-sqlite3` | loadable | `db.loadExtension(path)` | needs download |
| Bun | loadable | `Database.setCustomSQLite(lib)` once, then `db.loadExtension(path)` | tested with a pinned-amalgamation `libsqlite3.dylib`; default fails (E5) |
| Go `mattn/go-sqlite3` | loadable | `SQLiteDriver{Extensions: []string{path}}`, which applies to every pooled connection | needs download |
| Go `ncruces/go-sqlite3` | custom WASM with `immu.c` compiled in | n/a | deferred with WASM (§5) |
| Rust `rusqlite` | loadable (`load_extension` feature) or static via `cc` and `libsqlite3-sys` `bundled` | `LoadExtensionGuard` + `load_extension`, or `immu_register(conn.handle())` | loadable tested offline, rusqlite 0.32.1 / SQLite 3.46.0 (E3) |
| Java `xerial/sqlite-jdbc` | loadable | `SQLiteConfig.enableLoadExtension(true)` + `SELECT load_extension(path)`; pools use HikariCP `connectionInitSql` | needs JDK + jar |
| .NET `Microsoft.Data.Sqlite` | loadable | `conn.LoadExtension("immu")` after every `Open()` (pooling keeps it loaded, and the repeat is a no-op) | needs .NET SDK + NuGet |
| Android | static via NDK into a bundled SQLite (e.g. AndroidX bundled driver, requery) | `immu_register(db)` | needs SDK/NDK |
| sqlite3 CLI | loadable | `.load ./immu` | system CLI cannot (E3); the Makefile's CLI is built with `SQLITE_OMIT_LOAD_EXTENSION` |

**Exit-test matrix (recommended).** Each harness runs the same
`tests/wrappers/scenario.sql`: init, enable, autocommit and multi-statement
transactions, update, delete, a rollback, a failed statement, then
`immu_audit`. It prints one canonical line: tx count, SHA-256 over
`SELECT tx_id, key, md, value FROM _immu_entries ORDER BY tx_id, idx`, and
the audit row count. The entries contain no timestamps, so every wrapper must
produce the same hash. Each harness also checks two failures: a connection
without the extension gets "no such function: immu_record", and `synchronous`
`NORMAL` is rejected.

| # | Environment (this machine, offline) | SQLite | Form |
| --- | --- | --- | --- |
| W1 | C, pinned amalgamation, `immu_register` and `sqlite3_auto_extension` | 3.54.1 | static |
| W2 | C and Swift, Apple system `libsqlite3` (macOS 26+ only) | 3.54.0, function-arg limit 127 | static |
| W3 | Python 3.13.13 (uv-managed, `~/.local/share/uv/python/...`) | 3.53.1 | loadable |
| W4 | Node 24.15.0 `node:sqlite` | 3.51.3 | loadable |
| W5 | Bun 1.3.11 + `setCustomSQLite(build/.../libsqlite3.dylib)` | 3.54.1 | loadable |
| W6 | Rust rusqlite 0.32.1 `bundled,load_extension`, `cargo --offline` | 3.46.0, limit 127 | loadable |
| W7 | sqlite3 CLI built from the pinned amalgamation **without** `SQLITE_OMIT_LOAD_EXTENSION` | 3.54.1 | loadable |

Required negative cases, each of which must fail with a clear message rather
than a crash or silence:

- `/usr/bin/python3`: no `enable_load_extension`.
- Bun default: "does not support dynamic extension loading".
- `/usr/bin/sqlite3`: no `.load`.
- Apple `sqlite3_auto_extension`: the functions are missing. The harness must
  assert that ledgered writes then fail.

These need network or owner action, and stay SKIP until approved; a SKIP is
reported as a skip, never as a pass:

- **Downloads:** `better-sqlite3` (npm, plus a prebuilt binary or a node-gyp
  build), `mattn/go-sqlite3` (Go module), `ncruces/go-sqlite3` and wasi-sdk,
  a JDK and `org.xerial:sqlite-jdbc`, the .NET SDK and `Microsoft.Data.Sqlite`,
  the Android SDK/NDK and an emulator image, and emsdk with the SQLite
  canonical source tree for sqlite-wasm.
- **Owner action:** iOS simulator runs need the Xcode licence accepted
  (`sudo xcodebuild -license`). `xcrun` refuses until then, and a simulator
  runtime download may follow.

The exit criterion "runs unchanged under the main SQLite wrappers" is met when
W1–W7 pass offline and, once the downloads are approved, `better-sqlite3`,
`mattn`, xerial and `Microsoft.Data.Sqlite` pass the same scenario with the
same hash.

**Evidence:** E1–E7.

## 3. What an existing app must change

**Options per requirement**

- `synchronous`: (a) the app sets `FULL` itself (current plan); (b)
  `immu_register` raises it to `FULL` when it is lower.
- `recursive_triggers`: turned on at load, as the plan already decides.
- `trusted_schema = OFF` hosts: (a) leave `immu_record` unflagged, so ledgered
  writes fail with "unsafe use of immu_record()"; (b) mark it
  `SQLITE_INNOCUOUS`; (c) tell hosts to turn `trusted_schema` on;
  (d) `SQLITE_DIRECTONLY`.
- Migration tools: (a) document only; (b) detect a schema drift on the next
  write or publication.

**Arguments**

- **synchronous.** (S) Option (b) removes the line most likely to be
  forgotten. (C) On Apple's SQLite, switching to WAL silently lowers an
  unset `synchronous` from 2 to 1, because `DEFAULT_WAL_SYNCHRONOUS=1`. An
  explicitly set `FULL` survives the switch (E8). With (a), every macOS or iOS
  app that uses WAL fails its first ledgered write. Raising durability is the
  safe direction: it changes no data, and `immu_record`'s check stays as the
  backstop if the app later lowers it explicitly. (P) It is per connection
  and per schema (`main`), which is the only ledgered schema. The cost is
  that the host's other tables commit durably too. The benchmark measured
  8–11% on single-row commits in WAL, and the README must say so.
- **recursive_triggers.** (C) It is connection-wide, so it **changes the
  host's own triggers on unrelated tables**. A common `updated_at` trigger
  (`AFTER UPDATE ON t BEGIN UPDATE t SET updated_at = ... WHERE id = NEW.id; END`)
  works with the setting off and fails with "too many levels of trigger
  recursion" with it on (E9). `REPLACE` now also fires the host's own delete
  triggers. The plan does not mention either effect. It is still the right
  rule: the alternative loses deletions without a trace, the plan's
  finding 3. The recursion error is loud, but the extra delete-trigger firing
  can change host results without any error. Mitigation: document it in the
  quick start ("before you adopt"), and have `immu_check` (§6) list host
  triggers that write their own table without an `UPDATE OF` column list or a
  `WHEN` guard. The fix for such a trigger is `AFTER UPDATE OF <cols>` (E9,
  second line).
- **trusted_schema.** SQLite rejects any function used in a trigger that is
  not marked `SQLITE_INNOCUOUS` when `trusted_schema` is off (`sqlite3.c`
  `sqlite3ExprFunctionUsable`). `SQLITE_DIRECTONLY` forbids use in triggers
  outright, so (d) would break every ledgered write. Option (c) asks a
  security-conscious host to turn a protection off for every function on the
  connection, which is worse than an audited exception for one function.
  Option (b) is the right end state only if `immu_record` cannot record
  something untrue when a hostile schema calls it. SQLite's own advice is to
  mark a function innocuous only when it has no side effects. Today
  `immu_record` records whatever arguments it is given, and E10 shows how a
  trigger in another schema reaches the wrong ledger. With P1, `immu_record`
  reads the row itself, and its only effect is to record the true current
  state of a row of `main.<table>`. A hostile trigger can at most cause an
  entry that matches the data, so marking it innocuous becomes defensible.
- **Migration tools.** Alembic's SQLite "batch" mode (create a temporary
  table, copy, `DROP`, rename) and a direct `ALTER TABLE ... ADD COLUMN` both
  leave the ledger out of step without an error: the dropped table takes its
  triggers with it, and an added column is never recorded. Plan rule: "left
  to `immu_audit`". (C) That is silent until someone runs the audit, against
  the "fail loudly" rule. A cheap structural check (P5) at publication time
  makes it loud: for every ledgered table, its three triggers exist and
  `pragma_table_xinfo` matches `_immu_columns`. It runs only when the schema
  cookie has changed since the last check.

**Decision**

- `immu_register` raises `main.synchronous` to `FULL` when it is below `FULL`
  (P6), keeps turning `recursive_triggers` on, and both are documented.
- `immu_init`, `immu_enable`, `immu_alter`, `immu_disable`, `immu_state`,
  `immu_verifiable_*`, `immu_latest_claim`, `immu_index_proof` and
  `immu_export_tx` get `SQLITE_DIRECTONLY`. The pure `immu_verify_*` functions
  and `immu_json` get `SQLITE_INNOCUOUS | SQLITE_DETERMINISTIC`.
- `immu_record` stays unflagged until P1 lands, then becomes
  `SQLITE_INNOCUOUS`, with a test under `trusted_schema = OFF`. Until then
  the README says: "`trusted_schema = OFF` is not supported yet; ledgered
  writes fail with 'unsafe use of immu_record()'." That failure is already
  loud (E3).
- Migrations: schema changes go through `immu_alter`, called from the
  migration script, for example
  `op.execute("SELECT immu_alter('orders', 'ALTER TABLE orders ADD COLUMN note TEXT')")`
  in Alembic or the same `SELECT` in a Flyway `.sql` migration. The migration
  connection must load the extension. Alembic batch mode must not be used on
  ledgered tables. The publication-time structural check (P5) catches what
  slips through.

**Spec: the app checklist (README, "Before you adopt")**

1. Every connection that may write a ledgered table loads the extension.
   Connections that only read do not need it. A connection that forgets fails
   closed with "no such function: immu_record" (E3). In pools, use the pool's
   on-connect hook.
2. `PRAGMA synchronous` must stay `FULL` or `EXTRA`. The extension sets it.
   Do not lower it later. Set `journal_mode` before or after, either works
   (E8). WAL or rollback journal are both supported. WAL with `FULL` is
   recommended.
3. `recursive_triggers` is on for the whole connection. Check your own
   triggers that update their own table; `SELECT * FROM immu_check` lists them.
4. Ledgered tables are `STRICT` with a primary key of at most 8 columns
   (immudb's `MaxNumberOfColumnsInIndex = 8`, `embedded/sql/engine.go:136`;
   this limit is missing from the plan's subset table, P7), using the plan's
   types and `BINARY` collation.
5. Change ledgered tables only through `immu_alter`. Never let a migration
   tool drop and recreate them.
6. A ledgered file must be opened as `main`, never `ATTACH`ed. Until P1 or P2
   lands, an attached ledgered file is a silent hazard (F1).

**Evidence:** E3, E8, E9, E10, SQLite source references in E11.

## 4. Wide tables

**Facts.** The pinned amalgamation has `SQLITE_MAX_FUNCTION_ARG 1000`
(`sqlite3.c:14936`). The bundled SQLite in rusqlite 0.32.1 (3.46.0) has 127.
Python 3.13 (3.53.1) and Node 24 (3.51.3) have 1000. Apple's system SQLite
3.54.0 has **127**. The default changed between 3.46.0 and 3.51.3; 3.48.0
according to release notes from memory, not verified offline.
`immu_record` takes `3 + pk_count + columns` arguments, so a single-key table
can have at most 124 columns at 127 and 996 at 1000 (E4).

A trigger that is too wide does not only fail on write. On a 127-limit
build, **the whole database file fails to open**: every statement, including
`PRAGMA synchronous` and `SELECT count(*)`, returns "malformed database
schema (_immu_ai_t) - too many arguments on function immu_record" (E4, last
block). A file made on a 1000-limit server therefore becomes unreadable in an
iOS app, an older Linux distribution or rusqlite's bundled build.

Width is also capped by immudb itself. An encoded row is at most 4,096 bytes
(`DefaultMaxValueLen`), and each non-NULL column costs 8 bytes of header plus
its value (16 bytes for an INTEGER). That allows about 255 all-integer
columns.

**Options**

- (a) A chunked variant, `immu_record_part(...)` called several times per row.
- (b) Document the limit and have `immu_enable` fail loudly.
- (c) P1: `immu_record(table_id, op, pk...)` reads the row from
  `main.<table>`. For insert and update it reads the live row. For delete it
  takes the value of the key's latest entry, which is by definition the
  row's last recorded state, the value immudb writes on delete.

**Arguments**

- (S) Option (c) makes width a non-issue and makes triggers short. Option (a)
  makes generated triggers longer and adds a mode no user asked for.
- (C) Option (a) splits one row's recording over several calls. That needs
  per-row state across calls and a rule for a statement that fails halfway,
  which is new boundary logic next to the boundary contract. Option (c) adds
  one primary-key lookup per row. The row is already in the page cache
  because it was just written, but the cost is not yet measured. In return:
  - Forged or stale calls can only record the truth. (Correction, 2026-12-07:
    this holds for inserts and updates only. A direct `immu_record(id, 3, pk)`
    records a deletion of a row that still exists, because the delete trigger
    runs before the row is gone. `immu_audit` reports it as
    `row_missing_entry`.) That fixes F1, makes
    `SQLITE_INNOCUOUS` defensible (§3), and catches a trigger whose column
    list is stale.
  - Delete entries are guaranteed to carry the last recorded value.
  - The file stays portable to 127-limit builds, since the trigger has at
    most 11 arguments.

  A feasibility probe showed that a function called from row triggers sees
  each row's state at trigger time for multi-row `UPDATE` and for `REPLACE`,
  and sees no row on delete (E13).
- (P) Option (c) is a change to the write path, which Phase 1 has tuned
  carefully. It needs a benchmark run and the full mutation suite. Option (b)
  is a two-line check.

**Decision.** No chunked variant, in v1 or Phase 5. The recommended choice is
**(c)**, as P1 for the owner. Until P1 is decided, or if it is rejected,
`immu_enable` applies **(b)** with a portable limit. It rejects a table when
`3 + pk_count + columns > 127`, whatever the local build allows, with the
message "immu: orders has 130 columns; the trigger call needs 134 arguments,
over the portable limit of 127 (SQLite builds such as Apple's would refuse
to open this file)". It also rejects a primary key with more than 8 columns.
Rows over 4,096 bytes keep failing at write time, as the plan says.

**Evidence:** E4, E13, immudb `embedded/store/options.go:39`,
`embedded/sql/engine.go:136`.

## 5. WASM

**Facts.** This machine has no emscripten, no wasi-sdk and no `wasm-ld`.
Apple clang has no WebAssembly target ("No available targets are compatible
with triple wasm32-unknown-unknown"). Rust has only the darwin targets
installed. Node can run WebAssembly but nothing here can build it (E14).
Building against the official sqlite-wasm needs emsdk and SQLite's canonical
source tree, not the amalgamation. From memory, not verified: the
`ext/wasm` build compiles an optional `sqlite3_wasm_extra_init.c`, which is
the intended place to call `sqlite3_auto_extension(sqlite3_immu_init)`.
ncruces/go-sqlite3 needs its WASM blob rebuilt with wasi-sdk to include
`immu.c`.

**Options:** (a) a v1 deliverable; (b) deferred, with v1 kept WASM-clean;
(c) dropped.

**Arguments**

- (S) Browser and edge users would gain a lot, but they are not "existing
  SQLite deployments" in the owner's sense. Server and mobile apps are.
- (C) Durability is unclear in the browser. `synchronous = FULL` is accepted
  by every VFS, but on `memdb`, `kvvfs` or an OPFS VFS with relaxed sync it
  does not mean "on disk". The plan's "durable only" publication rule would be
  met in name and not in fact. That needs an owner decision (a VFS allow-list,
  or an explicit "browser publication is not durable" mode) before WASM ships.
- (P) Nothing can be tested offline, and the toolchains are large downloads.
  The code is close to ready already: C99, the portable SHA-256 fallback (the
  ARMv8 path is compiled only with `__ARM_FEATURE_SHA2`), no threads, and
  randomness from `sqlite3_randomness`. micro-ecc's `/dev/urandom` RNG is
  reached only through the test helpers `immu_ecdsa_make_key` and
  `immu_ecdsa_sign`.

**Decision: (b).** WASM is not a v1 deliverable. Phase 5 keeps the code
WASM-clean and adds the build only after the owner approves the downloads and
the durability question.

**Spec**

- A CI job (with network) compiles the amalgamation with
  `emcc -std=c99 -O2 -DSQLITE_CORE -DIMMU_PORTABLE_SHA256 -DIMMU_OMIT_KEYGEN`,
  where `IMMU_OMIT_KEYGEN` is a new macro that leaves out
  `immu_ecdsa_make_key` and `immu_ecdsa_sign`.
- A later `make wasm` builds sqlite-wasm with `immu.c` through
  `sqlite3_wasm_extra_init.c` and runs `tests/wrappers/scenario.sql` in Node
  against the OPFS-less in-memory VFS, for function tests only.
- Offline, testable now: the portable and `-pedantic` builds (E1). The
  `SQLITE_OMIT_VIRTUALTABLE` variant fails (F2, E12).

## 6. One-line adoption API, defaults, messages

**Options**

- (a) The plan as written: `immu_init(name)` + `immu_enable(table, mode [, options])`.
- (b) Add C helpers `immu_open(path, &db)` and `immu_attach(db)`.
- (c) `immu_enable(table)` initialises the database implicitly with
  `defaultdb`.
- (d) (a) with idempotent calls, a default mode and fix-it messages.

**Arguments**

- (S) Option (c) saves one line, but the database name ends up in every signed
  state forever and cannot be changed afterwards. A silent default is the
  wrong place to save a line. Option (b) adds API surface in C only;
  wrappers would still need the SQL path, and `immu_register` already does
  all per-connection setup (P6). Apps run setup code at every start, so
  `immu_init` and `immu_enable` must be idempotent, or every adopter writes
  `IF NOT EXISTS` logic.
- (C) Default mode: `versioned` records everything and keeps the app's
  `UPDATE` and `DELETE` working. `append_only` adds prevention, not evidence,
  and would break an existing app on its first update. So defaulting to
  `versioned` loses no history and breaks nothing.
- (P) Signing is C-only (`immu_set_signer`), so Python, Node, Java and .NET
  users cannot sign states without a native shim. Per-language shims are
  maintenance in N languages. A pure SQL step keeps the key outside the
  extension, as the plan requires: the host signs `immu_state_digest(state)`
  with its own crypto library and calls `immu_attach_signature(msg, der, pub)`.
  That function checks the signature against the public key pinned in
  `_immu_meta` and returns the signed message (P4). It writes nothing, so the
  publication rules hold.

**Decision: (d)**, plus `immu_check`, `immu_version` and the signing path of
P4. No `immu_open`.

**Spec**

- `immu_init(name)`: on an initialised file with the same name it returns 0
  and changes nothing. With a different name it fails with "immu: already
  initialised as 'x'; the name is part of every signed state and cannot
  change".
- `immu_enable(table [, mode = 'versioned' [, options_json]])`: on a table
  already enabled in the same mode it returns the existing `table_id`; a
  different mode fails. Before `immu_init` it fails with "immu: run
  SELECT immu_init('<name>') first".
- Every rejection names the reason and a fix that can be copied:
  - TEXT key without a maximum length: "immu: orders.sku is a TEXT key; give
    its maximum length: SELECT immu_enable('orders', 'versioned',
    '{\"max_len\":{\"sku\":64}}')".
  - Non-STRICT table: "immu: orders is not STRICT; recreate it with STRICT
    (see docs: migrating to STRICT)".
  - Plus the width and primary-key limits from §4 and attached schemas.
- `immu_check` (table-valued, read-only, `DIRECTONLY`) returns
  `check, status, detail` rows for:
  - SQLite version and function-argument limit
  - `synchronous`, `recursive_triggers`, `trusted_schema` and `journal_mode`
  - whether a signer is set
  - each ledgered table's triggers and columns compared with the catalog
  - host triggers at risk under `recursive_triggers`
  - the ATTACH state

  An empty result with `status = 'ok'` rows means the connection is ready.
- `immu_version()` returns JSON: `{"version":"0.1.0","format":1,"sqlite":"3.54.1","sha256":"armv8-sha2","form":"amalgamation"}`.

**README quick start** (target text; uses functions that are still Phase 2,
or are proposals, as marked):

```c
/* C / C++ / Swift (static) */
#include "immu.h"
sqlite3 *db;
sqlite3_open("app.db", &db);
immu_register(db);                       /* every connection; sets synchronous FULL, recursive_triggers ON */
sqlite3_exec(db,
  "PRAGMA journal_mode = WAL;"
  "SELECT immu_init('appdb');"           /* once per file, idempotent */
  "SELECT immu_enable('orders');",       /* once per table, default 'versioned' */
  0, 0, 0);
/* ... ordinary INSERT/UPDATE/DELETE ... */
/* SELECT immu_state();  SELECT * FROM immu_audit;  SELECT * FROM immu_check; */
```

```python
# Python 3.10+ built with loadable extensions (not macOS /usr/bin/python3)
import sqlite3
db = sqlite3.connect("app.db", isolation_level=None)
db.enable_load_extension(True)
db.load_extension("./immu")              # immu.so / immu.dylib / immu.dll
db.enable_load_extension(False)
db.execute("PRAGMA journal_mode = WAL")
db.execute("SELECT immu_init('appdb')")
db.execute("SELECT immu_enable('orders')")
db.execute("INSERT INTO orders VALUES (1, 'acme', 120.0)")
state = db.execute("SELECT immu_state()").fetchone()[0]   # immudb ImmutableState bytes
```

```js
// Node node:sqlite (tested on 24.15; earliest version with allowExtension not checked offline)
// better-sqlite3: db.loadExtension("./immu")
import { DatabaseSync } from "node:sqlite";
const db = new DatabaseSync("app.db", { allowExtension: true });
db.loadExtension("./immu");
db.enableLoadExtension(false);
db.exec(`PRAGMA journal_mode = WAL;
         SELECT immu_init('appdb');
         SELECT immu_enable('orders');`);
db.prepare("INSERT INTO orders VALUES (?, ?, ?)").run(1, "acme", 120.0);
```

```go
// Go, mattn/go-sqlite3 (cgo). Every pooled connection loads the extension.
sql.Register("sqlite3_immu", &sqlite3.SQLiteDriver{Extensions: []string{"./immu"}})
db, _ := sql.Open("sqlite3_immu", "file:app.db?_journal_mode=WAL")
db.Exec("SELECT immu_init('appdb')")
db.Exec("SELECT immu_enable('orders')")
db.Exec("INSERT INTO orders VALUES (1, 'acme', 120.0)")
```

```rust
// Rust, rusqlite features ["bundled", "load_extension"]
let db = rusqlite::Connection::open("app.db")?;
unsafe {
    let _g = rusqlite::LoadExtensionGuard::new(&db)?;
    db.load_extension("./immu", None::<&str>)?;
}
db.execute_batch("PRAGMA journal_mode = WAL;
                  SELECT immu_init('appdb'); SELECT immu_enable('orders');")?;
```

```java
// Java, xerial sqlite-jdbc; with HikariCP put the load_extension call in connectionInitSql
SQLiteConfig cfg = new SQLiteConfig();
cfg.enableLoadExtension(true);
Connection c = DriverManager.getConnection("jdbc:sqlite:app.db", cfg.toProperties());
try (Statement s = c.createStatement()) {
  s.execute("SELECT load_extension('./immu')");
  s.execute("PRAGMA journal_mode = WAL");
  s.execute("SELECT immu_init('appdb')");
  s.execute("SELECT immu_enable('orders')");
}
```

```csharp
// .NET, Microsoft.Data.Sqlite: call LoadExtension after every Open()
using var c = new SqliteConnection("Data Source=app.db");
c.Open();
c.LoadExtension("immu");
using var cmd = c.CreateCommand();
cmd.CommandText = "PRAGMA journal_mode = WAL; SELECT immu_init('appdb'); SELECT immu_enable('orders');";
cmd.ExecuteNonQuery();
```

The Go, Java and .NET snippets are written from the wrappers' documented APIs
and have not been run. Rust, Python, Node, C and Swift ran with the
equivalent hand-written setup (E2–E6), because `immu_enable` does not exist
yet.

## 7. Packaging and CI

**Options:** (a) source only; (b) source plus host-platform binaries built
locally; (c) source plus binaries for every platform, built by CI on native
runners.

**Arguments**

- (S) Most wrapper users need a binary. Python, Node, Java and .NET users
  rarely have a C toolchain ready, so (c) is what makes "one line" true.
- (C) Binaries have to be reproducible and traceable: SBOM, checksums, the
  exact SQLite headers used (only the headers; the loadable library uses the
  host's SQLite through `sqlite3_api`).
- (P) This Mac cannot cross-build Linux or Windows libraries offline: there is
  no sysroot. Native CI runners are simpler than cross toolchains.

**Decision: (c)**, with the local `make dist` limited to the host platform.

**Spec: Makefile targets** (all offline once the pinned SQLite has been fetched)

| Target | Output |
| --- | --- |
| `make amalgamation` | `build/dist/immu.c`, `immu.h`, `immu_verify.c`, `immu_verify.h` via `tools/amalgamate.py` |
| `make loadable` | `build/dist/immu.dylib` (macOS) / `immu.so` (Linux) / `immu.dll` (MinGW or MSVC in CI) from the amalgamation; `-O2 -fPIC`, no `SQLITE_CORE`, only `sqlite3_immu_init` exported (macOS `-Wl,-exported_symbol,_sqlite3_immu_init`, Linux a version script, Windows the existing `__declspec(dllexport)`) |
| `make test-dist` | `test_ledger` and `test_proofs` (with the Go checker) built from the static amalgamation; symbol-prefix check; loadable scenario under W3 |
| `make wrappers` | W1–W7 from §2; each missing toolchain prints `SKIP <name>: <reason>` |
| `make dist` | `build/dist/immu-sqlite-<version>-<os>-<arch>.tar.gz` with the amalgamation, the host loadable library, `LICENSE` (Apache-2.0), `NOTICE` (micro-ecc v1.2 BSD-2-Clause text and upstream commit), `sbom.spdx.json` and `SHA256SUMS` |

- `make test` gains `test-dist` and `wrappers`. Wrapper SKIPs do not fail
  `make test`, but they are listed in the results file.
- Versioning: `IMMU_VERSION` (semver) in `immu.h`, with `0.x` until the
  relicensing question is closed. The ledger format stays `IMMU_FORMAT_VERSION`
  in `_immu_meta`, and changing it is a major-version change.
  `immu_version()` reports both.
- SBOM: SPDX 2.3 JSON, generated by the amalgamation script from the
  `vendor/micro-ecc/README.md` hashes. It lists immu-sqlite (Apache-2.0) and
  micro-ecc (BSD-2-Clause, tag v1.2, commit `541b3a7...`, tarball SHA-256).
  SQLite is listed only as "build-time headers, public domain", because it is
  not shipped.
- CI (owner to choose a provider): macOS arm64, Linux x86_64 with gcc and
  clang, Linux arm64 and Windows MSVC. Each runs `make test` (Windows: build
  plus a scenario run), an ASan/UBSan build of `test_ledger`, the
  `SQLITE_OMIT_VIRTUALTABLE` build (F2) and the WASM compile check (§5).
  Wrapper jobs with network: better-sqlite3, mattn, xerial and
  Microsoft.Data.Sqlite.
- Language packages (§2, B) are built in CI but not published.

## Proposals for `docs/plan-changes.md` (owner's call)

| # | Proposal | Why |
| --- | --- | --- |
| P1 | `immu_record(table_id, op, pk...)` reads the row from `main.<table>` (insert, update) or takes the key's latest entry value (delete); triggers stop passing columns; then mark it `SQLITE_INNOCUOUS` | Removes the width limit and the "malformed schema" portability failure (§4); forged, stale and cross-schema calls can only record true state (F1); `trusted_schema = OFF` hosts work. Needs a benchmark (one extra primary-key lookup per row) |
| P2 | Qualify all internal SQL with `main.`, and have `immu_record` fail when the firing table is not in `main` | Minimal fix for F1 if P1 is deferred |
| P3 | Replace `sqlite3_set_clientdata` with per-function user data, and `immu_set_signer` with `sqlite3_bind_pointer` to an internal `DIRECTONLY` function; lower the SQLite floor from 3.44 to 3.37 | Apple system SQLite has `set_clientdata` only from macOS/iOS 26 (E7); 3.37 is the `STRICT` floor |
| P4 | Pure `immu_state_digest(msg)` and `immu_attach_signature(msg, der_sig, pub)`; the signature is checked against the pinned public key | Signing for wrappers without C, with no key in the extension and no write |
| P5 | Publication fails when a ledgered table's triggers are missing or its columns differ from `_immu_columns` (checked when the schema cookie changes) | Turns `DROP TABLE`, Alembic batch mode and direct `ALTER` from audit-only into loud failures |
| P6 | `immu_register` raises `main.synchronous` to `FULL` if lower | Apple WAL default drops to `NORMAL` (E8); removes the most-forgotten line |
| P7 | Add "primary key at most 8 columns" (immudb `MaxNumberOfColumnsInIndex`) and the 127-argument portable limit to the supported-subset table | Missing from the plan; the immudb server would reject such a catalog |
| P8 | Deliverables are the generated amalgamation (`immu.c`/`.h`) and the standalone verifier (`immu_verify.c`/`.h`); `src/` is the development form | Matches the plan's "one C file" promise; CLAUDE.md names the `src/` files |
| P9 | WASM out of v1; owner decides publication durability on non-durable VFSes before it ships | §5 |

## Needs the owner

- **Downloads** (none were made): `better-sqlite3`, `mattn/go-sqlite3`,
  `ncruces/go-sqlite3`, wasi-sdk, emsdk and the SQLite canonical source, a JDK
  and `sqlite-jdbc`, the .NET SDK and `Microsoft.Data.Sqlite`, and the Android
  SDK/NDK.
- **Xcode licence:** must be accepted (`sudo xcodebuild -license`) before any
  iOS simulator test. It is a licence acceptance, so it is not something an
  agent should do.
- **Licences:**
  - Every binary and amalgamation must carry the micro-ecc BSD-2 notice
    (NOTICE file plus the amalgamation header).
  - Publishing packages or binaries was blocked by the immudb BUSL-1.1
    relicensing question; the owner settled it on 15 Nov 2026 (immu-sqlite
    is Apache-2.0). Package names and registry accounts remain the owner's.
  - Language package names and registry accounts are the owner's to create.
- **Decisions:** P1–P9 above; the CI provider; whether `make test` may
  depend on the uv-managed Python under `~/.local/share/uv` (W3) or should
  use a pinned interpreter path variable.

## Appendix: evidence

All commands ran on macOS (Darwin 27.2, arm64), offline, from
the repository root. Scratch files are in
`build/decisions/`. Other files in that directory (`nested*.c`, `probe*.sql`,
`trusted.c`) are not from this review.

**E1, amalgamation prototype**

```
$ python3 -I build/decisions/amalg_proto.py src build/decisions/immu_amalg.c
$ wc -lc immu_amalg.c
    6343  236274 immu_amalg.c
$ grep '#include "' immu_amalg.c      # left in place: disabled branches and public headers
#include "app_error.h"
#include "nrf_crypto_rng.h"
    #include "asm_arm.inc"
    #include "asm_avr.inc"
#include "immu.h"
#include "sqlite3ext.h"
$ cc -std=c99 -pedantic -O2 -Wall -Wextra -Werror -fPIC -dynamiclib -I$S -Isrc immu_amalg.c -o immu_amalg.dylib    # ok
$ cc ... -DSQLITE_CORE -c immu_amalg.c ; ./wide_amalg 10       # static: insert ok
$ cc ... -DIMMU_PORTABLE_SHA256 -fPIC -dynamiclib ...          # portable-ok
$ python3.13 py_test.py immu_amalg.dylib setup.sql
sqlite3.OperationalError: dlsym(0x75328020, sqlite3_immuamalg_init): symbol not found
$ cp immu_amalg.dylib amalg/libimmu.dylib; python3.13 py_test.py amalg/libimmu.dylib setup.sql
python 3.13.13 sqlite 3.53.1
tx count 3 state bytes 42
load without suffix ok: (1,)                  # load_extension('.../libimmu')
$ nm -gU immu_amalg.dylib | grep -v " _immu_\| _sqlite3_"
0000000000002bcc T _uECC_sign_with_k          # unprefixed symbol leak
$ cc ... -fvisibility=hidden -Wl,-exported_symbol,_sqlite3_immu_init ...   # entry hidden: "symbol not found"
$ cc ... -Wl,-exported_symbol,_sqlite3_immu_init ... ; nm -gU hidden/immu.dylib
000000000000a2d8 T _sqlite3_immu_init        # scenario passes: tx count 3
```

**E2, toolchain inventory**

```
python3 /usr/bin/python3 (3.9.6, SQLite 3.54.0, enable_load_extension: False)
uv Python 3.13.13 (SQLite 3.53.1, enable_load_extension: True)
node v24.15.0 (node:sqlite SQLite 3.51.3)   bun 1.3.11 (system SQLite 3.54.0)
go1.26.5   rustc 1.100.0 / cargo 1.100.0 (registry has rusqlite 0.32.1, libsqlite3-sys 0.30.1)
java/javac: stubs, "Unable to locate a Java Runtime"   mvn, gradle, dotnet: missing
emcc, wasm-ld, wasmtime, wasmer, zig: missing   swift 6.3.3   Xcode.app present, licence not accepted
Go module cache: no mattn/ncruces/modernc sqlite   npm cache: no better-sqlite3
Compile options (selected):
  Apple system 3.54.0: MAX_FUNCTION_ARG=127 OMIT_LOAD_EXTENSION DEFAULT_SYNCHRONOUS=2 DEFAULT_WAL_SYNCHRONOUS=1
  Python 3.13 / Node 24: MAX_FUNCTION_ARG=1000 DEFAULT_SYNCHRONOUS=2 DEFAULT_WAL_SYNCHRONOUS=2
  Defaults on all: recursive_triggers 0, synchronous 2, trusted_schema 1
```

**E3, loadable extension under wrappers** (`build/decisions/setup.sql` does
by hand what `immu_enable` will do)

```
$ cc -std=c99 -pedantic -O2 -Wall -Wextra -Werror -fPIC -dynamiclib -I$S -Isrc src/immu.c src/immu_verify.c -o build/decisions/immu.dylib
$ python3.13 -I py_test.py immu.dylib setup.sql
python 3.13.13 sqlite 3.53.1
tx count 3 state bytes 42
no-extension write fails: no such function: immu_record
sync NORMAL: immu: ledgered writes require PRAGMA synchronous = FULL or EXTRA
trusted_schema OFF: unsafe use of immu_record()
after WAL, synchronous = 2
WAL write ok; tx count 4
$ /usr/bin/python3 -I -c 'import sqlite3;sqlite3.connect(":memory:").enable_load_extension(True)'
AttributeError: 'sqlite3.Connection' object has no attribute 'enable_load_extension'
$ node node_test.mjs immu.dylib setup.sql
node v24.15.0 sqlite 3.51.3 tx 3 state bytes 42
no-extension write fails: no such function: immu_record
$ cd rs && cargo build --offline -q && ./target/debug/immu-rs-test immu.dylib setup.sql
rusqlite 0.32.1 bundled sqlite 3.46.0 tx 3
$ sqlite3 :memory: ".load immu.dylib"
Error: unknown command or invalid arguments:  "load". Enter ".help" for help
```

**E4, static link, auto-extension, width limits, unreadable file**

```
== Apple system libsqlite3, sqlite3_auto_extension
wide.c:15:3: warning: 'sqlite3_auto_extension' is deprecated: first deprecated in macOS 10.10 -
  Process-global auto extensions are not supported on Apple platforms
sqlite 3.54.0, SQLITE_LIMIT_FUNCTION_ARG 127, columns 123, immu_record args 127
  error: no such function: immu_init
== Apple system libsqlite3, immu_register(db)
sqlite 3.54.0, SQLITE_LIMIT_FUNCTION_ARG 127, columns 123, immu_record args 127 -> insert ok
sqlite 3.54.0, SQLITE_LIMIT_FUNCTION_ARG 127, columns 124, immu_record args 128
  error: too many arguments on function immu_record -> CREATE TRIGGER failed
== pinned amalgamation 3.54.1, sqlite3_auto_extension
columns 123 (127 args) ok; 255 (259) ok; 996 (1000) ok
columns 997, immu_record args 1001: error: too many arguments on function immu_record
== 200-column ledgered file made on 3.54.1, opened with Apple system SQLite 3.54.0
  PRAGMA synchronous=FULL       -> malformed database schema (_immu_ai_t) - too many arguments on function immu_record
  SELECT count(*) FROM t        -> malformed database schema (_immu_ai_t) - too many arguments on function immu_record
  INSERT INTO t (c1) VALUES (2) -> malformed database schema (_immu_ai_t) - too many arguments on function immu_record
$ grep -n "define SQLITE_MAX_FUNCTION_ARG" build/sqlite-amalgamation-3540100/sqlite3.c ~/.cargo/registry/src/*/libsqlite3-sys-0.30.1/sqlite3/sqlite3.c
build/sqlite-amalgamation-3540100/sqlite3.c:14936:# define SQLITE_MAX_FUNCTION_ARG 1000
libsqlite3-sys-0.30.1/sqlite3/sqlite3.c:13851:# define SQLITE_MAX_FUNCTION_ARG 127
```

**E5, Bun**

```
$ (cd repo root) bun bun_test2.ts immu.dylib setup.sql
sqlite 3.54.0
bun default FAIL: This build of sqlite3 does not support dynamic extension loading
$ bun bun_test2.ts immu.dylib setup.sql libsqlite3.dylib   # cc -dynamiclib of pinned sqlite3.c
sqlite 3.54.1
bun 1.3.11 custom tx 3
```

Side observation: run from `build/decisions/`, Bun's default picked up
`./libsqlite3.dylib` from the working directory (it reported 3.54.1 without
`setCustomSQLite`).

**E6, Swift with system SQLite**

```
$ swiftc -O -import-objc-header bridge.h -Isrc main.swift immu.o immu_verify.o -lsqlite3 -o swift_test
$ ./swift_test setup.sql
swift + system SQLite 3.54.0 tx 3
```

**E7, iOS simulator (compile only)**

```
$ clang -target arm64-apple-ios17.0-simulator -isysroot .../iPhoneSimulator.sdk -DSQLITE_CORE -Isrc -c src/immu.c
src/immu.c:61:49: warning: 'sqlite3_get_clientdata' is only available on iOS 26.0 or newer
src/immu.c:2041:8: warning: 'sqlite3_set_clientdata' is only available on iOS 26.0 or newer
$ sed -n 6521,6524p .../iPhoneSimulator.sdk/usr/include/sqlite3.h
API_AVAILABLE(macos(26.0), ios(26.0), watchos(26.0), tvos(26.0), visionos(26.0))
SQLITE_API void *sqlite3_get_clientdata(sqlite3*,const char*);
$ DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer xcrun --sdk iphonesimulator --show-sdk-path
You have not agreed to the Xcode license agreements. ...
```

**E8, synchronous and WAL on Apple SQLite**

```
$ /usr/bin/python3 -I -c '...'
apple sqlite 3.54.0 initial synchronous 2
after WAL 1
reopen WAL file 1
explicit FULL then WAL -> 2
```

**E9, recursive_triggers and a host updated_at trigger**

```
recursive_triggers 0 -> ok, updated_at = 1
   with UPDATE OF v: 1
recursive_triggers 1 -> too many levels of trigger recursion
   with UPDATE OF v: 1
```

**E10, F1: write through ATTACH lands in the wrong ledger**

Both `att_main.db` and `att_ledger.db` were set up with `setup.sql`. Then, on
a connection to `att_main.db` with the extension loaded, `ATTACH
'att_ledger.db' AS aux`, followed by `BEGIN IMMEDIATE; INSERT INTO aux.orders
VALUES (50, ...); COMMIT`:

```
main.orders has 50: 0 | aux.orders has 50: 1
main ledger entries: 4 | aux ledger entries: 3
```

Variants: with only the attached file ledgered and main not in a write
transaction, the insert fails with the misleading message "immu_record must
run inside a write transaction". With `BEGIN IMMEDIATE` and three
transactions, aux got three `_immu_tx` rows; no merge was reproduced, but
that is not proof of safety.

**E11, SQLite source references (pinned 3.54.1)**

- `sqlite3ExprFunctionUsable` (around `sqlite3.c:114170`): a function used in
  DDL (trigger or view) fails with "unsafe use of %#T()" if it is
  `SQLITE_DIRECTONLY`, or if it is not `SQLITE_INNOCUOUS` while
  `trusted_schema` is off.
- `sqlite3.h:6035/6037` define the two flags.
- `SQLITE_DEFAULT_RECURSIVE_TRIGGERS` is 0 (`sqlite3.c:15900`).

**E12, F2: SQLITE_OMIT_VIRTUALTABLE build**

```
$ cc -std=c99 -pedantic -Wall -Wextra -Werror -DSQLITE_CORE -DSQLITE_OMIT_VIRTUALTABLE -DIMMU_PORTABLE_SHA256 -I$S -Isrc -c src/immu.c
src/immu.c:182:13: error: unused function 'cache_clear' [-Werror,-Wunused-function]
```

**E13, feasibility of a function reading its own row from triggers** (Python
UDF as a stand-in for P1)

Inside one transaction: insert 2 rows, `UPDATE orders SET total = total*10`,
then `INSERT OR REPLACE` colliding on a `UNIQUE` column. Each line is
`(op, pk, row seen by the function)`:

```
(1, 1, (1, 'a', 1.0))
(1, 2, (2, 'b', 2.0))
(2, 1, (1, 'a', 10.0))
(2, 2, (2, 'b', 20.0))
(3, 1, None)            # REPLACE deleted row 1: the function sees no row; the value comes from the latest entry
(1, 3, (3, 'a', 9.0))
```

**E14, WASM toolchain**

```
$ clang --target=wasm32-unknown-unknown -c w.c
error: unable to create target: 'No available targets are compatible with triple "wasm32-unknown-unknown"'
$ rustup target list --installed
aarch64-apple-darwin
```

## Implementation notes

### Packaging, distribution and the wrapper exit test (2026-11-15)

These are choices made while implementing §1, §2, §6 and §7 where the spec
left something open, judged by (S), (C) and (P). Results and evidence are in
`docs/phase5-results.md`.

1. **Paths.** The generator is `tools/amalgamate.py`, as §1 says. The
   generated files go to `build/dist/` and are not committed (§1, §7). The
   task brief said `scripts/` and `dist/`; the decision doc is the spec. (P)
   Nothing generated is checked in, so it cannot go stale.
2. **Static name clashes are renamed by the generator, not by hand.**
   `src/immu_verify.c` and `src/immu.c` both define file-scope statics called
   `pb_varint` and `same_value`. In one file that does not compile. The
   generator finds statics defined in both parts and wraps the verifier
   part in `#define name immu_verify_static_name` ... `#undef`, and prints
   each rename. (C) `src/` stays the reference: the renaming only touches
   names private to one translation unit, and `test-dist` proves the result
   equivalent. (P) The renaming goes away by itself once `src/` renames one
   side, which is the suggested fix. (S) It needs no list to maintain.
3. **`IMMU_VERSION`** (semver, `0.1.0`) is set in the Makefile and inserted
   into the generated `immu.h` inside the include guard and under
   `#ifndef IMMU_VERSION`. `src/immu.h` does not define it yet (no `src/`
   edits allowed), so the version lives in one place (S), and the insertion
   becomes a no-op once `src/immu.h` defines it.
4. **Header provenance.** The header carries the SPDX line
   `Apache-2.0 AND BSD-2-Clause`, the micro-ecc licence text, `IMMU_VERSION`,
   the `HEAD` commit, and the SHA-256 of every inlined input. If `src/` has
   uncommitted changes, the commit line says so ("with uncommitted changes
   in src"); the input hashes are then the authority. There is no
   timestamp.
5. **The generator checks micro-ecc.** Each vendored file must match the
   SHA-256 pinned in `src/vendor/micro-ecc/README.md`, or generation fails.
   (C) The amalgamation and the SBOM claim "unmodified v1.2", and this keeps
   that claim true.
6. **Symbol-prefix check with an explicit known list.** `uECC_sign_with_k`
   leaks today (§1, "Fix before release"). The Makefile lists it in
   `DIST_KNOWN_LEAKS`; the check prints it as a known leak, fails on any
   other unprefixed symbol, and also fails if a listed symbol disappears, so
   the list cannot go stale. (C) The finding stays visible and the check
   stays strict, without blocking `make test` on another agent's file.
7. **`make test` includes `test-dist`; `make wrappers` stays separate.**
   This deviates from §7 ("`make test` gains `test-dist` and `wrappers`").
   (C) What `make test` proves should not depend on which runtimes happen
   to be installed (uv Python, Node, Bun, cargo's cache). (S) `make wrappers`
   is the Phase 5 exit test and is run and recorded explicitly. It runs in
   about 12 s, needs no network, and reports SKIP rows that never count as
   passes.
8. **Scenario as four files rather than one `scenario.sql`.**
   - `connect.sql` is run on every connection after loading. It sets
     `PRAGMA synchronous = FULL` because P6 has not landed.
   - `scenario.sql` is §2's scenario minus the failing statement.
   - `checks.tsv` holds the failing statements, each run on a fresh
     connection: duplicate key, `synchronous = NORMAL`, no extension,
     primary-key change, and tampering with `_immu_entries`.
   - `report.sql` is one query returning text `(k, v)` rows.

   (P) The sqlite3 CLI can only check an error per invocation, and a failing
   statement aborts multi-statement execution in every wrapper, so a fresh
   connection per check is what all seven environments can do identically.
   (S) Every harness is a short loop over the same files, and none contains
   SQL of its own.
9. **Hashing and verification happen in one C checker.** Harnesses print
   hex text. `tests/wrappers/wrapcheck.c`, built from the standalone
   `immu_verify.c` only, computes the entries hash and verifies the state
   and three proofs:
   - row 1 and row 2's deletion, both trust on first use;
   - row 1 from the trusted state `(2, immu_tx_alh(2))`, so the consistency
     proof is exercised too.

   The trusted-state proof was added after a bit-flip sweep showed that a
   trust-on-first-use proof leaves the source side unchecked. That matches
   immudb's client, but it is too weak on its own. (P) The CLI has no
   SHA-256 and the offline Rust setup has no hash crate. (C) There are no SQL
   `immu_verify_*` functions yet, so the C verifier is the only verifier, and
   this also proves `immu_verify.c` works standalone.
10. **W2 is static on Apple's system SQLite.** That library is built with
    `SQLITE_OMIT_LOAD_EXTENSION`, so "through the loadable build" is not
    possible on it. The P3 issue is a separate row, W2b: the same file
    compiled for `-mmacosx-version-min=15.0` with
    `-Werror=unguarded-availability-new`. It is reported as **XFAIL**
    (expected until P3), never as a pass. If it starts compiling, it reports
    XPASS, which counts as a failure until the docs and matrix are updated.
11. **W6 SKIP vs FAIL.** `cargo fetch --offline --locked` decides whether
    the crates are cached. If they are not, W6 is a SKIP with cargo's error.
    If they are cached and the harness then fails to build, it is a FAIL.
    `Cargo.lock` is the one the design review resolved offline (rusqlite
    0.32.1).
12. **Finding Python 3.13 offline:** `$PYTHON313` if set, otherwise
    `uv --no-cache python find 3.13` with downloads disabled, otherwise the
    newest `cpython-3.13*/bin/python3.13` under uv's install directory.
    `--no-cache` is needed because uv's cache can be unreadable from a
    sandbox. This also answers the open question "may `make test` depend on
    the uv-managed Python" for the wrappers: the path is discovered with
    an override, not hard-coded.
13. **Bun.** W5 uses `Database.setCustomSQLite` with a `libsqlite3.dylib`
    built from the pinned amalgamation (`build/wrappers/`). N2 runs from
    `tests/wrappers/bun/`, which has no `libsqlite3.dylib`, because Bun picks
    one up from the working directory (E5).
14. **Loaders** live under `bindings/python/immu_sqlite/` and
    `bindings/node/`, so the repository root does not fill up with language
    directories. They look for the binary in this order: the explicit path,
    then `$IMMU_SQLITE_EXT`, then `immu.{dylib,so,dll}` next to the package.
    They call `load_extension` and nothing else. The Node loader also works
    for Bun (any object with `loadExtension`). `package.json` and
    `pyproject.toml` exist so the packages can be built later. Nothing is
    published.
15. **`LICENSE`** at the root is the canonical Apache-2.0 text, copied from
    a local Go module cache: SHA-256
    `c71d239df91726fc519c6eb72d318ec65820627232b2f796219e87dcf35d0ab4`,
    identical in two unrelated modules. No download was needed.
16. **SBOM.** SPDX 2.3 JSON for the files in the release directory. It lists
    three packages: immu-sqlite (Apache-2.0), micro-ecc (BSD-2-Clause, tag,
    commit, tarball hash, per-file hashes) and SQLite as "build-time headers
    only, not shipped" (public domain, as a `LicenseRef`). For determinism,
    `created` is the commit time of `HEAD`, and the document namespace is
    derived from the file hashes under `https://immu-sqlite.invalid/`. The
    real domain is an owner item. The tarball itself is not byte-reproducible
    (BSD tar records mtimes); its contents and `SHA256SUMS` are.
17. **Loadable build:** `-O2 -fPIC`, no `-g`, not stripped. On macOS only
    `-Wl,-exported_symbol,_sqlite3_immu_init` is used. Linux gets
    `tools/immu.map`, which is untested here. Not using `-fvisibility=hidden`
    follows E1, where it hid the entry point.

### Extension side: P3–P7, §3/§6 adoption API (2026-11-15)

Choices made while implementing the extension side of Phase 5 (P3–P7, §3,
§6, the SQL verify functions and the packaging fixes), judged by (S), (C)
and (P). Evidence: `docs/phase5-results.md`, "Extension changes".

1. **Per-connection state without `sqlite3_set_clientdata` (P3).** Every
   SQL function and module of the extension carries the state as its user
   data, with a reference count; each registration takes a reference and the
   destructor drops it, so the last one frees the state (SQLite also calls
   the destructor when a registration fails). Internal helpers now take the
   state, which holds the `sqlite3 *`, instead of looking it up by handle.
   The C API (`immu_set_signer`, `immu_set_clock`) finds the state by
   preparing `SELECT immu__conn(?1)` and binding a typed pointer
   (`sqlite3_bind_pointer`, type `"immu-sqlite-conn-<version>"`);
   `immu__conn` is `DIRECTONLY` and does nothing from SQL text, which cannot
   create pointer values. Rejected: a process-global table keyed by handle
   (C: needs a mutex SQLite does not offer extensions safely; P: a hidden
   global is what P3 removes). (P) Works on every SQLite since 3.20.
2. **`immu_register` is idempotent by construction.** `immu__conn` is
   registered last, so its presence means a complete registration; a second
   `immu_register` (or a `load_extension` after a static registration)
   returns `SQLITE_OK` and keeps the existing state, signer included.
3. **The floor is checked at run time, not only at compile time.**
   `sqlite3_libversion_number() < 3037000` makes registration fail
   (`SQLITE_ERROR`, `*pzErrMsg` for the loadable form, `sqlite3_log` for
   both) before any other API is called, so a loadable build never calls a
   missing `sqlite3_api` slot. A SQLite without the JSON functions is
   refused the same way (options, `immu_history` keys and the audit use
   them), judged from its compile options. A
   `#error` catches older headers. **How 3.37 was checked without its
   sources** (none are on this machine, nothing was downloaded): the
   `sqlite3_*` calls in `src/` against the members `sqlite3ext.h` (3.54.1)
   marks as "3.38.0 and later" (none used; `set_clientdata` only in a
   comment); the internal SQL scanned for newer features (`unixepoch()`,
   3.38, replaced by `strftime('%s', 'now')`; `pragma_table_list` and
   `STRICT` are 3.37); a strict compile against the oldest header here,
   SQLite 3.43.2 in `MacOSX15.4.sdk` (needed designated initializers for
   `sqlite3_module`, whose member list grew in 3.44); and W2b. Not run on a
   real 3.37 or 3.38.
4. **`synchronous` is set explicitly, not only raised (P6).**
   `immu_register` runs `PRAGMA main.synchronous = FULL` unless the value is
   `EXTRA`, also when it already reads `FULL`. On Apple's SQLite an unset
   value reads 2 and drops to 1 when the file switches to WAL; an explicit
   one survives (re-measured, `docs/phase5-results.md`). Raising only values
   below 2 would have left every Apple WAL app failing its first ledgered
   write. (S) The quick start loses its `PRAGMA` line. It is best effort:
   reading and setting the pragma reads the schema, so inside an open
   transaction ("Safety level may not be changed inside a transaction") or
   while another connection holds the file locked (rollback journal, no busy
   handler yet), registration leaves it and still succeeds; `immu_record`
   and publication check it on every call and fail with the fix. The first
   full `make test` run found this: `ship-e2e` opens a file that three
   writers are committing to, and registration failed with "SQL logic
   error" because a schema read inside registration got `SQLITE_BUSY`.
   Registration now reads no schema it cannot do without: the JSON check
   uses compile options (`SQLITE_OMIT_JSON`, `SQLITE_ENABLE_JSON1` on 3.37),
   and the `immu__conn` probe treats a locked file as "not registered yet",
   which is right for a new connection (the C API then returns
   `SQLITE_MISUSE`, and the caller may retry).
5. **`temp_store` and the statement-journal threshold are not set.**
   Measured (5 interleaved repetitions, `insert_batch` 100 rows per
   transaction, WAL): with the index on 4.65 → 2.91 ms with
   `temp_store = MEMORY` and 2.82 ms with a 1 MiB statement-journal
   threshold (no fullfsync); 13.46 → 10.47 / 10.40 ms with fullfsync; with
   the index off no difference (0.58 / 0.61 / 0.57 ms). (C, S: no surprises
   for the host) `temp_store` is per connection but covers the host's own
   temporary tables, sorter spills and `VACUUM`, which then grow in RAM
   without bound, a risk on phones. The threshold, the targeted fix, is
   process-wide (`sqlite3_config(SQLITE_CONFIG_STMTJRNL_SPILL)` before
   `sqlite3_initialize`, or `-DSQLITE_STMTJRNL_SPILL`), which an extension
   cannot set. The README gives both, with these numbers, for hosts that
   want them.
6. **Flags (§3).** `DIRECTONLY`: every admin function (`immu_init`,
   `immu_enable`, `immu_backfill`, `immu_disable`, `immu_alter`,
   `immu_index_enable`, `immu_pin_signer`, `immu_record_state`,
   `immu_freeze`, `immu_unfreeze`), every publication function
   (`immu_state`, `immu_verifiable_*`, `immu_latest_claim`,
   `immu_export_tx`, `immu_head`, `immu_tx_alh`, `immu_attach_signature`)
   and `immu_check`. `INNOCUOUS | DETERMINISTIC`: `immu_state_digest`,
   `immu_version` and the `immu_verify_*` functions; `immu_verify_error` is
   `INNOCUOUS` only. `immu_record` stays `INNOCUOUS` (P1 landed in Phase 2).
   SQLite trusts the TEMP schema, so a TEMP view or trigger can still call a
   `DIRECTONLY` function; that is SQLite's rule (the threat is a hostile
   file, and TEMP objects are the connection's own).
7. **Structure check at publication (P5).** Every publication function
   except `immu_head` (an operator needs the head during recovery; it adds
   no content) refuses when, for an enabled table: the table is missing, one
   of its three generated triggers (by name, on that table) is missing, or
   its columns (`pragma_table_xinfo`, lower-cased, in `cid` order) differ
   from the ledger's current columns in `col_id` order. The message names the
   problem and the fix: `immu_alter` for drift, `immu_disable` +
   `immu_enable` with the original mode and options to re-enable, or
   `immu_disable` for a dropped table. The result is cached per connection
   and recomputed only when `pragma_schema_version` or `catalog_version`
   changes, so a publication call pays one cached statement and the write
   path pays nothing. Trigger bodies are not compared; `immu_audit` does
   that. (C) Alembic batch mode, `DROP TABLE` and a direct `ALTER TABLE` are
   now loud at the next publication, not only at the next audit.
8. **`immu_check` reports problems only.** Columns `check, status
   ('error' | 'warn'), table_name, detail, fix`; no rows means ready, the
   same convention as `immu_audit`. Rows: `not_initialized`, `synchronous`,
   `recursive_triggers`, `frozen`, the three structure findings of 7,
   `backfill_pending`, `signer` (key pinned, no signer on this connection),
   `attached_ledger`, `host_trigger` (an UPDATE trigger without `UPDATE OF`
   or `WHEN` that updates its own table; a text heuristic, so `warn`).
   Differences from §6's list, deliberately: no SQLite-version or
   function-argument rows (registration refuses old versions; with P1 the
   triggers take at most 10 arguments), no `trusted_schema` row
   (`immu_record` is `INNOCUOUS`), no `journal_mode` row (both modes work).
9. **`immu_init` is idempotent with a return value.** 1 when it creates the
   ledger, 0 when the file already has one with that name. Another name
   fails ("already initialised as 'x'; the name is part of every signed
   state and cannot change"); an explicit `index` option that differs from
   the file fails with the fix (`immu_index_enable()`, or drop the option).
   The plan's table says "Returns 1" (plan-changes 37).
10. **Signing from SQL (P4).** `immu_state_digest(state)` returns immudb's
    32-byte state digest; `immu_state_digest(state, 'payload')` returns the
    bytes before hashing, because most libraries hash as part of ECDSA
    signing (Node `crypto.sign('sha256')`, WebCrypto, Java
    `SHA256withECDSA`, .NET `SignData`); both yield a signature over the same
    digest. `immu_attach_signature(state, signature, public_key)` accepts
    DER or raw `r || s` (WebCrypto and .NET produce the latter), refuses an
    already signed state, and checks that the state is this file's (database
    name, Alh of that transaction) and that the signature verifies under the
    key, which must be the pinned key if one is pinned. It obeys the
    publication rules (no write transaction, durable, intact structure).
    With a pinned key, `immu_state()` alone still refuses an unsigned state;
    `immu_state('unsigned')` is the explicit input for this path. Open:
    signed proofs (`immu_verifiable_*` with a pinned key) still need the C
    signer; attaching signatures to proofs is not done.
11. **SQL verify functions are part of v1.** The plan's SQL API lists them
    and the wrappers need them to verify without C. `immu_verify_sql_entry
    (entry, expect, trusted_state)`, `immu_verify_tx(vtx, expect,
    trusted_state)` (the transaction id is `"tx"` in the expectation) and
    `immu_verify_latest(msg, expect, flags, trusted_state)` call the C
    verifier. The expectation is a JSON object (database name, public key,
    table id, key and row columns with explicit types), parsed strictly:
    unknown keys and wrong types are errors, never a silent NULL.
    Verification failure returns NULL, as the plan says; the new trusted
    state is an unsigned `ImmutableState`. `immu_verify_error()` returns the
    verifier's last reason (one process-wide slot). The brief's name
    `immu_verify_sql_get` is the plan's `immu_verify_sql_entry`; the plan's
    name is kept.
12. **P7.** `MaxNumberOfColumnsInIndex = 8` at the pinned commit
    (`embedded/sql/engine.go:136`), enforced in `CreateIndexStmt.execAt`
    (`stmt.go:856`), which `CREATE TABLE` uses for the primary index. The
    check was already in `immu_enable`; the message now gives the count and
    the fix. The 127-argument limit no longer matters: since P1 the
    triggers pass 2 + (at most 8) key arguments. The separate cap of 200
    columns in `immu_enable` (a fixed array) remains; the row-size limit of
    4,096 bytes bites first for most tables.
13. **Fix-it messages.** Every rejection of `immu_enable`, the
    not-initialised case, the settings checks, the signer errors and the
    publication refusals end with what to run or change. A test checks a
    representative substring of each.
14. **Packaging fixes.** `pb_varint` and `same_value` in `immu_verify.c`
    became `pbr_varint` and `same_ivalue`; the generator no longer renames
    and instead fails on any clash. `uECC_sign_with_k` is prefixed;
    `DIST_KNOWN_LEAKS` is empty. F2 was more than a warning: without
    virtual tables, the per-table row statement stayed prepared and
    `sqlite3_close` failed with `SQLITE_BUSY`; it is now finalized after each
    use in that build, and `test-dist` builds and runs `test_ledger` with
    `-DSQLITE_OMIT_VIRTUALTABLE`.
15. **`IMMU_VERSION` has one home**, `src/immu.h`. The Makefile reads it from
    there; the generator checks `--version` against it instead of inserting
    a define.
16. **`make sanitize`** builds the extension suites with ASan and UBSan.
    It is separate from `make test` because it rebuilds everything. Leak
    detection is off (not supported on this platform's ASan).
17. **Commits.** The extension changes are one commit (`c550012`): P3
    touched the signature of most internal helpers in `src/immu.c`, and the
    other items were built on top of it in the same file; splitting after
    the fact was not attempted. The packaging fixes, the wrappers and the
    docs are separate commits.
