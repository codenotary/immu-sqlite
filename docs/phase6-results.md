<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Phase 6 results

Evidence per item of `docs/phase6-release.md`. Runner sections are written by Haiku runner agents; verdicts by the planner.

## R1.1: make test end to end on a clean clone

- Item: R1.1
- Date and time: 2026-11-16 12:04:00 CET (run started 2026-11-16 12:01 CET)
- Commit (git rev-parse HEAD of the clone): 6cf403f29885d2f5a52559a6dfb56cae65d47a4d
- Machine: Darwin (Mac Studio, Apple M4 Max) 27.2.0 Darwin Kernel Version 27.2.0: Wed Oct 14 23:44:56 PDT 2026; root:xnu-13432.41.4~25/RELEASE_ARM64_T6041 arm64
- Command (run from repo root):
  `mkdir -p build/phase6/R1.1 && rm -rf build/phase6/R1.1/clone && git clone -q . build/phase6/R1.1/clone && cd build/phase6/R1.1/clone && git rev-parse HEAD && (time sh -c 'make immudb && make test') > ../output.log 2>&1; echo "exit=$?" >> ../output.log`
- Exit code: 0 (`exit=0` at the end of `build/phase6/R1.1/output.log`)
- Wall time: 2:42.12 total (116.0 s user, 20.6 s system, 84% CPU)
- Log: `build/phase6/R1.1/output.log` (1265 lines; the clone is `build/phase6/R1.1/clone`)
- Targets: `make immudb` then `make test`, whose prerequisite list in the Makefile is: unit p256 ledger ledger-smallcache proofs verify sql enable inspect transport adopt index ship-unit ship-conformance ship-e2e vectors-check replicate-check gate-a gate-b gate-idx gate-c gate-d gate-e bench-smoke, plus test-dist. Confirmed in the log: test_hash, test_p256 (both limb sizes), test_ledger, test_ledger_smallcache, test_proofs, immudb-verify, test_verify, test_sql, test_enable, test_inspect, test_transport, test_adopt (both SQLite builds), test_index, ship-unit (go vet and go test), ship-conformance, ship-e2e (TestE2E, PASS), spike vectors generation, and test-dist. Not confirmed by name in the log (runner): gate-a to gate-e, gate-idx, bench-smoke, replicate-check. Planner check: all are in the log — replicate-check gates a/b/idx byte-identical (lines 229–276), gate a, b, bmeta, idx and idx with request metadata "all steps passed" (347–666), gate C "69 passed, 0 failed" (764), gate D `build/test_boundary` 154 ok lines, no failure line (767–990), gate E "31 ok, 0 DIFF, 32 OBS" (1110), bench-smoke report written (1114–1153), check_symbols ok. The 25 "Error near line" lines are the expected refusals printed by the gate E and negative SQL scripts, each followed by an `ok` line.
- Verdict: **PASS** (planner, Opus, 2026-11-16). `make test` lists every suite as a prerequisite, so exit 0 means each ran and succeeded; the log confirms each one by its own summary line. Network was used only by the command itself (immudb clone, SQLite download). Closes the phase5-results "`make test` as a whole was not run end to end" gap for macOS arm64 only.

Lines with error, fail, leak or mismatch (the grep matches are expected-failure tests, which print "Error near line" for rejected statements; no `make: ***` line):
```
43:part 3: boundary and failure cases: ok
50:part 3: boundary and failure cases: ok
55:test_proofs: 37 transactions, 1406 vtx, 56 sql entries written to build/proofs/proofs.json; 0 local failures
674: C1 publication fails inside a write transaction on the same connection
684: C3 publication fails when PRAGMA synchronous is below FULL
699:  ok   [delete] autocommit multi-row insert fails on 2nd row: UNIQUE constraint failed: t.v
700:  ok   [delete] after failed autocommit statement: state "1:a|2:c|3:e|4:f" (want "1:a|2:c|3:e|4:f")
701:  ok   [delete] multi-row insert fails inside BEGIN: UNIQUE constraint failed: t.v
702:  ok   [delete] failed statement undone, next change recreates tx row: state "1:a|2:c|3:e|4:f|5:o" (want "1:a|2:c|3:e|4:f|5:o")
718: C1 publication fails inside a write transaction on the same connection
731: C3 publication fails when PRAGMA synchronous is below FULL
746:  ok   [wal] autocommit multi-row insert fails on 2nd row: UNIQUE constraint failed: t.v
747:  ok   [wal] after failed autocommit statement: state "1:a|2:c|3:e|4:f" (want "1:a|2:c|3:e|4:f")
748:  ok   [wal] multi-row insert fails inside BEGIN: UNIQUE constraint failed: t.v
749:  ok   [wal] failed statement undone, next change recreates tx row: state "1:a|2:c|3:e|4:f|5:o" (want "1:a|2:c|3:e|4:f|5:o")
764:gate C: 69 passed, 0 failed
779:  ok   [hooks/delete] between transactions: next write detects it and fails: immu: commit or rollback hook was replaced; ledgered writes fail until this transaction ends (use immu_chain_commit_hook)
783:  ok   [hooks/delete] commit happened unseen: next write in the next tx fails: immu: commit or rollback hook was replaced; ledgered writes fail until this transaction ends (use immu_chain_commit_hook)
784:  ok   [hooks/delete] connection stays poisoned until the transaction ends: immu: commit or rollback hook was replaced; ledgered writes fail until this transaction ends (use immu_chain_commit_hook)
790:  ok   [hooks/delete] host hook vetoes the commit: constraint failed
801:  ok   [hooks/delete] transaction was rolled back by the statement (UNIQUE constraint failed: t.v)
841:  ok   [hooks/wal] between transactions: next write detects it and fails: immu: commit or rollback hook was replaced; ledgered writes fail until this transaction ends (use immu_chain_commit_hook)
845:  ok   [hooks/wal] commit happened unseen: next write in the next tx fails: immu: commit or rollback hook was replaced; ledgered writes fail until this transaction ends (use immu_chain_commit_hook)
846:  ok   [hooks/wal] connection stays poisoned until the transaction ends: immu: commit or rollback hook was replaced; ledgered writes fail until this transaction ends (use immu_chain_commit_hook)
852:  ok   [hooks/wal] host hook vetoes the commit: constraint failed
860:  ok   [hooks/wal] transaction was rolled back by the statement (UNIQUE constraint failed: t.v)
910:  ok   [dataversion/delete] host hook vetoes the commit: constraint failed
921:  ok   [dataversion/delete] transaction was rolled back by the statement (UNIQUE constraint failed: t.v)
971:  ok   [dataversion/wal] host hook vetoes the commit: constraint failed
979:  ok   [dataversion/wal] transaction was rolled back by the statement (UNIQUE constraint failed: t.v)
1010:hooks (original plan):        85 passed, 0 failed
1011:dataversion (current plan):   83 passed, 0 failed
1099:ok  |E3.f DROP COLUMN of the primary key fails; ROLLBACK restores the triggers|columns=id,customer,total|triggers=3
1200:part 3: boundary and failure cases: ok
1220:part 3: boundary and failure cases: ok
1225:part 3: boundary and failure cases: ok
1238:test_proofs: 37 transactions, 1406 vtx, 56 sql entries written to build/dist-test/run/proofs/proofs.json; 0 local failures
25 lines match "Error near" (expected rejections in the negative tests)
```

Last 40 lines of output:
```
test_ledger: 3028 checks, 0 failures
build/dist-test/test_index build/dist-test/run/index
SQLite 3.54.1
part 1: 9 SMT cases, 20 invalid proofs, 39446 proof byte flips rejected
part 2: metadata form: done
part 3: immudb's script with the index on: entries identical
  A latest present: 3123 byte flips, 70 still verify with the same answer (ignored column-name map fields), 0 wrong
  A latest deleted: 3367 byte flips, 73 still verify with the same answer (ignored column-name map fields), 0 wrong
  C latest claim: 2829 byte flips, 70 still verify with the same answer (ignored column-name map fields), 0 wrong
part 4/5: ledgers with the index from init, enabled later, and claims: done
test_index: 12374 checks, 0 failures
build/dist-test/test_proofs build/dist-test/run/proofs build/dist-test/run/proofs/proofs.json
test_proofs: 37 transactions, 1406 vtx, 56 sql entries written to build/dist-test/run/proofs/proofs.json; 0 local failures
cd tests/immudb-verify && GOPROXY=off go run . ../../build/dist-test/run/proofs/proofs.json
signed mode: states and proofs must verify under the given P-256 key
canonical:    1499 checks, 0 failures
states:         37 checks, 0 failures
vtx:          1406 checks, 0 failures
vtx-negative: 14910 checks, 0 failures
sql:            56 checks, 0 failures
sql-negative:  494 checks, 0 failures
claims:          6 checks, 0 failures
claims-negative: 1349 checks, 0 failures
immudb-verify: 19757 checks, 0 failures
python3 -I tests/gen_proof_vectors.py build/dist-test/proof_vectors.h tests/vectors build/dist-test/run/proofs/proofs.json
build/dist-test/proof_vectors.h: 1688 messages, 77439 flips, 612 structural, 2343787 bytes
cc -std=c99 -pedantic -O2 -g -Wall -Wextra -Werror -Ibuild/dist -Ibuild/dist-test build/dist/immu_verify.c tests/test_verify.c -o build/dist-test/test_verify
build/dist-test/test_verify
as given: 1688 messages (set 0 immudb, 1 producer, 2 synthetic), ok
chain: transactions 1..37 in the client's order, and jumps, ok
message tampers: 74742 byte flips, 2069 flips of ignored fields (must pass), 13501 truncation/append, 612 structural, ok
expectation tampers: 14125 runs, ok
targeted: 763 with trusted newer than the entry, 67 with trusted equal to target, wrong function, NULL arguments, ok
random mutations: 10000 runs, 21 still verify (ignored fields), no wrong state, ok
immudb vectors: sql_orders_1_since_1 sql_orders_3_since_5 sql_orders_neg5_since_last vtx_3_since_1 vtx_14_since_2 vtx_13_since_13
synthetic single-entry cases: row ok; row trailing byte; row column repeated; row count above columns; row INTEGER of 4 bytes; row column not expected; row dropped column listed; row NULL column listed as absent; row FLO
test_verify: 119238 checks, 0 failures
test-dist: the generated build/dist files pass the suites above
sh -c 'make immudb && make test'  115.98s user 20.63s system 84% cpu 2:42.12 total
exit=0
```

Not covered: this run is one macOS arm64 machine (Darwin, arm64); no Linux, no `make sanitize`, no valgrind, no Windows, no other SQLite versions; `make test` network use limited to the first SQLite download and immudb clone; the ship-e2e run used a local immudb server on this machine only.


## Harness: soakd, first increment (`dcbc4f4`), planner review

Built by the harness-builder agent (Haiku) to `docs/phase6-soak.md` §1, §2 (`oltp` only) and §4. Reviewed by the planner on 2026-11-16.

- **Checked:** each transaction runs under `BEGIN IMMEDIATE`. The oracle line is written only after `COMMIT` returns `SQLITE_OK`, and a failed attempt is rolled back before it is retried. The soak links its own `sqlite3-mt.o`, which differs from `build/sqlite3.o` only in `SQLITE_THREADSAFE=1` (it is needed for threads, and the immu run and the plain twin both use it). Smoke run, 60 s, `-rate 50`, 4 writers and 2 readers: `immu_audit` returns 0 rows and `immu_check` returns no rows. There are 5,960 oracle lines against 5,963 `_immu_tx` rows; the 3 extra rows are the `immu_enable` transactions, and the 24 writer transactions that touched only plain tables have neither. All 67,762 live row hashes, recomputed outside C, match the oracle.
- **Finding for the pilot (not a verdict):** with `fullfsync` on and these 4 writers, both engines saturate. Plain SQLite completed 11,885 transactions in 60 s (about 198/s), immu-sqlite 5,984 (about 100/s), so immu-sqlite ran at about 0.5× plain SQLite. Phase 5 measured 0.94× for single-row commits and 0.72× for 100-row batches, with the index off. This profile has the index on and averages about 12 rows per transaction. Before the pilot sets the rate, it must split this difference into index on versus off and `fullfsync` on versus off. `soakd` needs an `-index 0|1` flag for that.
- **Not built yet:** the supervisor, the Go oracle checker, the external verifier, `metrics.py`, the profiles `mixed-16`, `bulk` and `schema`, checkpoints and host metrics.

## Issue P6-1: a busy database is reported as "out of memory", and the busy code is lost

Found by harness piece A on 2026-11-16 (`soakd -profile schema`) and root-caused by the planner. **Status: fixed on 2026-11-16 (planner). See "P6-1 fix" below.**

- **Reproduction.** Run `immu_backfill(table)` in autocommit, as `docs/plan.md` "Backfill" tells users to, while another connection commits ledgered writes, with the current-value index on. Call 6 fails with `immu: out of memory`. Two runs out of two failed. Without the concurrent writer (50 calls), or with the index off (4 × 50 calls), every call succeeds. Repro source: `build/soak/bf_race_repro.c`, not committed.
- **Root cause.** Instrumented in a scratch copy of `src/` (the real `src/` is unchanged), the hidden code is `SQLITE_BUSY` (5), "database is locked". `SELECT immu_backfill(...)` starts as a read transaction. When it upgrades to write after another connection committed, SQLite returns `SQLITE_BUSY` without calling the busy handler. `put_entry` returns that code without a message, and the fallback at the end of `record_change` (`src/immu.c`, the line `if (rc != SQLITE_OK && !*msg) *msg = sqlite3_mprintf("immu: out of memory")`) labels every such code as out of memory. The extension never calls `sqlite3_result_error_code`, so any error from an `immu_*` function reaches the application as `SQLITE_ERROR`. An application's normal busy-retry logic therefore never sees `SQLITE_BUSY`.
- **Effect.** The documented autocommit loop for chunked backfill fails under concurrent writers, with a misleading message and an error code that cannot be retried. The ledger is not damaged: the failed call rolls back, and `immu_audit` shows only the expected `backfill_pending`.
- **Proposed fix (needs approval):**
  - keep the real SQLite code and message in every `immu_*` error path that has no message of its own;
  - set `sqlite3_result_error_code`, so `SQLITE_BUSY` reaches the caller;
  - add a regression test with a concurrent writer;
  - document `BEGIN IMMEDIATE; SELECT immu_backfill(..); COMMIT` (or retry on busy) as the way to call admin functions next to writers. That is a plan-change for the "Backfill" text.
- **Harness.** The `schema` profile stops at this point (exit 2), as designed. It is not worked around.

## Preliminary pilot data (from piece A's smoke runs, other agents loading the CPU at the time; not a measurement)

| Run (oltp, 4 writers, 30–60 s) | Committed tx/s |
| --- | ---: |
| plain SQLite, fullfsync on | ≈198 |
| immu-sqlite, index on, fullfsync on | ≈100 |
| immu-sqlite, index off, fullfsync on | ≈198 |
| immu-sqlite, index off, fullfsync off | ≈577 |

These numbers suggest that the whole 0.5× gap is the current-value index. To be re-measured on an idle machine in the pilot.

## Pilot (planner, 2026-11-16): measured on an idle machine

Numbers, commands and interpretation are in `docs/bench-results.md`, "Phase 6 pilot". These supersede the preliminary table above:

- With durable commits and 4 writers, immu-sqlite runs at 0.83× plain SQLite with the index off and 0.44× with it on.
- With fullfsync off, it runs at 0.57× (index off) and about 0.05× (index on).

## Issue P6-2: p99 commit latency under concurrent writers

**Status: open, not diagnosed.**

With 4 writers and durable commits, immu-sqlite's insert p99 is 300–880 ms against plain SQLite's 7.5–9.7 ms, while the p50s are close (4.4–17.5 ms against 4.3 ms). Phase 5's benchmark used one writer and could not see this. First hypothesis: WAL auto-checkpoints with fullfsync, triggered about 5× as often because about 5× the bytes are written. Next step: run the same pilot with `wal_autocheckpoint` raised, and with a separate checkpointing connection, and profile the slowest commits. The 7-day soak's drift criterion is relative to hour 2, so it would not catch an absolute tail this high. The owner should decide whether a p99 bound belongs in §5.

## Harness integration (planner, 2026-11-16, `1b3caa2`)

- `make soak-build` now builds `soakd`, `verifier` and `oracle`, and `make soak-selftest` runs both negative suites. Both pass.
- `metrics.py` read the oracle's checkpoint JSON with the wrong keys (`incomplete` on clean checkpoints). It now reads `violation_count`.
- The supervisor deletes a checkpoint's database copy when the checkpoint is clean, and keeps it only as evidence of a violation, so multi-day runs do not fill the disk.
- **Open before S1:**
  - Replica mode is untested. Port 3340 is used by the pharmacy example, so the run needs another port, and the supervisor must create the replica database `soak` itself.
  - `soakd` does not report `verify_row` timings, so the proof-cost criterion cannot pass yet.
  - Backfill transactions (schema profile) are not yet classified by the oracle checker.
  - The verifier can start before the catalog exists and exit 2; the supervisor's restart absorbs it.

## Issue P6-2: diagnosed (planner, 2026-11-16)

Evidence is in `docs/bench-results.md`, "Phase 6: P6-2 diagnosis". **Cause:** WAL auto-checkpoints on the writers' commit path, amplified by the busy-handler back-off of the other writers. The commits themselves stay under 60 ms; the slow transactions wait for the write lock. **Remedy, measured:** `wal_autocheckpoint = 0` on the writers plus a separate connection running passive checkpoints every second brings the p99 to 7 ms (plain SQLite: 6 ms). With `temp_store = MEMORY` as well, throughput with the index on is 0.79× plain SQLite, against 0.44–0.47× before. This needs no change to `src/`; it is the operating note of plan-changes 44, step 2.

Still open, and the owner's decisions:
- whether that note goes into the plan and the bindings offer a checkpointer helper (44.2);
- whether 35 is revisited for `temp_store` (45.1);
- the absolute p99 bound for §5 (44.4).

Separately, plain SQLite starves single writers for up to 60 s with 4 contending connections. That is not caused by the extension.

## P6-1 fix (planner, 2026-11-16)

- **Change in `src/immu.c`:**
  - an error with no message of its own now carries SQLite's text for its code (`sqlite3_errstr`), and "out of memory" is used only for `SQLITE_NOMEM`;
  - a new `result_error_rc` sets `sqlite3_result_error_code` for `SQLITE_BUSY` and `SQLITE_LOCKED`, so `immu_record` (triggers) and every admin function that reports through `admin_error` (enable, backfill, alter, disable and the rest) return a busy code the caller can retry;
  - other codes still reach the caller as `SQLITE_ERROR`, as before.
- **Test first.** A new case in `tests/test_enable.c` holds another connection's `BEGIN IMMEDIATE` while `immu_backfill` runs with `busy_timeout 0`, then retries after `COMMIT`. On the old code it fails ("rc 1 (immu: out of memory), want SQLITE_BUSY", 2 failures); with the fix, `test_enable: 120 checks, 0 failures`.
- **Original repro** (`build/soak/bf_race_repro.c`): now `rc 5`, "immu: database is locked".
- **`make test`:** exit 0, 2:21 (`build/p6-1-make-test.log`; the gates, `test-dist` and every suite with 0 failures).
- **Soak `schema` profile**, `soakd -profile schema -duration 90 -schema-every 20`: exit 0, 4 chunked backfills of 50,000 rows completed, `busy=42` retried, `errors=0`, `immu_audit` 0 rows, `immu_check` 0 rows.
- **Not changed:** the plan's "Backfill" text. Advising `BEGIN IMMEDIATE` around admin calls, or retrying on busy, next to concurrent writers would be a plan-change for the owner. The publication functions' own refusal paths (for example "the structure check failed to run") still hide the underlying code; that was not seen in the soak, and the fix does not cover it.

## S1: first attempt stopped by the owner (2026-11-16)

Started at 13:55:26 with the command in `docs/phase6-soak.md` §12. On the owner's request (the machine was needed for a demo), it was stopped at 13:57 with SIGTERM to the supervisor.
- Every child stopped cleanly with exit 0: soakd, the twin, the verifier, immu-ship and immudb.
- The final checkpoint was clean: 0 violations, 3,733 immudb transactions (3 catalog), 3,730 oracle lines.
- No fault was injected in the 2 minutes it ran.

**Verdict: S1 not run.** This attempt counts for nothing. The run data stays in `build/soak/S1/`; a new S1 needs a fresh directory and the full 24 hours. The 3-hourly watcher was cancelled.

## Overnight run without immudb (2026-11-16/17)

73 jobs over about 9 h: `make test-core` 6/6 passed (`test_verify: 119238
checks, 0 failures`), `make sanitize` 2/2 (`sanitize: ASan+UBSan clean`),
57 stress jobs and 6 soak jobs passed. 2 soak FAILs were a harness bug
(fixed in ab9165f). Commands, numbers and logs: `docs/overnight-2026-11-16.md`.
Not covered: comparisons with immudb, Linux, the 24-hour soak.

## Checkpoint policy measured: short RESTART timeout and writer pause (2026-11-17)

Measures items 2 and 3 of plan-changes 47, which were accepted as "not
measured". `monitor/stress.mjs` gained two options:
- `--ckpt-timeout MS`: the busy timeout of the RESTART checkpoint. A RESTART
  that gives up is retried on the next tick.
- `--pause-above MIB`: the checkpointer pauses every writer while the WAL in
  use is above MIB, and resumes them once a RESTART succeeds. It checks
  every 100 ms while paused, otherwise every second.

Each writer also reports its `BEGIN IMMEDIATE` wait, and the checkpointer
reports each RESTART's duration and whether it gave up.

Command, per scenario and policy (a recording immu-monitor ran on
7090/7091 alongside):

```
IMMU_MONITOR_PORT=7091 node --no-warnings monitor/stress.mjs --db build/ckpt-policy-2026-11-17/<sc>-<policy>/stress.db \
  --scenario <sc> --seconds 300 --out .../result.json [--ckpt-timeout 250] [--pause-above 256]
```

Policies:
- **base:** RESTART with a 10 s busy timeout, as overnight.
- **short:** `--ckpt-timeout 250`.
- **pause:** `--ckpt-timeout 250 --pause-above 256`.

Results: `build/ckpt-policy-2026-11-17/matrix.jsonl` (local). All 12 jobs
passed the contract, audit, integrity and proof checks.

| Scenario | Policy | tx/s | WAL in use, max | RESTART ok · gave up | RESTART, longest | Lock wait, longest | Waits > 1 s | SQLITE_BUSY | Writers paused |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| w1-note | base | 177.5 | 351 MiB | 39 · 5 | 10.4 s | 0.20 s | 0 | 0 | |
| w1-note | short | 194.0 | 550 MiB | 30 · 140 | 0.32 s | 0.12 s | 0 | 0 | |
| w1-note | pause | 211.3 | 289 MiB | 41 · 122 | 0.33 s | 0.07 s | 0 | 0 | 1.9 s (9×) |
| w4-note | base | 169.4 | 767 MiB | 29 · 9 | 10.8 s | 10.5 s | 125 | 35 | |
| w4-note | short | 166.6 | 359 MiB | 36 · 108 | 0.34 s | 10.5 s | 110 | 38 | |
| w4-note | pause | 167.7 | 280 MiB | 38 · 104 | 0.34 s | 10.5 s | 120 | 28 | 1.1 s (4×) |
| w8-note-batch | base | 110.0 | 6,189 MiB | 15 · 18 | 11.0 s | 10.7 s | 139 | 127 | |
| w8-note-batch | short | 111.8 | 4,882 MiB | 23 · 193 | 0.68 s | 10.7 s | 139 | 129 | |
| w8-note-batch | pause | 107.1 | 643 MiB | 83 · 240 | 0.58 s | 10.7 s | 276 | 58 | 92 s (83×) |
| long-reader | base | 174.6 | 1,330 MiB | 26 · 13 | 10.5 s | 10.4 s | 29 | 18 | |
| long-reader | short | 198.9 | 1,960 MiB | 18 · 196 | 0.44 s | 9.8 s | 43 | 11 | |
| long-reader | pause | 150.0 | 300 MiB | 32 · 302 | 0.36 s | 10.0 s | 33 | 6 | 83 s (18×) |

Findings:

1. **The short RESTART timeout bounds the checkpoint, not the WAL.**
   - The longest RESTART fell from 10.4–11.0 s to 0.3–0.7 s.
   - Throughput was within ±2 % or higher: +9 % with one writer, +14 %
     with the long reader.
   - Under load most RESTARTs give up (108–196 of 144–216 attempts), so the WAL in
     use is no better bounded. It went from 351 to 550 MiB with one writer
     and from 1.3 to 2.0 GiB with the long reader. It went down from 767 to
     359 MiB with 4 writers, and from 6.2 to 4.9 GiB with 50-row batches.
2. **The 10.5 s lock waits with several writers are writer-against-writer,
   not the checkpoint.**
   - With RESTART capped at 0.3–0.7 s, the longest lock wait with 4 and 8
     writers stays at 10.5–10.7 s, the writers' busy timeout, and the
     number of waits over 1 s does not drop.
   - This answers the open question of `docs/overnight-2026-11-16.md`
     ("whether the RESTART checkpoint adds to these waits"): it does not
     cause them.
   - The immu-monitor's lock-wait finding "as long as the slowest
     checkpoint" linked the two because both equalled a 10 s timeout. That
     link is a coincidence.
   - With one writer, the longest lock wait fell from 0.20 to 0.07 s.
3. **The writer pause bounds the WAL.**
   - The WAL in use stays at 280–300 MiB, against the 256 MiB threshold,
     with 1 or 4 writers and with the long reader.
   - With 8 writers making 50-row transactions it stayed at 643 MiB, down
     from 6.2 GiB. The overshoot is what the writers commit before the
     next one-second check plus transactions already in flight.
   - Cost when RESTART can succeed: none with one writer (211 vs 178 tx/s),
     −1 % with 4 writers, −3 % with 8 batch writers (writers paused 92 s of
     300). SQLITE_BUSY fell from 127 to 58.
   - Cost when a reader holds a snapshot: no RESTART can finish while the
     20 s reader is open, so the writers wait for the reader. They were
     paused for 83 s of 300, and throughput fell by 14 % (150 vs 175 tx/s).
     Back-pressure turns a long reader into a write stall rather than disk
     growth.

Not covered:
- Each cell is one 5-minute run on one MacBook (macOS, fullfsync).
- The run-to-run spread is not measured. w1-note base gave 177.5 tx/s here
  and 165 overnight.
- Two other Claude sessions were working on this machine during the first
  three jobs, and the load average was 9 at the end.
- The C soak driver does not implement either policy.
- Thresholds other than 250 ms and 256 MiB were not tried.
- Linux was not tried.

## Full `make test` and overnight run (2026-11-18)

- **`make test`:** exit 0 on commit a1d7ef1, 01:28–01:30 CET
  (`immudb-verify: 19755 checks, 0 failures`; `test_verify: 119238 checks,
  0 failures`).
- **Overnight run** (`node bench/overnight/overnight.mjs --hours 8`, 01:30–09:34
  CET): 65 of 65 jobs passed.
  - `make test-core`: 5 of 5.
  - `make sanitize`: 1 of 1 (`sanitize: ASan+UBSan clean`).
  - 52 stress jobs: contract exact, audit and `immu_check` empty, integrity
    ok, about 4,700 proofs each.
  - 8 soakd jobs: verifier 537–540 checked, 0 rejected, 0 violations, 0
    backwards, 3 kills each.
- **Monitor:** its SQLITE_BUSY count matched the drivers in all 23 jobs that
  had any.
- **Slow window:** from 07:30 CET some jobs ran 15–40 % slower and commit
  max (fsync) rose to 0.4–0.8 s. Other Claude sessions were active on the
  same machine; the cause is not proven.

Commands, numbers and logs: `docs/overnight-2026-11-18.md`.

**Not covered:**
- the checkpoint settings recommended since a1d7ef1; the harness still uses
  a 10 s RESTART timeout and no writer pause;
- Linux;
- the 24-hour soak.

## Full `make test` and overnight run with the recommended checkpoint settings (2026-11-19)

- **`make test`:** exit 0 on commit 58d6820, 01:30 CET
  (`immudb-verify: 19754 checks, 0 failures`; the one fewer than on 18 Nov
  is the `claims-negative` count, which varies between runs;
  `test_verify: 119238 checks, 0 failures`).
- **Overnight run** (`node bench/overnight/overnight.mjs --hours 8`, harness
  bb8d85f: `--ckpt-timeout 250` for every stress job, `--pause-above 256` for
  w1-note), 01:31–09:34 CET: 65 of 65 jobs passed.
  - `make test-core`: 5 of 5.
  - `make sanitize`: 1 of 1.
  - 52 stress jobs: contract exact, audit and `immu_check` empty,
    integrity ok, about 4,700 proofs each.
  - 8 soakd jobs: 0 rejected, 0 violations, 0 backwards, 3 kills each.
  - The monitor's busy count matched the drivers in all 24 jobs that had
    any.
- **Checkpoint p99:** at most 0.3–0.9 s in every scenario, against
  10.7–11.3 s on 18 Nov.
- **w1-note WAL:** 275–284 MiB with the pause, against 558–947 MiB, at about
  5 % lower throughput.
- **Without a pause:** the short RESTART let the WAL grow larger behind long
  readers and batches. long-reader reached 3.4 GiB (1.1 GiB on 18 Nov) and
  w8-note-batch 12.8 GiB (10.0 GiB).
- **Slow window:** none; round 5 was no slower than round 1.

Commands, numbers and logs: `docs/overnight-2026-11-19.md`.

**Not covered:**
- `--pause-above` with more than one writer, or at thresholds other than
  256 MiB;
- machine load;
- Linux;
- the 24-hour soak.

## Plan-change 50: `_immu_index` with one row per chunk (2026-11-19)

Accepted by the owner on 2026-11-19 with one condition added to the gate:
the TPC-C matrix must show a gain with fullfsync on as well.

**What exists:**
- `_immu_index (id INTEGER PRIMARY KEY, data BLOB)`: one row per chunk of
  6 tree levels. The id is the chunk level and the key-hash prefix.
  `_immu_index_deep (path BLOB PRIMARY KEY, data BLOB)` holds chunks whose
  prefix is longer than 56 bits.
- A row stores the chunk's leaves and its bottom internal level; the
  other nodes are recomputed when the chunk is read.
- `immu_audit` checks the new rows: canonical id, path and encoding, no
  empty chunk, every stored node against the tree rebuilt from the
  ledger, and the count.
- Roots, proofs, `immu.idx`, the verifier and the vectors are unchanged.
- A file with the old layout (one row per node) is not migrated. With the
  index on, writes are refused with a message and `immu_audit` reports
  one `index` finding. With the index off, the file works;
  `immu_audit` reports the two table definitions under `shadow`, and
  `immu_index_enable` is refused.

**Gate, all on the working tree on top of 0ae954e, built into
`build/pc50`:**

1. `make BUILD=build/pc50 test`: exit 0.
   ```
   test_index: 12419 checks, 0 failures
   test_inspect: 267 checks, 0 failures
   immudb-verify: 19753 checks, 0 failures
   test_verify: 119238 checks, 0 failures
   test-dist: the generated build/dist files pass the suites above
   ```
   `test_index` covers `smt.json` and `index_extra.json`, including the
   100- and 255-bit deep-prefix vectors.
2. `make BUILD=build/pc50 sanitize`: exit 0, `sanitize: ASan+UBSan clean`.
3. `test_index` built with `-DIDX_CHUNK=` 2, 3, 4, 5 and 7:
   `12419 checks, 0 failures` each.
4. `immu_audit` clean: in `test_index` after every vector and random
   tree, and on a 4-warehouse TPC-C database after a 60 s run with
   4 workers (23,475 ledger transactions, 405,715 chunk rows, no deep
   rows): 0 rows, in 17.3 s.
5. TPC-C matrix, old and new layout interleaved, 2 repetitions
   (`build/pc50/tpcc/run.sh`): 32 of 32 runs passed their end check.

   | fullfsync | workers | NOPM, old layout | NOPM, new layout | gain |
   | --- | ---: | ---: | ---: | ---: |
   | on | 1 | 4,110 / 3,962 | 4,407 / 4,541 | +11 % |
   | on | 4 | 4,030 / 3,916 | 4,335 / 4,314 | +9 % |
   | on | 8 | 3,922 / 4,011 | 4,446 / 4,342 | +11 % |
   | off | 4 | 15,470 / 15,333 | 23,470 / 23,279 | +52 % |

   The added condition holds: with fullfsync on, every run of the new
   layout is above every run of the old one.

Full figures: `docs/bench-results.md`, "Plan-change 50".

**Not covered:**
- `make wrappers` and the `ship/` tests beyond what `make test` runs;
- the overnight stress run and the soak with the new layout;
- a database that has rows in `_immu_index_deep` outside the test vectors
  (it needs two key hashes that share more than 56 bits);
- Linux;
- `build/dist` in the main build directory was not rebuilt, because the
  running demo and the beads_rust soak of 19 Nov load it. Existing
  development databases with the index on must be recreated after it is.

## Overnight run with pausing for long-reader and w8-note-batch (2026-11-20)

- **Code:** da30000 (plan-change 52 step 3, group commit, which the drivers
  do not switch on). Harness 93bda37 with
  `--pause-scenarios w1-note,long-reader,w8-note-batch`.
- **`make test`:** exit 0, including `make group-commit`
  (`immudb-verify: 19757 checks, 0 failures`;
  `test_verify: 119238 checks, 0 failures`).
- **Overnight run** (01:34–09:41 CET): 63 of 64 jobs passed.
  - The failure was `soakd mixed-16`, round 1. Its third random kill came
    13 s before the end, too late for the harness to start the final clean
    run (it needs 15 s), so the last exit was SIGKILL.
  - Integrity, audit and check were clean, and the verifier had 0
    rejected (529 checked).
  - A copy of the killed database resumed cleanly afterwards.
  - Contract, audit, check, integrity and proofs were clean in all 50
    stress jobs.
- **Pausing:**
  - long-reader's WAL fell from 1.0–3.4 GiB to 282–292 MiB, at −9 %
    throughput.
  - w8-note-batch's fell from 8.5–12.8 GiB to 538–633 MiB, and its
    throughput was not lower.

Commands, numbers and logs: `docs/overnight-2026-11-20.md`.

**Not covered:**
- group commit switched on;
- the harness's kill-timing fix (not made yet);
- separating the new code from machine variance in throughput;
- Linux.

## R7.5: licence check (2026-12-01)

Run on branch `release/public-preview` before the repository became public.

```sh
git ls-files | grep -v '^src/vendor/' \
  | grep -E '\.(c|h|go|py|js|mjs|ts|sh|toml|yml|yaml|html|md)$|Makefile$' \
  | while read f; do head -6 "$f" | grep -q 'SPDX-License-Identifier' || echo "MISSING $f"; done
grep -n -i 'micro-ecc' NOTICE
grep -n -i -e codenotary -e immudb ship/go.mod
grep -rnI -i 'codenotary' ship src | grep -v '^src/vendor'
gitleaks detect --log-opts=--all --redact --no-banner
```

- SPDX: one line, `MISSING docs/plan.md`. The headers of nine other
  documents were added in this change. `docs/plan.md` is not edited
  without the owner.
- `NOTICE` names micro-ecc (line 9). `ship/go.mod` and the sources under
  `ship/` and `src/` name no codenotary module: both greps print nothing.
- gitleaks 8.30.1 over all 65 commits: `no leaks found`, with
  `.gitleaks.toml`. Without it: 1,066 hashes and catalog keys in
  `tests/vectors/` and the test key `spike/vectors/test-signing-key.pem`.
- Not covered: files without one of the listed extensions (JSON, vectors,
  logs, patches); a comparison of `src/` against immudb's source for copied
  code.
- Verdict: **PASS with one exception** for the owner: `docs/plan.md` has no
  SPDX header.
- Later on 2026-12-01 the owner asked for the header on `docs/plan.md`; it
  was added, and the SPDX command above then prints nothing.

## R7.4: README newcomer test (2026-12-01)

A Haiku agent with no context, on a clean clone of `d46de64` (Linux x86_64,
Python 3.13.5 with SQLite 3.46.1, Node v24.22.2 with SQLite 3.53.4), told to
use only `README.md` and the files it points to. No package is published,
so it built from source: `make sqlite`, `make amalgamation`,
`make loadable`.

- Build, Python and Node: each loaded the extension, enabled a table, got a
  proof and verified it; a changed expectation was refused with
  "row value: FLOAT differs".
- Snags, fixed in the README in this change: the quick start did not show
  the `STRICT` table; no example or argument description for
  `immu_verifiable_sql_get` and `immu_verify_sql_entry` (the agent had to
  read `tests/wrappers/report.sql`); no word on how to use the loaders from
  a source checkout (`IMMU_SQLITE_EXT`, `PYTHONPATH`); `load_extension('./immu')`
  without a suffix was not explained.
- Snags not fixed: the Python loader's message "this wheel has none for
  this platform" in a source checkout without `IMMU_SQLITE_EXT`; the Node
  package cannot be imported from a checkout without a symlink or
  `npm install ./bindings/node`.
- The new README example was run once against the same build: returns a
  43-byte state, `immu_verify_error()` is `ok`.
- Not covered: macOS, the README after the fix (no second newcomer run),
  Bun and the other wrappers.
- Verdict: left to the planner.

## R1.1 again: clean clone on Linux, with `make deps` (2026-12-01)

- Commit: `b8646306f76ab6e71ecaf8192c47537354b88cf2`. Machine: Linux x86_64.
- First run, with R1.1's command `make immudb && make test`: **exit 2**.
  `tests/ship-conformance` stopped with
  `module lookup disabled by GOPROXY=off` (`github.com/sagikazarmark/locafero`
  was not in the Go module cache). `make immudb` does not fetch the Go
  modules; `make deps` does (Makefile, `deps`; `CONTRIBUTING.md`). The run of
  2026-11-16 above passed because that machine's module cache already held
  them.
- Second run, fresh clone:
  `git clone -q . x && cd x && (make deps && make test) > log 2>&1; echo "exit=$?" >> log`
- Exit code: 0 (`exit=0`, line 1337 of the log). No `FAIL` line, no make
  error. Last lines: `test_verify: 119239 checks, 0 failures`,
  `test-dist: the generated build/dist files pass the suites above`.
- Not covered: the log is not kept in the repository (it was in a session
  scratch directory); Linux arm64; an empty Go module cache for every module
  (the cache was warm for most).
- Verdict: left to the planner. R1.1's command should read `make deps`.

## README check before publication (2026-12-03)

Tree: `release/public-preview` after the change to AGPL-3.0-only. Machine:
Linux x86_64, `sqlite3` 3.46.1, Python 3 with SQLite 3.46.1, Node v24.22.2.

- Fresh clone of the one-commit repository, `make sqlite && make loadable`:
  exit 0 in 6 s, last line `exported symbols: sqlite3_immu_init`.
- README "Try it in a minute", typed as written: `immu_audit` returns 0
  rows before the change; the `UPDATE` without the extension fails with
  `no such function: immu_record`; after `DROP TRIGGER _immu_au_orders` and
  the `UPDATE`, `immu_audit` returns
  `trigger|orders|||trigger _immu_au_orders is missing` and
  `row_mismatch|orders|1|2|live row differs from its latest entry in: total`.
- README quick start with its proof example: state of 43 bytes,
  `immu_verify_error()` is `ok`, `immu_check` has no rows.
- Loaders from the clone (`IMMU_SQLITE_EXT`, `PYTHONPATH`):
  `immu_sqlite.load(db)` in Python and `load(db)` from
  `bindings/node/index.mjs` in Node; `immu_init` and `immu_enable` return 1,
  `PRAGMA synchronous` is 2.
- Agent guide, steps 3 to 6 as SQL: a TEXT key with `max_len`, a write,
  `immu_alter(... ADD COLUMN ...)`; `immu_check` and `immu_audit` empty.
- Every `make test` target except `ship-e2e`, and `test-dist`, after the
  licence change: exit 0, `test_verify: 119238 checks, 0 failures`.
- `make ship-e2e`: **fails** on this machine today, 3 of 3 runs, and also
  3 of 3 on `70138e6` without any of today's changes. A writer reports
  `BEGIN IMMEDIATE: database is locked`, then
  `midrun-copy.sqlite: no such file or directory` or the shipper stops with
  `database is locked`. The load average was 5. The same target passed here
  on 2026-12-01 ("R1.1 again"). Not investigated.
- Not covered: macOS, Bun, Rust, the other wrappers, an agent following the
  guide from start to end, the logs (kept in a session scratch directory).
- Verdict: left to the owner.

## `ship-e2e` on a disk with real fsync, fixed (2026-12-03)

Follow-up to the entry above; same machine (Linux x86_64, ext4 on NVMe, a
durable commit takes about 4 ms).

- Cause: SQLite's waiting for a lock is not fair. In rollback-journal mode
  one of the three test writers takes the write lock again right after each
  commit, and 700 commits with real fsyncs take longer than the 5 s
  `busy_timeout`. The other writers then failed with
  `BEGIN IMMEDIATE: database is locked`, or `immu-ship` stopped at start
  with `database is locked`, once under the wrong message
  "is not an immu-sqlite file". The run of 2026-12-01 passed in a scratch
  directory, which is probably a memory file system (not checked).
- Fix in the test (`tests/ship-conformance/e2e_test.go`): the test's own
  connections wait up to 120 s. What the test checks is unchanged.
- Fix in `immu-ship` (`ship/shipper/file.go`): opening the file and reading
  `_immu_meta` are repeated for about a minute while the file is busy.
  `TestOpenFileWaitsForBusyFile` holds an exclusive lock for 5.5 s; it fails
  without the fix (`database is locked`) and passes with it.
- `make ship-e2e`: 4 of 4 runs pass (36.1 s, 36.2 s, 35.9 s, 32.5 s);
  before, 6 of 6 failed.
- `make test`: exit 0, `test_verify: 119239 checks, 0 failures`,
  `test-dist: the generated build/dist files pass the suites above`.
- `make wrappers`: exit 0, `wrappers: 8 passed, 0 failed, 5 skipped`; the
  five skips are the macOS-only cases (W2, N1 to N4).
- CI on the published tree before these fixes (run 47194150615): `make
  test-core`, `make sanitize` and `make dist` pass on Ubuntu 24.04 x86_64
  and arm64 and on macOS 15.
- Not covered: macOS for the two fixes, a writer that holds the lock for
  more than a minute (the shipper then stops as before), the logs (session
  scratch directory).
- Verdict: left to the owner.

## `immu-ship` start retry stops with the context (2026-12-07)

Follow-up to the entry above; same machine.

- Change (`ship/shipper/file.go`): one retry loop now covers opening the
  file and the first read of `_immu_meta`, so a busy file is waited for
  about one minute in total (before: up to two). The loop ends when the
  command's context ends, so a stop signal is obeyed after the attempt in
  progress (at most 5 s). A file that stays busy is reported with its path.
- `TestOpenFileStopsWithContext`: file held with an exclusive lock, context
  already cancelled; `openFile` must return "stayed locked" within 9 s.
- `make ship-unit`: `ok  	immu-sqlite/ship/shipper	13.656s`,
  `ok  	immu-sqlite/ship/wire	0.006s`.
- `make ship-e2e`: `--- PASS: TestE2E (34.80s)`.
- Not covered: the full `make test`, macOS, a stop signal sent to a running
  `immu-ship` process (only the function is tested).
- Verdict: left to the owner.

## Audit before publication: 20 findings fixed (2026-12-07)

A read of the whole tree by four reviewers, each finding checked again
before the fix. Same machine as above (Linux x86_64).

- `immu_audit` (`src/immu_inspect.c`): a live value that fails the type or
  length check no longer stops the audit (before: `SELECT * FROM immu_audit`
  returned empty rows without end, 4,915 in 5 s, reproduced); a trigger on a
  shadow table named in another case (`ON _IMMU_STATES`) is reported; an
  extra `_immu_nodes` row with a negative level is reported; a constraint
  other than `=` on the hidden `tbl` column is refused ("no query solution")
  instead of returning no rows. `immu_history` refuses a JSON key array with
  more than eight values.
- Write path (`src/immu.c`): a key column's `max_len` above the key limit is
  refused (before: the sum overflowed and the next INSERT did not return);
  publication with group commit on works after the file leaves WAL mode;
  `immu_latest_claim`, `immu_verifiable_sql_get` and `immu_verifiable_latest`
  no longer read `argv[0]` when called without arguments; backfill zeroes
  its copy array and reports a table definition that cannot be loaded;
  `immu_init` refuses a name over 255 bytes; `immu_attach_signature` tries a
  64-byte signature as raw when it fails as DER.
- Verifier (`src/immu_verify.c`): a map field with more than 4,096 entries
  is refused before the quadratic duplicate check; no `memcpy`/`memcmp` with
  a null pointer and length 0.
- `immu-ship`: the state record at shutdown gives up after 10 s on a busy
  file.
- Monitor and example server: a malformed request line gets 400; a probe
  datagram without `counts` and `lat` is ignored; `pid` and
  `wal_autocheckpoint` are escaped in the dashboard. `tools/package.py`
  ships `monitor/recorder.mjs`.
- Workflows: actions pinned by commit, the manylinux images by digest,
  `twine` and `auditwheel` by version.
- `docs/decisions/phase5.md`: the claim that a forged `immu_record` call can
  only record the truth is corrected for deletions. The behaviour is
  unchanged: `immu_record(id, 3, pk)` on a live row records a deletion, and
  `immu_audit` reports `row_missing_entry` (reproduced). A fix in the code
  is a design change, left to the owner.
- New tests: `t_bad_value`, `t_shadow_extra_upper`, `t_node_negative` and
  the `tbl LIKE` case in `tests/test_inspect.c`; the huge `max_len` in
  `tests/test_enable.c`; publication after `PRAGMA journal_mode = DELETE` in
  `tests/test_crash_gc.c`.
- `make test`: exit 0; `test_inspect: 280 checks, 0 failures`,
  `test_enable: 121 checks, 0 failures`, `basic: 116 checks, 0 failures`,
  `test_verify: 119238 checks, 0 failures`, `--- PASS: TestE2E (63.30s)`,
  `test-dist: the generated build/dist files pass the suites above`.
- `make sanitize`: exit 0, `sanitize: ASan+UBSan clean`.
- Monitor and example server, run by hand on scratch ports: `GET //` gives
  `HTTP/1.1 400 Bad Request` from both, the monitor survives a datagram
  `{"v":1,"id":"x"}` and then answers `/api/flow` with 200, the served
  `flow.js` holds `esc(c.pid)`. Both processes were alive afterwards.
- `make ship-unit` after the shutdown change:
  `ok  	immu-sqlite/ship/shipper	13.947s`.
- Not covered: no automated test for the fixes in the monitor, the example
  server, `tools/package.py`, the shutdown limit of `immu-ship`, the map limit, the
  raw-signature retry, the name limit, the backfill paths and the
  nine-value key array (these were read, the JavaScript files pass
  `node --check`); the pinned workflows have not run; `make wrappers` was not
  run again; macOS. The new WAL test was not run against the old code.
- Verdict: left to the owner.

## Second audit: fixes to the first round and 17 further findings (2026-12-07)

A review of the two fix commits above, a second pass over schema changes,
value edge cases, several connections, adoption and the state functions,
and a run of every documented command. Same machine (Linux x86_64).

- Two fixes of the first round were wrong or incomplete, now corrected:
  `immu_attach_signature` verified a raw signature on its second try but
  stored the raw bytes (now the DER form); the refusal of non-`=` filters
  on the audit's hidden `tbl` column missed expressions such as
  `lower(tbl) = 'orders'`. The refusal is removed; `tbl` now returns the
  finding's table, so any filter is truthful, and `tbl IS NULL` works again.
  The name limit of `immu_init` is 128 bytes (immudb's), not 255;
  `max_len` above the value limit is refused for every column.
- `src/immu.c`: `immu_init` refuses a database that is not UTF-8 (backfill
  orders keys by their UTF-8 bytes; with UTF-16 a chunked backfill could not
  finish); `immu_disable` clears a pending backfill position; a failed
  `immu_enable`, `immu_backfill`, `immu_disable`, `immu_alter` or
  `immu_index_enable` reports SQLite's message instead of "not an error";
  an integer that a 64-bit float cannot hold exactly is refused in a column
  mapped to FLOAT (before: two different integers gave the same entry);
  `immu_record_state` refuses a signature that does not verify under a
  pinned signer key.
- `immu_check` names host and TEMP triggers on ledgered tables that use
  `RAISE(IGNORE)`, and reports triggers switched off on the connection.
- Not fixed, the owner's decision: a deletion is recorded by the
  `BEFORE DELETE` trigger while the row still exists. A host trigger with
  `RAISE(IGNORE)`, a direct `immu_record(id, 3, pk)`, or a delete on a
  same-named table of an attached ledger file leaves a deletion entry for a
  live row (reproduced: row 2 stays, `immu_history` shows tx 3 deleted).
  Refusing all ledgered writes while a ledger file is attached was tried
  and taken out again: it contradicts decision F1 and its test in
  `tests/test_ledger.c` ("main's true state is recorded").
- Example app: `prescribe` and `restock` roll back on error (before: one
  bad request left a transaction open until restart); a sale needs a whole
  quantity of 1 or more. By hand on a scratch port:
  `prescribe 1.5 -> 400`, `sell -5 -> 400`, `sell 0.5 -> 400`,
  `sell 1 -> 200`, `restock -> 200`.
- Monitor probe (`bindings/node/monitor.mjs`): no open-transaction time
  when the connection is not in a transaction. `monitor/stress.mjs` refuses
  an existing file without `--overwrite` (by hand: refused, file kept).
- `tools/amalgamate.py`: the SBOM time is UTC on every builder (by hand:
  `TZ=Asia/Tokyo` and `TZ=UTC` both give `2026-12-07T08:50:00Z`).
- Documents: `make IMMUDB=0 dist` in the README (plain `make dist` needs
  Go), the two `1` lines in the first transcript, `INSERT OR IGNORE` in the
  package quick starts, personal paths removed from two result files.
- New tests: `test_refusals` and `t_row_edit_filter` in
  `tests/test_inspect.c`; two `max_len` cases in `tests/test_enable.c`.
- `make test`: exit 0; `test_inspect: 292 checks, 0 failures`,
  `test_ledger: 3051 checks, 0 failures`,
  `test_verify: 119238 checks, 0 failures`, `PASS: TestE2E`,
  `test-dist: the generated build/dist files pass the suites above`.
- `make sanitize`: exit 0, `sanitize: ASan+UBSan clean`.
- Probe by hand, with a script that listens on the probe's UDP port:
  `after BEGIN..COMMIT in one exec, open tx reported: false`,
  `inside a real open transaction, open tx reported: true`.
- `node monitor/stress.mjs --db <existing file> --overwrite --seconds 2`:
  `stress custom: OK · 6200 commits`, `errors {}`. This is the call
  `bench/overnight/overnight.mjs` makes; the overnight run itself was not
  run (it takes hours), only `node --check`.
- Not covered: no test for the raw-signature retry (a raw signature that
  starts `30 3E` is one in 65,536), the signature check in
  `immu_record_state`, the cleared backfill position, the two `immu_check`
  findings beyond the host-trigger case, the probe; with a pinned signer
  key and a replica that signs with another key, `immu-ship` now logs
  "does not verify" and records no state (before: it recorded one that the
  audit rejected); `make wrappers`, macOS, WASM.
- Verdict: left to the owner.
