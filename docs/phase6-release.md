<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Phase 6: release readiness (DRAFT, awaiting the owner)

Status: draft written 2026-11-16 by the planning agent (Opus). Nothing here
has run. The owner approves, edits or strikes items before any runner agent
starts. Adding Phase 6 to the plan's build-phase table is proposal 43 in
`docs/plan-changes.md`.

Goal: evidence, not opinion, that v1 is ready for production use. Two
questions, each with its own exit test:

1. **Usable in real projects under sustained heavy use**: the soak and
   real-app tracks, designed in `docs/phase6-soak.md` (S-items below).
2. **Functionally ready**: every item in this checklist (R-items) passes,
   or the owner explicitly accepts it as a known limitation in the release
   notes.

Results go to `docs/phase6-results.md` (one section per item: command,
exit code, output excerpt, verdict, not covered). Benchmarks go to
`docs/bench-results.md` as usual.

## Rules for every item

- An item passes only on its stated command and criterion. A runner agent
  records output; it never decides pass or fail. The planning agent judges,
  and re-runs at least one item in five itself before signing off.
- A failing item stops that item. No workaround, no weakened criterion: a
  bug goes to an issue list in `docs/phase6-results.md` for a fix agent (not
  a runner), and a criterion that turns out wrong becomes a plan-change.
- Runner agents do not edit `src/`, `ship/`, `docs/plan.md` or any existing
  test. They may add new harness code only under `bench/soak/`,
  `tests/fuzz/`, `tests/tamper/` and `examples/ports/`.
- "Owner" marks items that need a decision, a download, an account or money
  (see `docs/decisions/README.md`, "Needs the owner").

## R1. Builds and the whole suite on every supported platform

| # | Item | Command | Pass | Needs |
| --- | --- | --- | --- | --- |
| R1.1 | `make test` end to end on a clean clone (never done; phase5-results "Not covered") | `git clone . /tmp/x && cd /tmp/x && make immudb && make test` | exit 0, log kept | – |
| R1.2 | Linux x86_64 and arm64: build, `make test`, `make sanitize`, `make test-dist`, `make dist-symbols` | CI job per arch | exit 0 on both | Owner: CI provider |
| R1.3 | Windows x64: `immu.dll` rule (does not exist yet), unit suites, verifier | CI job | exit 0 | Owner: CI; fix agent writes the rule |
| R1.4 | x86_64 SHA-256 path (no SHA-NI; portable C) against vectors | part of R1.2 | vectors match | – |
| R1.5 | Leak check with LSan on Linux over every `SAN_TESTS` suite | `make sanitize` on Linux with `ASAN_OPTIONS=detect_leaks=1` | zero leaks reported | R1.2 |
| R1.6 | Valgrind memcheck on the C suites (independent of ASan) | `valgrind --error-exitcode=1 build/test_*` on Linux | exit 0 | R1.2 |
| R1.7 | Reproducible tarball: two `make dist` runs on different checkouts give identical bytes | `make dist` twice, `cmp` | identical | – |

## R2. SQLite versions and wrappers

| # | Item | Command | Pass | Needs |
| --- | --- | --- | --- | --- |
| R2.1 | Real SQLite 3.37.0, 3.38.5, 3.42.0, 3.45.x, 3.54.1: registration, `make test`'s C suites linked against each | matrix job, one SQLite amalgamation per cell | all green; 3.37 without JSON1 refused with the documented message | Owner: downloads |
| R2.2 | Download-only wrappers: better-sqlite3, mattn/go-sqlite3, ncruces/go-sqlite3, sqlite-jdbc, Microsoft.Data.Sqlite, Android | `make wrappers` extended with each | W-scenario and N1–N4 as in Phase 5 | Owner: downloads |
| R2.3 | iOS simulator and Swift re-run | wrapper scenario on simulator | as R2.2 | Owner: Xcode licence |
| R2.4 | Loader search logic: `$IMMU_SQLITE_EXT`, file next to package, load without suffix | new wrapper cases | each path loads; a wrong path fails clearly | – |
| R2.5 | Connection pools: SQLAlchemy pool, Node pool, Go `database/sql` with 16 connections, WAL mode | new wrapper scenario | every pooled connection has the extension and `synchronous=FULL`; a connection without it cannot write ledgered tables | – |
| R2.6 | `trusted_schema = OFF` under every wrapper | wrapper scenario with the pragma | writes and publication work | – |

## R3. Correctness under adversity

| # | Item | Command | Pass |
| --- | --- | --- | --- |
| R3.1 | Fuzz the protobuf decoders and the verifier (`immu_verify_sql_entry`, `_tx`, `_latest`, `immu_json`) with libFuzzer + ASan/UBSan, seeds from `tests/vectors/` | `make fuzz FUZZ_TIME=4h` per target (new) | no crash, no sanitizer report, no accepted mutated proof that changes key, value or state |
| R3.2 | SQL-level differential fuzz: random schemas in the supported subset and random DML/savepoint/rollback scripts against plain SQLite | `tests/fuzz/sqlfuzz` (new), 1 M scripts | user-visible results equal plain SQLite; `immu_audit` empty; every committed tx verifies with the immudb Go verifier |
| R3.3 | `immu_enable` subset fuzz: random `CREATE TABLE` statements | same harness | every table is either accepted and round-trips through immudb, or rejected with a reason; nothing accepted that immudb reads differently |
| R3.4 | Crash consistency: `kill -9` at random points during writes, plus SQLite's VFS fault injection (I/O errors, short writes, `SQLITE_FULL`) | `tests/fuzz/crash` (new), 10,000 cycles | after reopen: `immu_audit` empty, head equals the last commit the writer saw acknowledged or the one before, no published state lost |
| R3.5 | Power-loss simulation: a VFS that drops unsynced writes at a random point | same harness, 10,000 cycles | as R3.4 with `synchronous=FULL` |
| R3.6 | Disk full and read-only file during write and during publication | scripted cases | clean error, no partial ledger, publication still correct after space returns |
| R3.7 | Concurrency: 16 writer connections, 8 publishers, 1 shipper, for 1 hour | soak profile `mixed-16` (phase6-soak.md) | no `SQLITE_CORRUPT`, no contract violation found by the oracle |

## R4. Tamper detection (the product's promise)

One case per row of the plan's threat model, plus combinations. A runner
writes each attack as a script under `tests/tamper/`; the planning agent
reviews that the attack does what its name says before the result counts.

| # | Attack | Pass |
| --- | --- | --- |
| R4.1 | Edit a live row by file edit; by dropping a trigger and updating | `immu_audit` reports it; publication refuses where the plan says it does |
| R4.2 | Insert or delete a row behind the ledger | `immu_audit` row/entry mismatch |
| R4.3 | Alter an entry value, `hvalue`, tx header field, tree node (each separately, 1 byte) | `immu_audit` digest/`Eh`/`Alh`/node mismatch |
| R4.4 | Consistent rewrite of data, entries and tree from tx N on | dual proof fails against a state held from before N; immudb replica refuses |
| R4.5 | Roll the file back to an older copy; truncate the last k tx | shipper freezes the file; verifier with a newer trusted state rejects |
| R4.6 | Fork: two copies diverge, shown to two verifiers | state comparison for the same tx id detects it |
| R4.7 | Schema change behind the ledger | `immu_audit` and publication refusal |
| R4.8 | Hostile database file: triggers or views calling admin/publication functions | refused (`DIRECTONLY`) |
| R4.9 | Forged proof messages: wrong table id, `M.` key swap, extra/unknown fields, non-strict DER | verifier rejects each |

Pass for R4 as a whole: 100% of attacks detected by the mechanism the plan
names. Any undetected attack is a release blocker.

## R5. immudb compatibility at scale

| # | Item | Pass |
| --- | --- | --- |
| R5.1 | Soak run's final file: every tx replicated to the pinned immudb server, its `CurrentState` equals `immu_head()` | equal |
| R5.2 | 10,000 random rows from the soak file verified with immudb's own Go `VerifyRow` against the replica and against the file's proofs | all verify |
| R5.3 | Promote the replica after the soak, write through immudb SQL, read back | works |
| R5.4 | Limits: 1,024 entries/tx, 4,096-byte values, 1,024-byte keys, exactly at and one over | at-limit accepted by both sides, over-limit fails at write time |

## R6. Security review

| # | Item | Pass |
| --- | --- | --- |
| R6.1 | Independent review (planning agent, not the authors) of `immu_verify.c`, `immu_p256.c`, the protobuf codec and `immu-ship`'s TLS and password handling | findings list; every high finding fixed or accepted by the owner |
| R6.2 | Static analysis: clang `--analyze`, `-Wall -Wextra -Wconversion` clean, `gosec` and `govulncheck` on `ship/` | zero new findings, or each one justified |
| R6.3 | Signing end to end from a wrapper with a pinned key (phase5 "Not covered") | signed state and proofs verify with the pinned key; unsigned publication refused |

## R7. Release hygiene

| # | Item | Pass |
| --- | --- | --- |
| R7.1 | API/ABI freeze: list of exported symbols and SQL functions recorded; `make dist-symbols` compares against it | no unlisted exports |
| R7.2 | On-disk format version recorded in `_immu_meta`; a file from a future format is refused with a message | test passes |
| R7.3 | Upgrade path: a file written by every earlier commit tagged in this phase opens and audits clean | clean |
| R7.4 | Docs: a newcomer agent (Haiku, no context) follows only the README to load the extension, enable a table, get a proof and verify it, in Python and Node | succeeds without reading `src/`; every snag recorded |
| R7.5 | Licence: SPDX header in every file, NOTICE lists micro-ecc, no immudb code in `src/` or `ship/` (`ship/go.mod` has no codenotary module) | script check passes |

## S. Real-project and sustained-load items

Defined in `docs/phase6-soak.md`; listed here so the exit test is in one
place.

| # | Item | Pass |
| --- | --- | --- |
| S1 | 24-hour soak, profile `oltp` | all soak criteria |
| S2 | 7-day soak, profiles `oltp` and `mixed-16`, with crashes and shipper | all soak criteria |
| S3 | Three real open-source apps ported (different languages/ORMs) | each app's own test suite passes with ledgered tables; friction log reviewed |
| S4 | Long-term benchmark recorded in `docs/bench-results.md` | drift within thresholds |

## Exit test for Phase 6

All R- and S-items pass, or the owner has accepted each exception by name in
`docs/phase6-results.md`. Then `IMMU_VERSION` moves from 0.1.0 to 1.0.0-rc1.

## Who does what

| Role | Model | Does | Does not |
| --- | --- | --- | --- |
| Planner | Opus | Writes and amends this checklist and the soak design, sets thresholds, reviews attack scripts, judges evidence, re-runs a sample, writes plan-change proposals | Run long jobs |
| Runner | Haiku (`.claude/agents/release-runner.md`) | Runs one item's command, saves raw output, writes the results section with verdict left blank | Edit src, judge, retry with changed flags |
| Soak watcher | Haiku (`.claude/agents/soak-watcher.md`) | Starts soak runs, checks metrics every few hours, raises an alert on a threshold | Stop or restart a run on its own |
| Harness builder | Haiku (`.claude/agents/harness-builder.md`) | Writes new harness code (fuzzers, tamper scripts, soak driver) to a spec the planner wrote | Touch the extension |
| App porter | Haiku (`.claude/agents/app-porter.md`) | Ports one real app, keeps a friction log | Change immu-sqlite to make the port work |
| Fix agent | Opus or the owner | Fixes bugs found, with a test first | Change a criterion |
