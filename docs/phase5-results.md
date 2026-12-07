<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Phase 5 results: packaging, distribution and the wrapper exit test

Scope of this file: the packaging part of Phase 5 (decisions
`docs/decisions/phase5.md` §1, §2, §6, §7, proposal P8). Wide tables and WASM
are not covered here (WASM is deferred, P9).

Machine: macOS (Darwin 27.2), arm64, Apple clang 21.0.0, GNU Make 3.81,
offline. Run on 2026-11-15, 20:19–20:21 CET.

**Tree state.** `src/` was being changed by other agents during this work,
so the runs below used commit `145683b` plus uncommitted `src/` changes. The
exact inputs are recorded in the generated `build/dist/immu.c` header:

```
 * IMMU_VERSION 0.1.0
 * git commit   145683b2ac0b9b07e5642ec0c71b9699e2c4ce6a (with uncommitted changes in src)
 *   98dd736b9fcf7f549818fd504b5aeb40b121f3911aa79f0f8c54dfc8ffbc9044  src/immu_verify.h
 *   0e24f6af41c27ced9908617dca82e11f2a9a2179da50133bc21f80f5aa658117  src/immu_verify.c
 *   cb3fd4498a44b483f9f94bacae7d69b2dd89e2b556719c86272532bd4e9e9ee5  src/immu.c
 *   c551bab48f36ffa376ccbe4905bef8cd45bf1bccea402bcc65417d5f9db0ab5e  src/immu_index.c
 *   ba3147adaab7c38374b84762b65ea4f740466f8bead315d234c46057a287f485  src/immu_inspect.c
```

(micro-ecc files: unchanged, hashes as in `src/vendor/micro-ecc/README.md`.)

## What exists

| Item | Where |
| --- | --- |
| Amalgamation generator (Python 3 stdlib, `python3 -I`) | `tools/amalgamate.py` |
| Generated sources (build output, not committed) | `build/dist/immu.c`, `immu.h`, `immu_verify.c`, `immu_verify.h`, `NOTICE` |
| Loadable extension | `build/dist/immu.dylib` (Linux: `immu.so`, version script `tools/immu.map`) |
| Symbol-prefix check | `tools/check_symbols.sh` (`make dist-symbols`) |
| Release directory and tarball | `build/dist/immu-sqlite-0.1.0-darwin-arm64{,.tar.gz}`: amalgamation, `immu.dylib`, `LICENSE`, `NOTICE`, `README.md`, `sbom.spdx.json` (SPDX 2.3), `SHA256SUMS` |
| Wrapper exit test | `tests/wrappers/` (`make wrappers`) |
| Thin loaders (not published) | `bindings/python/immu_sqlite/__init__.py` (`load(conn)`), `bindings/node/index.mjs` (`load(db)`) |
| Quick starts | `README.md` (only environments that passed below) |
| Licence text | `LICENSE` (Apache-2.0, canonical text) |

Make targets: `make amalgamation`, `make loadable`, `make dist-symbols`,
`make test-dist`, `make dist`, `make wrappers`. `make test` now also runs
`test-dist`. `make wrappers` is not part of `make test`; see "Implementation
notes" in the decision doc.

## Evidence

### `make amalgamation`

```
$ touch tools/amalgamate.py && make amalgamation
python3 -I tools/amalgamate.py amalgamate --src src --out build/dist --version 0.1.0 --report-clashes
amalgamate: static name in both translation units, renamed in the verifier part: pb_varint
amalgamate: static name in both translation units, renamed in the verifier part: same_value
touch build/dist/.stamp
   12897  508561 build/dist/immu.c
      81    3025 build/dist/immu.h
    6155  230853 build/dist/immu_verify.c
     356   17225 build/dist/immu_verify.h
   19489  759664 total
```

Determinism: two further runs into separate directories, compared with each
other and with `build/dist`:

```
$ python3 -I tools/amalgamate.py amalgamate --src src --out build/det-a --version 0.1.0
$ python3 -I tools/amalgamate.py amalgamate --src src --out build/det-b --version 0.1.0
$ for f in immu.c immu.h immu_verify.c immu_verify.h NOTICE; do cmp build/det-a/$f build/det-b/$f && cmp build/det-a/$f build/dist/$f && echo "identical: $f"; done
identical: immu.c
identical: immu.h
identical: immu_verify.c
identical: immu_verify.h
identical: NOTICE
$ shasum -a 256 build/dist/immu.c build/dist/immu_verify.c
f67da73b80660aa913b760802c69d0d687caf7d8b66fa1803871ff66ec9f27a1  build/dist/immu.c
e4c2d70bc25746b4fd0460697701edfa8cae2c63f6f4d2cce66cd2a9b81c81fa  build/dist/immu_verify.c
```

Includes left in place (disabled micro-ecc branches whose targets are not
vendored, and the public headers):

```
$ grep -n '#include "' build/dist/immu.c
1420:#include "app_error.h"
1421:#include "nrf_crypto_rng.h"
1527:    #include "asm_arm.inc"
1531:    #include "asm_avr.inc"
6170:#include "immu.h"
6173:#include "sqlite3ext.h"
```

Strict compiles of the generated `immu.c` (`-std=c99 -Wall -Wextra -Werror
-pedantic -fPIC`, pinned SQLite 3.54.1 headers):

| Variant | Result |
| --- | --- |
| loadable `-O2` (`make loadable`) | ok |
| static `-O2 -DSQLITE_CORE` (`make dist-symbols`) | ok |
| `-O0`, `-O3`, `-Os` | ok |
| `-O2 -DIMMU_PORTABLE_SHA256 -DSQLITE_CORE` | ok |
| `-O2 -DSQLITE_OMIT_VIRTUALTABLE -DSQLITE_CORE` | **fails**, see "Findings in src" |
| standalone `immu_verify.c`, `-O2`, with and without `-DIMMU_PORTABLE_SHA256` | ok |

### `make loadable` and `nm`

```
$ touch build/dist/.stamp && make loadable
cc -std=c99 -pedantic -Wall -Wextra -Werror -O2 -fPIC -Ibuild/sqlite-amalgamation-3540100 -Ibuild/dist build/dist/immu.c -dynamiclib -Wl,-exported_symbol,_sqlite3_immu_init -o build/dist/immu.dylib
exported symbols: _sqlite3_immu_init
-rwxr-xr-x@ 1 user  staff  273656 Nov 15 20:18 build/dist/immu.dylib
$ nm -gU build/dist/immu.dylib
0000000000011eec T _sqlite3_immu_init
$ size build/dist/immu.dylib
__TEXT	__DATA	__OBJC	others	dec	hex
229376	16384	0	32768	278528	44000
```

The target itself fails (and moves the file aside) unless the export list is
exactly `sqlite3_immu_init`.

### `make dist-symbols` (static amalgamation)

```
sh tools/check_symbols.sh "uECC_sign_with_k" build/dist-test/immu_static.o build/dist-test/immu_verify.o
check_symbols: KNOWN LEAK (src fix pending): uECC_sign_with_k
check_symbols: ok (47 exported symbols, all prefixed except the known list)
```

`uECC_sign_with_k` is exported without the `immu_` prefix (also from `src/`;
phase5.md §1 "Fix before release"). It is listed as a known exception so the
check stays strict for everything else; it fails if a new unprefixed symbol
appears or if the listed one disappears.

### `make test-dist`

The existing suites, rebuilt from the generated files: the extension tests
from `build/dist/immu.c` (static, `-DSQLITE_CORE`), the verifier tests from
the standalone `build/dist/immu_verify.c`, both SHA-256 implementations, the
2-statement cache variant, and the proofs from the amalgamation checked by
immudb's own unmodified verification code (`tests/immudb-verify`,
`GOPROXY=off`). Full log: `build/test-dist.log`. Exit status 0.

```
$ make test-dist
check_symbols: ok (47 exported symbols, all prefixed except the known list)
test_hash (sha256 armv8-sha2): 664 checks, 0 failures
test_hash (sha256 portable): 664 checks, 0 failures
test_ledger: 3050 checks, 0 failures
test_sql: 232 checks, 0 failures
test_enable: 106 checks, 0 failures
test_inspect: 267 checks, 0 failures
test_transport: 33 checks, 0 failures
test_ledger: 3031 checks, 0 failures            # IMMU_STMT_CACHE=2
test_index: 12119 checks, 0 failures
test_proofs: 37 transactions, 1406 vtx, 56 sql entries written to build/dist-test/run/proofs/proofs.json; 0 local failures
immudb-verify: 19757 checks, 0 failures
test_verify: 119239 checks, 0 failures
test-dist: the generated build/dist files pass the suites above
```

(Wall time about 50 s.)

### `make wrappers`

Every harness runs the same files unchanged: `connect.sql`
(`PRAGMA synchronous = FULL`), `scenario.sql` (`immu_init`, a `STRICT`
table, `immu_enable`, an autocommit insert, a two-insert transaction, an
update and a delete in one transaction, a rolled-back insert), the five
checks of `checks.tsv` (each on a fresh connection), then `report.sql`.
`build/wrappers/wrapcheck` (built from the standalone `immu_verify.c` only)
then checks for each output:

- all checks passed;
- `SELECT count(*) FROM immu_audit` = 0;
- the table holds exactly the expected rows;
- `immu_state()` decodes, names `wrappers` and is at the last tx;
- three proofs verify with `immu_verify_sql_entry`:
  - row 1, from tx 0 (trust on first use);
  - row 2's deletion with its last value, from tx 0;
  - row 1 from the trusted state `(2, immu_tx_alh(2))`, so the consistency
    proof is checked too;
- across all outputs, the transaction count and the SHA-256 of all
  `_immu_entries` rows are identical.

The five checks are: duplicate key, `synchronous = NORMAL`, write without
the extension ("no such function: immu_record"), primary-key change, and
tampering with `_immu_entries`. Each must fail with the expected message.

```
$ make wrappers
...
PASS  W1   C static, pinned SQLite, immu_register | sqlite 3.54.1 | tx=4 entries_sha256=7c2e52e742d58ad8 audit_rows=0 checks=5/5 proofs_verified=3/3
PASS  W1b  C static, pinned SQLite, sqlite3_auto_extension | sqlite 3.54.1 | tx=4 entries_sha256=7c2e52e742d58ad8 audit_rows=0 checks=5/5 proofs_verified=3/3
PASS  W2   C static, Apple system libsqlite3, immu_register | sqlite 3.54.0 | tx=4 entries_sha256=7c2e52e742d58ad8 audit_rows=0 checks=5/5 proofs_verified=3/3
PASS  N4   Apple sqlite3_auto_extension is ignored; ledgered writes fail closed | expected failure: SELECT immu_init('x') -> no such function: immu_init
XFAIL W2b  Apple system SQLite, deployment target macOS 15: 'sqlite3_get_clientdata' is only available on macOS 26.0 'sqlite3_set_clientdata' is only available on macOS 26.0 (expected until P3)
PASS  W3   Python 3.13.13 sqlite3, loadable | sqlite 3.53.1 | tx=4 entries_sha256=7c2e52e742d58ad8 audit_rows=0 checks=5/5 proofs_verified=3/3
PASS  N1   macOS /usr/bin/python3 cannot load extensions | expected failure: 'sqlite3.Connection' object has no attribute 'enable_load_extension'
PASS  W4   Node v24.15.0 node:sqlite, loadable | sqlite 3.51.3 | tx=4 entries_sha256=7c2e52e742d58ad8 audit_rows=0 checks=5/5 proofs_verified=3/3
PASS  W5   Bun 1.3.11 bun:sqlite + setCustomSQLite, loadable | sqlite 3.54.1 | tx=4 entries_sha256=7c2e52e742d58ad8 audit_rows=0 checks=5/5 proofs_verified=3/3
PASS  N2   Bun default SQLite (Apple) cannot load extensions | expected failure (SQLite 3.54.0): This build of sqlite3 does not support dynamic extension loading
PASS  W6   Rust rusqlite 0.32.1 (bundled), loadable | sqlite 3.46.0 | tx=4 entries_sha256=7c2e52e742d58ad8 audit_rows=0 checks=5/5 proofs_verified=3/3
PASS  W7   sqlite3 CLI 3.54.1 .load | sqlite 3.54.1 | tx=4 entries_sha256=7c2e52e742d58ad8 audit_rows=0 checks=5/5 proofs_verified=3/3
PASS  N3   macOS /usr/bin/sqlite3 has no .load | expected failure (rc 1): Error: unknown command or invalid arguments:  "load". Enter ".help" for help
PASS  ALL  wrapcheck: 8 outputs verified; tx count and entries identical (entries_sha256 7c2e52e742d58ad8dfaff4815933d997c8a2719eb0352ef4dbe8083d5d65f8be)
wrappers: 13 passed, 0 failed, 1 expected failures, 0 skipped (a skip is not a pass)
```

(The harness label column is shortened here; the full lines and per-wrapper
logs are in `build/wrappers/out/`.) N4's log also has the second assertion:
`expected failure: ledgered write fails closed -> no such function: immu_record`.

| # | Environment | SQLite | Form | Result |
| --- | --- | --- | --- | --- |
| W1 | C, pinned amalgamation, `immu_register` | 3.54.1 | static | pass |
| W1b | C, pinned amalgamation, `sqlite3_auto_extension` | 3.54.1 | static | pass |
| W2 | C, Apple system `libsqlite3` (SDK headers), `immu_register` | 3.54.0 | static | pass (macOS 26+ deployment target, the default here) |
| W2b | the same, compiled for `-mmacosx-version-min=15.0` | 3.54.0 | static | **expected failure, pending P3**: `sqlite3_get_clientdata` / `sqlite3_set_clientdata` are macOS 26+ in Apple's SDK. **Passes since P3**, see "Extension changes" |
| W3 | Python 3.13.13 (uv-managed) `sqlite3`, via `bindings/python` | 3.53.1 | loadable | pass |
| W4 | Node 24.15.0 `node:sqlite`, via `bindings/node` | 3.51.3 | loadable | pass |
| W5 | Bun 1.3.11, `setCustomSQLite` (pinned SQLite as `libsqlite3.dylib`), via `bindings/node` | 3.54.1 | loadable | pass |
| W6 | Rust rusqlite 0.32.1 `bundled,load_extension`, `cargo --offline --locked` | 3.46.0 | loadable | pass |
| W7 | sqlite3 CLI from the pinned amalgamation, with extension loading | 3.54.1 | loadable | pass |
| N1 | macOS `/usr/bin/python3` (3.9.6) | 3.54.0 | n/a | pass (fails clearly: no `enable_load_extension`) |
| N2 | Bun default SQLite (Apple) | 3.54.0 | n/a | pass (fails clearly) |
| N3 | macOS `/usr/bin/sqlite3` | 3.54.0 | n/a | pass (fails clearly: no `.load`) |
| N4 | Apple `sqlite3_auto_extension` | 3.54.0 | static | pass (functions missing; ledgered write fails closed) |

W2 is "Apple system SQLite through the static build": Apple's library is
built with `SQLITE_OMIT_LOAD_EXTENSION`, so the loadable form cannot be used
with it at all (N3 is the CLI side of the same fact).

Sanity check of the checker itself: hand-edited copies of `W1.out` were
rejected: a flipped bit in the state ("proof does not end at the published
state"), changed table content, a failed check and different entries ("differs
from W1.out"). A sweep of single-bit flips over the trusted-state proof found
117 of 1,088 flips still accepted. All of them are in fields the verifier
contract does not use: `sqlEntry.key` (rule 4: the key is rebuilt from the
expectation), the column-name maps ("decoded strictly but not used"), and
`vLen` of entries whose value is not in the message (bytes 272 and 336, value
0x30 after tag 0x18). `vLen` is not part of immudb's entry digest; I inferred
that from the bytes and did not check it in immudb's source. The
trust-on-first-use proof additionally accepts flips in the unchecked source
side of the dual proof, as immudb's client does when it has no state yet.

### `make dist`

```
$ make dist        # runs test-dist first
cd build/dist && COPYFILE_DISABLE=1 tar -cf - immu-sqlite-0.1.0-darwin-arm64 | gzip -n > immu-sqlite-0.1.0-darwin-arm64.tar.gz
-rw-r--r--@ 1 user  staff  289620 Nov 15 20:18 build/dist/immu-sqlite-0.1.0-darwin-arm64.tar.gz
$ tar -tzf build/dist/immu-sqlite-0.1.0-darwin-arm64.tar.gz
immu-sqlite-0.1.0-darwin-arm64/
immu-sqlite-0.1.0-darwin-arm64/immu.dylib
immu-sqlite-0.1.0-darwin-arm64/immu.h
immu-sqlite-0.1.0-darwin-arm64/LICENSE
immu-sqlite-0.1.0-darwin-arm64/immu_verify.c
immu-sqlite-0.1.0-darwin-arm64/sbom.spdx.json
immu-sqlite-0.1.0-darwin-arm64/immu.c
immu-sqlite-0.1.0-darwin-arm64/NOTICE
immu-sqlite-0.1.0-darwin-arm64/README.md
immu-sqlite-0.1.0-darwin-arm64/immu_verify.h
immu-sqlite-0.1.0-darwin-arm64/SHA256SUMS
$ python3 -I -c "import json;d=json.load(open('.../sbom.spdx.json'));print(d['creationInfo'],[p['name'] for p in d['packages']],len(d['files']))"
{'created': '2026-11-15T20:02:18Z', 'creators': ['Tool: tools/amalgamate.py']} ['immu-sqlite', 'micro-ecc', 'SQLite (build-time headers only, not shipped)'] 8
```

The SBOM's creation time is the commit time of `HEAD`, not the wall clock.
The source files are deterministic. The tarball is not byte-reproducible:
BSD tar writes file mtimes.

## Sizes

| Artefact | Size |
| --- | --- |
| `build/dist/immu.c` (amalgamation) | 508,561 bytes, 12,897 lines |
| `build/dist/immu_verify.c` (standalone verifier) | 230,853 bytes, 6,155 lines |
| `build/dist/immu.dylib` (`-O2`, arm64, not stripped of local symbols) | 273,656 bytes (`__TEXT` 229,376) |
| release tarball | 289,620 bytes |

## Findings in src (reported, not fixed: `src/` belongs to other agents)

All six were addressed later the same day; see "Extension changes" below.

1. **Static name clashes between `src/immu_verify.c` and `src/immu.c`:**
   `pb_varint` (`immu_verify.c:553` vs `immu.c:1322`, different signatures)
   and `same_value` (`immu_verify.c:1582` vs `immu.c:847`). In `src/` they are
   separate translation units, so this is harmless there. In one file it is a
   redefinition. The generator renames them in the verifier part
   (`#define pb_varint immu_verify_static_pb_varint` ... `#undef`), detected
   automatically and printed on every run. Suggested hook: rename one side in
   `src/` (for example `pbr_varint` and `same_ivalue` in `immu_verify.c`).
   The renaming then disappears by itself.
2. **`uECC_sign_with_k` exported without prefix** (static builds of `src/`
   and of the amalgamation). Fix: add
   `#define uECC_sign_with_k immu_uECC_sign_with_k` to the list in
   `src/immu_verify.c`, then remove it from `DIST_KNOWN_LEAKS` in the
   Makefile. The loadable build is not affected, because it exports only the
   entry point.
3. **`SQLITE_OMIT_VIRTUALTABLE` build fails under `-Werror`** (F2 from the
   decision review, now with a second function):
   ```
   $ cc -std=c99 -Wall -Wextra -Werror -pedantic -O2 -DSQLITE_OMIT_VIRTUALTABLE -DSQLITE_CORE -I$S -Isrc -c src/immu.c
   src/immu.c:204:13: error: unused function 'cache_clear' [-Werror,-Wunused-function]
   src/immu_index.c:100:12: error: unused function 'idx_key_decode' [-Werror,-Wunused-function]
   ```
4. **`IMMU_VERSION` is not in `src/immu.h`**, and there is no
   `immu_version()` SQL function yet (§6, §7). The generator adds
   `#define IMMU_VERSION "0.1.0"` (from the Makefile's `IMMU_VERSION`) to the
   generated `immu.h` only. Suggested hook: define it in `src/immu.h` under
   `#ifndef IMMU_VERSION`. The generator's insertion then becomes a no-op
   (it is already guarded).
5. **No SQL `immu_verify_*` functions** are registered, although the plan's
   SQL API table lists `immu_verify_sql_entry`, `immu_verify_tx` and
   `immu_verify_latest` as pure functions. Wrappers therefore verify with
   the C verifier (`wrapcheck`). That is what this test does.
6. The plan's floor "SQLite 3.44 for `sqlite3_set_clientdata`" makes Apple
   system SQLite usable only from macOS/iOS 26 (W2b). This is P3, not done.

None of these was found by gcc: no gcc is installed (`cc` is Apple clang).

## Not covered

- **Linux and Windows.** The `immu.so` rule with `tools/immu.map` and the
  Linux branches of the Makefile were never run (no Linux machine or
  sysroot). `immu.dll` has no rule; phase5.md §7 leaves it to CI.
- **Wrappers that need downloads:** better-sqlite3, mattn/go-sqlite3,
  ncruces/go-sqlite3, xerial sqlite-jdbc, Microsoft.Data.Sqlite, Android,
  sqlite-wasm. iOS simulator runs need the Xcode licence accepted.
- **Swift.** Not re-run here; the design review ran it (phase5.md E6), and it
  uses the same C entry point as W2.
- **SQLAlchemy or other pools**, `auto_extension` on non-Apple system
  SQLites, WAL mode in the wrapper scenario (the scenario uses the rollback
  journal), signing (no signer is set; states and proofs are unsigned), and
  `trusted_schema = OFF` under the wrappers.
- **Loading without the file suffix** (`load_extension("./immu")`). The
  harnesses pass the full file name.
- **The loaders' search logic.** `$IMMU_SQLITE_EXT` and the `immu.*` file
  next to the package were not exercised; the harnesses pass the path
  explicitly.
- **`make test` as a whole** was not run end to end in this session. It
  needs the immudb server builds, and other agents were changing `src/` at
  the same time. `make test-dist` ran on its own (above).
- **Reproducible tarball.** Not attempted. The generated sources and the
  SBOM are deterministic.

## Extension changes (P3–P7, §3/§6 adoption API)

Run on 2026-11-15, 21:00–22:00 CET, same machine, offline. Decisions and
reasons: `docs/decisions/phase5.md`, "Implementation notes", "Extension
side". Plan text affected: `docs/plan-changes.md` 34–40.

Commits: `4e467a7` (packaging fixes), `c550012` (extension), `cd88bce`
(wrappers), `852e69c` (`make sanitize`), `c62487e` (registration without
schema reads), `2ea40dd` (loadable build against Apple headers, old-headers
check), and the docs commit `cceb4dd`.

### What changed

| Item | Change | Where tested |
| --- | --- | --- |
| P3 | No `sqlite3_set_clientdata`: the state is the reference-counted user data of every function and module; `immu_set_signer`/`immu_set_clock` find it through `immu__conn` (`DIRECTONLY`) and `sqlite3_bind_pointer`. Floor 3.37.0 (+ JSON functions) checked at registration; `#error` below 3.37 headers; `unixepoch()` replaced | `test_adopt` (registration, floor build), W2b, compile against 3.43.2 headers, API scan |
| P6 | `immu_register` sets `main.synchronous = FULL` explicitly unless `EXTRA`; best effort inside a transaction or on a locked file. `temp_store` left alone (measured below) | `test_adopt` (OFF→FULL, EXTRA kept, WAL keeps FULL, locked file, open transaction), all wrappers run in WAL with an empty `connect.sql` |
| §3 | `DIRECTONLY` on admin and publication functions and `immu_check`; pure functions `INNOCUOUS | DETERMINISTIC`; `immu_record` `INNOCUOUS` | `test_adopt` (19 functions from a trigger and from a view, `trusted_schema = OFF` writes), checks.tsv (view, trigger) |
| §6 | `immu_init` idempotent (1 created / 0 already, other name fails); `immu_enable` before `immu_init` names the fix; fix in every rejection; `immu_version()`; `IMMU_VERSION` in `immu.h` | `test_adopt`, `test_ledger`, `test_enable`, scenario.sql repeats both calls |
| P5 | Publication refuses a missing table, missing generated trigger or column drift, with the fix; recomputed when the schema cookie or catalog version changes | `test_adopt` (dropped trigger, `ADD COLUMN`, `RENAME COLUMN`, recreate-and-rename, `DROP TABLE`, change by another connection; each fix then works) |
| `immu_check` | Table-valued, problems only, `check, status, table_name, detail, fix` | `test_adopt` (not initialised, synchronous, recursive_triggers, backfill, host trigger, pinned key without signer, frozen, structure), report.sql (`check_rows=0` in every wrapper) |
| P4 | `immu_state('unsigned')`, `immu_state_digest(state [, 'payload'])`, `immu_attach_signature(state, sig, pub)` (DER or raw r‖s; checked against this file's state and the pinned key) | `test_adopt` (digest = C digest, sha256(payload) = digest, raw r‖s, wrong signature, other key, forged state, signed state, write transaction), W4 signs with `node:crypto` under a pinned key; checks.tsv wrong signature |
| SQL verify | `immu_verify_sql_entry`, `immu_verify_tx`, `immu_verify_latest`, `immu_verify_error`; JSON expectation | `test_adopt` (live, deleted, chained, wrong value / table / tx, wrong trusted Alh, signed and unsigned, latest present / absent / wrong, malformed expectations), every wrapper verifies its three proofs in SQL |
| P7 | 8 key columns (immudb `MaxNumberOfColumnsInIndex`, `engine.go:136`, enforced via `stmt.go:856`) with count and fix in the message | `test_adopt` (8 accepted, 9 rejected) |
| Fixes | `pbr_varint`/`same_ivalue`, generator fails on clashes; `uECC_sign_with_k` prefixed, no known leaks; `SQLITE_OMIT_VIRTUALTABLE` builds and its row statement no longer blocks `sqlite3_close` | `make dist-symbols`, `test-dist` (`test_ledger_novtab`) |

### Evidence

**3.37 without 3.37 sources.** No SQLite older than 3.43.2 is on this
machine and nothing was downloaded, so the extension has not run on 3.37.
What was checked instead:

```
$ grep -m1 "define SQLITE_VERSION " /Library/Developer/CommandLineTools/SDKs/MacOSX15.4.sdk/usr/include/sqlite3.h
#define SQLITE_VERSION        "3.43.2"
$ cc -std=c99 -pedantic -Wall -Wextra -Werror -O1 -isysroot MacOSX15.4.sdk -DSQLITE_CORE -c build/dist/immu.c
(ok)
$ # sqlite3_* functions called in src/ vs the sqlite3_api members sqlite3ext.h (3.54.1) marks "3.38.0 and later"
API members marked 3.38.0 and later in sqlite3ext.h: 23; sqlite3_* functions called in src/: 78; intersection: []
$ grep -nE "unixepoch|clientdata" src/immu.c src/immu_index.c src/immu_inspect.c
src/immu.c:4504:   Per-connection state without sqlite3_set_clientdata (P3, decisions phase5.md
```

Before the switch to designated initializers the 3.43.2 compile failed
("excess elements in struct initializer" in the three `sqlite3_module`
tables: `xIntegrity` arrived in 3.44). The internal SQL uses
`pragma_table_list` and `STRICT` (3.37), `RETURNING` (3.35), window
functions (3.25) and the JSON functions; `tests/wrappers/report.sql` uses an
aggregate `ORDER BY` (3.44), which only the test harness needs.

**SQLite floor refusal** (`make adopt`, second binary built with
`-DIMMU_SQLITE_MIN=99000000`):

```
test_adopt (SQLite floor 99000000): 5 checks, 0 failures
```

It checks `immu_register` → `SQLITE_ERROR`, `sqlite3_immu_init` →
"immu: needs SQLite 99.0.0 or later (STRICT tables); this is SQLite 3.54.1",
no functions registered, and `immu_set_signer` → `SQLITE_MISUSE`.

**Apple WAL and `synchronous`** (system SQLite, scratch program linking
`-lsqlite3`):

```
SQLite 3.54.0, unset: synchronous before 2, after switching to WAL 1
SQLite 3.54.0, explicit FULL (as immu_register does): synchronous before 2, after switching to WAL 2
```

**Registration on a locked file.** The first full `make test` failed in
`ship-e2e` with "immu_register: SQL logic error"; reproduced with a writer
holding `BEGIN EXCLUSIVE` (before the fix):

```
writer exclusive 0
register while locked 1 (SQL logic error): database is locked
```

after `c62487e`:

```
register while locked 0 (not an error): database is locked
register after unlock 0: not an error
```

(`sqlite3_errmsg` still shows the lock from the skipped `PRAGMA`; the
return code is what counts.)

**`temp_store` decision (P6).** `build/bench_sqlite`, engines
`sqlite-wal, immu-sqlite-wal, immu-sqlite-idx-wal`, workloads
`insert_single, insert_batch` (`-n1 300`, 100 transactions × 100 rows),
5 repetitions interleaved per setting, median ms per transaction. "spill
1 MiB" is the same driver linked against a SQLite object compiled with
`-DSQLITE_STMTJRNL_SPILL=1048576` (scratch build, not in the tree). Raw
JSON lines: `build/p5-tempstore/`.

| Engine, workload | fullfsync | default | `temp_store = MEMORY` | spill 1 MiB |
| --- | --- | --- | --- | --- |
| immu-sqlite-wal, `insert_batch` | off | 0.582 | 0.611 | 0.574 |
| immu-sqlite-idx-wal, `insert_batch` | off | 4.648 | 2.913 | 2.817 |
| immu-sqlite-wal, `insert_batch` | on | 6.354 | 6.507 | 6.380 |
| immu-sqlite-idx-wal, `insert_batch` | on | 13.456 | 10.466 | 10.402 |
| immu-sqlite-idx-wal, `insert_single` | off / on | 0.094 / 5.046 | 0.090 / 5.026 | n/a |
| sqlite-wal, `insert_batch` | off / on | 0.077 / 4.469 | 0.070 / 4.547 | n/a |

A second default run of the index case (interleaved with the spill runs)
gave 4.223 / 12.456 ms. Decision: neither is set by the extension
(implementation note 5); the README gives both with these numbers.

**`make test`** (final run, after all commits except the docs; full log
`build/make-test.log`):

```
$ make test; echo "EXIT $?"
test_hash (sha256 armv8-sha2): 664 checks, 0 failures
test_hash (sha256 portable): 664 checks, 0 failures
test_ledger: 3051 checks, 0 failures
test_ledger: 3032 checks, 0 failures          # IMMU_STMT_CACHE=2
immudb-verify: 19757 checks, 0 failures       # proofs through immudb's own verifier
test_verify: 119238 checks, 0 failures
test_sql: 232 checks, 0 failures
test_enable: 106 checks, 0 failures
test_inspect: 267 checks, 0 failures
test_transport: 33 checks, 0 failures
test_adopt: 349 checks, 0 failures
test_adopt (SQLite floor 99000000): 5 checks, 0 failures
test_index: 12374 checks, 0 failures
ok   immu-sqlite/ship/shipper, ship/wire, tests/ship-conformance; TestE2E ok (23.959s)
vectors-check: deterministic and matching tests/vectors
gate a / b / bmeta / idx / idx (request metadata): all steps passed
gate C: 69 passed, 0 failed; gate D: hooks 85 / dataversion 83 passed, 0 failed; gate E: 31 ok, 0 DIFF
check_symbols: ok (47 exported symbols, all prefixed except the known list)   # the list is empty now
old-headers: build/dist/immu.c compiles (static and loadable) against #define SQLITE_VERSION        "3.43.2"
test_ledger: 3028 checks, 0 failures          # test-dist, -DSQLITE_OMIT_VIRTUALTABLE
test-dist: the generated build/dist/ files pass the suites above
EXIT 0
real 2:22
```

**`ship-e2e` is flaky, before and after these changes.** Two earlier full
runs failed in `ship-e2e`: one with "COMMIT: disk I/O error" in all three
writer goroutines (seen once, not reproduced in 13 later runs, cause
unknown), and one with "replica did not reach tx 3701 in 2m0s (at 3381)" in
the racing-shippers step. The second also happens on the code before this
work: `make ship-e2e` 8 times on commit `64e4ed3` (a git worktree, same
immudb binary) failed once that way; on the current code 1 of 9 standalone
runs. Not investigated further here; analysed later as a back-off livelock
between the racing shippers and **fixed** on 2026-11-15
(`docs/phase3-results.md`, "Known issues": 16 of 16 runs pass after the
fix). (A third failure,
"immu_register: SQL logic error", was caused by this work and is fixed by
`c62487e`, see above.)

**`make wrappers`** (all rows; `build/wrappers.log`):

```
PASS  W1   C static, pinned SQLite, immu_register | sqlite 3.54.1 | tx=4 entries_sha256=7c2e52e742d58ad8 audit_rows=0 checks=9/9 proofs_verified=3/3 sql_verify=4/4
PASS  W1b  C static, pinned SQLite, sqlite3_auto_extension | sqlite 3.54.1 | ... checks=9/9 proofs_verified=3/3 sql_verify=4/4
PASS  W2   C static, Apple system libsqlite3, immu_register | sqlite 3.54.0 | ... checks=9/9 proofs_verified=3/3 sql_verify=4/4
PASS  N4   Apple sqlite3_auto_extension is ignored; ledgered writes fail closed | expected failure: SELECT immu_init('x') -> no such function: immu_init
PASS  W2b  C static, Apple system libsqlite3, deployment target macOS 15 | sqlite 3.54.0 | ... checks=9/9 proofs_verified=3/3 sql_verify=4/4
PASS  W3   Python 3.13.13 sqlite3, loadable | sqlite 3.53.1 | ... checks=9/9 proofs_verified=3/3 sql_verify=4/4
PASS  N1   macOS /usr/bin/python3 cannot load extensions | expected failure: 'sqlite3.Connection' object has no attribute 'enable_load_extension'
PASS  W4   Node v24.15.0 node:sqlite, loadable | sqlite 3.51.3 | ... checks=14/14 proofs_verified=3/3 sql_verify=4/4 signed_by_wrapper=ok
PASS  W5   Bun 1.3.11 bun:sqlite + setCustomSQLite, loadable | sqlite 3.54.1 | ... checks=9/9 proofs_verified=3/3 sql_verify=4/4
PASS  N2   Bun default SQLite (Apple) cannot load extensions | expected failure (SQLite 3.54.0): This build of sqlite3 does not support dynamic extension loading
PASS  W6   Rust rusqlite 0.32.1 (bundled), loadable | sqlite 3.46.0 | ... checks=9/9 proofs_verified=3/3 sql_verify=4/4
PASS  W7   sqlite3 CLI 3.54.1 .load | sqlite 3.54.1 | ... checks=9/9 proofs_verified=3/3 sql_verify=4/4
PASS  N3   macOS /usr/bin/sqlite3 has no .load | expected failure (rc 1): Error: unknown command or invalid arguments:  "load". ...
PASS  ALL  wrapcheck: 9 outputs verified; tx count and entries identical (entries_sha256 7c2e52e742d58ad8dfaff4815933d997c8a2719eb0352ef4dbe8083d5d65f8be)
wrappers: 14 passed, 0 failed, 0 skipped (a skip is not a pass)
```

The entries hash is the same as before the changes: the repeated
`immu_init`/`immu_enable` calls and the switch to WAL wrote nothing extra.
The nine checks per wrapper are the five earlier ones plus:
`DIRECTONLY` from a view and from a trigger ("unsafe use of immu_state()",
"unsafe use of immu_enable()"), a wrong signature in
`immu_attach_signature` ("does not verify") and `immu_init` with another
name. W4 adds five signing checks with `node:crypto` against a pinned key:
`immu_state()` refused without a signer, DER and raw r‖s signatures
attached, a flipped signature and another key refused; `wrapcheck` then
verifies the signed state with the C verifier. Every wrapper reports
`synchronous=2` in WAL mode with an empty `connect.sql`, and
`check_rows=0`.

**`make test_adopt` sections** (`make adopt`):

```
registration (P3, P6): ok
idempotent setup, DIRECTONLY: ok
structure check (P5): ok
immu_check: ok
limits and messages (P7): ok
signing from SQL (P4): ok
SQL verify functions, immu_version: ok
test_adopt: 349 checks, 0 failures
test_adopt (SQLite floor 99000000): 5 checks, 0 failures
```

**`make sanitize`** (ASan + UBSan, `-fno-sanitize-recover=undefined`; leak
detection off, not supported here):

```
test_ledger: 3051 checks, 0 failures
test_sql: 232 checks, 0 failures
test_enable: 106 checks, 0 failures
test_inspect: 267 checks, 0 failures
test_transport: 33 checks, 0 failures
test_adopt: 349 checks, 0 failures
test_index: 12374 checks, 0 failures
test_proofs: 37 transactions, ... 0 local failures
sanitize: ASan+UBSan clean
```

### Not covered

- A real SQLite 3.37–3.42 (none offline). The JSON check on 3.37 relies on
  `SQLITE_ENABLE_JSON1` showing in the compile options; a 3.37 with JSON1
  loaded some other way would be refused.
- Running on macOS 15 itself: W2b is built for a macOS 15 deployment target
  and run on macOS 26.
- Signed proofs from wrappers with a pinned key: `immu_verifiable_*` still
  need the C signer (only states can be signed from SQL).
- `immu_check`'s host-trigger rule is a text heuristic (tested on the
  `updated_at` pattern and its `UPDATE OF` fix only).
- Memory leaks (LSan unavailable); reference counting of the state is
  exercised by every test's `sqlite3_close`, not measured.
- The full benchmark (left to the benchmark agent); only the `temp_store`
  subset above was run. The P5 check adds one cached statement per
  publication call; not timed.
- Linux, Windows, the downloads-only wrappers: unchanged from above.

## Benchmark

Full numbers and commands: `docs/bench-results.md`, section "Phase 5:
packaging, adoption API, wrappers". Run on 2026-11-15 on `dbad66d`, after
a green `make test` (exit 0, 3:16, `build/p5-make-test.log`). The runs were
`bench/run.sh build/bench-p5 3 -reads 200000` (main),
`bench/p5/run.sh build/bench-p5x 5` (Phase 5 driver `bench/p5/p5bench.c`)
and an interleaved A/B against the Phase 4b code (`build/p5-ab/`).

Headline (WAL, durable, index off; p50):

| | immu-sqlite | vs SQLite | vs immudb-embedded |
| --- | ---: | ---: | ---: |
| `insert_single` | 4.37 ms, 209/s | 0.94× throughput | 4.2× |
| `insert_batch` (100 rows) | 6.20 ms, 15,608 rows/s | 0.72× | 3.6× |
| `update_single` | 4.31 ms, 212/s | 0.95× | 4.2× |
| `read_point` | 1,256,408/s | 1.01× | 10.7× |
| `state` (signed) | 8 µs, 118,308/s | – | 1.8× |
| `prove_row` | 0.138 ms | – | 0.37× (server: 1.14×) |
| `verify_row` | 0.389 ms | – | 0.12× |

- P3/P5/P6 regressions: none on writes or verification. `immu_state()` is
  about 1 µs slower per call (7.2 → 8.2 µs, every repetition), consistent
  with the per-call structure-check statement. `audit` is +1.5% to +3.4%.
- Loadable vs static: no difference once loaded. Loading costs 0.12 ms per
  connection. Amalgamation vs `src/`: no difference.
- Connection per request (open, register, `immu_check`, publication,
  close): 0.45 ms static and 0.61 ms loadable, against 0.32 ms for plain
  SQLite (open, read, close). Registration itself costs no more than
  SQLite's schema load.
- SQL `immu_verify_sql_entry` costs +7% over C (0.416 vs 0.390 ms).
- The first publication after a schema change costs about 0.1 ms once per
  connection.

