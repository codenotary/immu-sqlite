<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Phase 6: soak test and real-project proof (DRAFT, awaiting the owner)

Status: design written 2026-11-16 by the planning agent (Opus). Nothing is
built or run. Checklist items S1–S4 in `docs/phase6-release.md` refer here.

What this has to show, and what it does not:

- **Shows:** immu-sqlite keeps the contract (one committed SQLite
  transaction = one immudb transaction, committed-only publication) for days
  at production-like load with crashes, several connections and a live
  replica. Latency, proof cost, memory and file size stay within stated
  bounds as the ledger grows to tens of millions of transactions. Real
  applications run on it with their own test suites.
- **Does not show:** behaviour on hardware or file systems other than the
  ones it ran on, multi-terabyte files, or anything about the truth of what
  an application writes (out of scope, plan "Threat model").

## 1. Components

All new code lives under `bench/soak/`. It is written by a harness-builder
agent (Haiku) to this spec. The planner (Opus) reviews it before the first run.

| Component | Language | Job |
| --- | --- | --- |
| `soakd` | C, links the pinned SQLite and `src/immu.c` like `bench/sqlite/bench.c` | Runs one workload profile on N connections; writes the oracle log and metrics |
| `supervisor.sh` | sh | Starts `soakd`, `immu-ship` and the verifier; kills `soakd -9` on the crash schedule and restarts it; rotates logs; stops when disk free < 20% |
| `oracle` | Go (may import immudb: test code) | Independent checker: replays the oracle log and compares against the file and the replica |
| `verifier` | C, `immu_verify.c` only | An external client: holds a trusted state, every 10 s asks for `immu_verifiable_sql_get` / `_latest` on random rows, verifies, advances the state, and never accepts a state behind its own |
| `metrics.py` | Python `-I` | Turns metrics JSONL into the drift report and charts for `docs/bench-results.md` |
| twin | `soakd -plain` | The same workload on plain SQLite in a second file, same machine, so the overhead ratio is measured over time and not only at the start |

### Oracle log

`soakd` appends one line per transaction to `oracle.jsonl` **after** `COMMIT`
returns `SQLITE_OK`: connection id, wall time, the list of (table, pk, op,
row hash) it wrote. A transaction whose commit failed, or that was killed
before the line was written, has no line. Lines are `fsync`ed in batches.
After a crash the last line may be missing (commit made but not logged);
the oracle allows exactly that. It never allows a logged commit that is
missing from the ledger.

The oracle checks, at every checkpoint:

1. Every logged transaction appears as exactly one immudb transaction with
   exactly those keys (not split, not merged), in commit order per
   connection.
2. No immudb transaction exists that has no logged commit, except possibly
   the last one before each crash.
3. Row values in the ledger equal the logged row hashes.
4. The replica's state for every tx id equals `immu_tx_alh(tx_id)`.

## 2. Workload profiles

| Profile | Connections | Mix | Notes |
| --- | --- | --- | --- |
| `oltp` | 4 writers, 2 readers, 1 publisher | 40% single-row insert, 25% update, 5% delete, 20% 10–100-row batch, 10% multi-table tx (2–4 tables, FK on a `versioned` child) | 3 ledgered tables + 2 plain tables; one table with the current-value index on |
| `mixed-16` | 16 writers, 8 publishers, 4 readers | as `oltp`, plus savepoints with `ROLLBACK TO` (5%), explicit `ROLLBACK` (3%), `INSERT OR REPLACE` hitting a `UNIQUE` column (2%) | WAL mode; checks `SQLITE_BUSY` handling |
| `bulk` | 1 writer | 1,000-entry transactions (the limit), and over-limit attempts that must fail | file growth and finalize cost |
| `schema` | 1 writer, background | every hour one `immu_alter` (add, rename, drop column) on a non-hot table, and one `immu_enable` of a new table with chunked backfill of 50,000 rows | history decoding over many schema versions |

Rates: writers run open loop at a target rate (default: 70% of the rate the
24-hour pilot sustains), not as fast as possible. That way latency reflects
load and not queueing collapse. A separate 30-minute "max" segment every
24 h measures peak throughput.

Journal modes: S1 runs WAL. S2 runs WAL for 5 days and rollback journal for
2 days (`DELETE`), because the Phase 5 wrapper scenario covered only the
rollback journal.

## 3. Faults injected

| Fault | Schedule | Expected |
| --- | --- | --- |
| `kill -9` of `soakd` | random, mean every 20 min | restart; oracle rule 2 allows one unlogged commit per crash; `immu_audit` clean at next checkpoint |
| `kill -9` of `immu-ship` | random, mean every 2 h | resumes from the replica's `CurrentState`; no gap, no duplicate |
| immudb server restart | every 12 h | shipper reconnects; lag recovers |
| Replica stopped for 1 h | once per day | catch-up afterwards; lag returns below threshold |
| File rolled back (copy of the file from 1 h earlier swapped in) | once, on day 6 of S2, in a copy of the run | shipper freezes; `immu_check` reports it; writes refused. The main run is not touched |

Power-loss simulation is R3.5 (a VFS harness). It does not run in the soak,
because pulling power on the development Mac is not safe.

## 4. Metrics

`soakd` writes one JSON line per connection per 10 s. The supervisor adds
host metrics every 60 s.

- Latency per operation type: p50, p99 and p99.9 (HDR histogram, reset each interval)
- Throughput: tx/s and rows/s
- `immu_verifiable_sql_get`, `_tx`, `_latest` and verify times as the ledger grows
- `immu_audit` duration. Each checkpoint runs it on a backup copy made with the SQLite backup API, so the run is not paused
- File size, WAL size and `_immu_*` table sizes; the same for the twin's file
- RSS and open file descriptors of `soakd` and `immu-ship`
- Replica lag in transactions and seconds; shipper errors and retries
- Counts of `SQLITE_BUSY` and `SQLITE_LOCKED` and of every error by message

Checkpoints: every 1 h for S1 and every 6 h for S2. Each checkpoint runs the
oracle, `immu_audit` on the copy, 10,000 random-row proofs verified by
immudb's Go `VerifyRow` against the replica, and `immu_check`.

## 5. Pass criteria

Fixed before the run. A threshold that turns out to be unrealistic is changed
by the owner, not by an agent during the run.

| Criterion | Threshold |
| --- | --- |
| Contract (oracle rules 1–4) | zero violations |
| `immu_audit` at every checkpoint | empty |
| External verifier | zero rejected proofs, never moved backwards |
| immudb `VerifyRow` sample | 100% verify |
| Crashes | every restart reaches a clean audit; no logged commit lost |
| Write latency drift | p99 of single-row insert in the last 24 h ≤ 1.5× the p99 in hour 2 (after warm-up); same for update |
| Overhead vs twin | throughput ratio immu-sqlite/plain SQLite in the last 24 h within 0.1 of the ratio in hour 2 |
| Proof cost growth | `prove_row` and `verify_row` p50 at the end ≤ 2× their value at 100,000 tx (they should grow with log n) |
| Memory | after hour 2, RSS slope of `soakd` and `immu-ship` < 1 MB per hour (linear fit), and no step that does not come back down |
| File growth | bytes per committed row (ledger only) stays within ±10% of its hour-2 value |
| Replica lag | p99 < 5 s outside the planned outages; caught up within 15 min after each outage |
| Rollback injection | frozen within one shipper poll cycle after the swap |

Scale target for S2: at least 10 million transactions and 50 million row
versions. At the Phase 5 durable rate (about 210 single-row commits/s per
writer in WAL) the `oltp` mix reaches this in about 2 days. The remaining
days test drift and age, not volume.

## 6. Schedule and machines

1. **Pilot, 2 h** (`oltp`): shakes out the harness and finds the
   sustainable rate. Its numbers do not count.
2. **S1, 24 h** (`oltp`, WAL, all faults except the rollback injection).
3. **S2, 7 days**. The `oltp` and `mixed-16` profiles run in parallel on
   separate files and separate replicas. `bulk` and `schema` run for 4 h each
   at the start of day 3.
4. Repeat S1 on Linux once R1.2 has a machine (owner: CI or a box).

Machine: the development Mac (Apple M4 Max, 36 GB, APFS) for the first runs.
The watcher must use `caffeinate` and check that nothing else heavy runs; any
foreign load is noted against the interval it affected. A dedicated Linux
host is preferred for S2 (owner).

## 7. Real-project proof (S3)

A soak shows the engine holds up. It does not show that people can adopt it.
For that, port three real open-source applications that already use SQLite
and have their own test suites. The owner picks them; candidates that fit
(SQLite in production use, tables worth an audit trail, a runnable test
suite):

| Candidate | Stack | Why | Ledgered tables (proposal) |
| --- | --- | --- | --- |
| Home Assistant recorder | Python, SQLAlchemy | very write-heavy, long-lived files, pooled connections | `states`, `events` |
| Gitea | Go, xorm | audit-relevant actions, migrations | `action`, `access`, `user` |
| Vaultwarden | Rust, Diesel | security-sensitive data, small but critical | `ciphers`, `users`, `org_policies` |

Steps for each app (app-porter agent, Haiku; the planner writes the port
brief):

1. Pin the app's version. Run its test suite unmodified as the baseline.
2. Load the extension the way the README tells a user to; no changes to
   immu-sqlite.
3. `immu_init` and `immu_enable` on the proposed tables. Record every
   rejection with its message. A rejection is a finding, not a failure: the
   app may use types or keys outside the v1 subset.
4. Run the app's test suite again. Every new failure is classified as
   (a) a bug in immu-sqlite, (b) an unsupported construct, refused as
   documented, or (c) an app assumption (for example `synchronous = NORMAL`).
5. Drive the app for 4 hours with a scripted load (its API or UI), then run
   `immu_audit` and verify a sample of rows.
6. Write a friction log: every change the app needed, every unclear message,
   time spent.

Pass for S3: for each app, (a) is empty or fixed. (b) and (c) have a
documented workaround. The audit is clean, and the friction log has been
reviewed by the planner. A port that needs immu-sqlite to support more of
SQLite is evidence for a plan-change, not a reason to widen the subset
during the run.

## 8. Long-term benchmark (S4)

From S1 and S2, `metrics.py` produces a new section in
`docs/bench-results.md`, "Phase 6: sustained load". It contains latency and
throughput over time against the twin, proof cost against ledger size, memory
and file growth, replica lag, the crash count and recovery times. The owner
can show this table as evidence. Raw JSONL stays under `build/soak/<run>/`
and is not committed (size). A summary with the run's commit hash, machine
and exact command lines is committed.

## 9. Agents during a run

- **soak-watcher** (Haiku), woken every 3 h by a scheduled task:
  - reads the latest metrics and checkpoint results;
  - appends a short status to `build/soak/<run>/watch.log`;
  - sends one alert when a pass criterion is crossed, a process is down for
    more than 5 min, or disk free is below 25%.

  It never restarts, tunes or stops a run.
- **planner** (Opus), on an alert or at the end:
  - reads the evidence and decides whether the criterion is really crossed
    or whether it is a harness bug;
  - writes the verdict into `docs/phase6-results.md`.

  A harness bug means the run is repeated, not patched in place.

Token cost: the run itself costs no tokens. About 56 watcher wake-ups over 7
days at Haiku rates, plus a handful of Opus reviews.

## 10. Harness interfaces (planner, 2026-11-16)

This is the contract the remaining harness pieces build against. The
`soakd` header comment (`bench/soak/soakd.c`) is binding for the oracle
line format, the row rendering and the metrics line.

**Run directory** `build/soak/<run>/`:
- `immu.db`, `plain.db`
- `oracle-<w>.jsonl`, `metrics.jsonl`, `plain-metrics.jsonl`, `errors.log`
- `pids` (one `name pid` per line)
- `events.jsonl` (supervisor: one line per injected fault and restart:
  `{"t":ns,"event":"kill|restart|outage_start|outage_end|checkpoint","target":"soakd|ship|immudb","detail":...}`)
- `checkpoints/<n>.json`, `verifier.state`, `verifier.jsonl`, `watch.log`

**Ownership.** Writer `w` owns keys `(w+1) << 40 | n` in every table.
Every immudb transaction written by `soakd` therefore touches the keys of
exactly one writer. The oracle checker relies on this.

**soakd additions** (piece A):
- `-index 0|1`, default 1.
- `-fullfsync 0|1`, default 1.
- `-resume`: open an existing `immu.db` or `plain.db` without init. Each
  writer's key counter restarts above the highest key it owns in the
  database, not above its oracle file, because the last commit before a
  crash may have no oracle line. Each oracle `seq` continues from the last
  line in that writer's file.
- Profiles `mixed-16`, `bulk` and `schema`, as §2 describes them.

**Oracle checker** (piece B):
- Go under `bench/soak/oracle/`, with its own `go.mod`.
- It links the extension through cgo the way `ship/ledger/ledger.go` does,
  using the pinned amalgamation, `SQLITE_THREADSAFE=1` and the same files
  from `src/`. It may import immudb, because it is test code.
- Usage: `oracle -dir DIR [-replica immudb://user@127.0.0.1:PORT/db -password-file F] [-checkpoint N]`.
- Steps:
  1. Copy `immu.db` with the SQLite backup API into
     `DIR/checkpoints/<N>.db`. Work only on the copy.
  2. Run `SELECT * FROM immu_audit` and `SELECT * FROM immu_check`. Both
     must be empty.
  3. Check rules 1–3 of §1 per writer:
     - List the writer's immudb transactions in `tx_id` order, attributed
       by key ownership, and its oracle lines in `seq` order.
     - Match them one to one: the same set of (table, pk) and the same row
       hash for each key's final state in the transaction. Decode entries
       with `immu_history`, or by reading `_immu_entries` and decoding them
       through the extension.
     - An immudb transaction with no oracle line is allowed only if it
       immediately precedes a `restart` event for `soakd` in
       `events.jsonl`. The check is by time: the next oracle line's `t` is
       after the restart.
     - Catalog-only transactions (from `immu_enable` or `immu_alter`) are
       listed separately and skipped.
  4. With `-replica`: for every tx id up to the replica's `CurrentState`,
     the replica's `Alh` must equal `immu_tx_alh(tx_id)`. Also verify 1,000
     random rows (10,000 with `-full`) with immudb's own `VerifyRow` against
     the replica.
  5. Write `checkpoints/<N>.json` with the counts, every violation in full,
     the audit and check rows, and the durations. Exit 0 if clean, 1 on any
     violation, 2 if the harness itself fails.

**External verifier** (piece C):
- C, `bench/soak/verifier.c`, using the extension (to request proofs over
  its own read-only connection) and `immu_verify.h` (to verify them).
- Usage: `verifier -dir DIR -interval 10 -duration S [-seed N]`.
- It keeps a trusted state in `DIR/verifier.state` (tx id and `Alh`, written
  atomically: write a temp file, fsync it, rename it). Each interval:
  1. Get `immu_state('unsigned')`. If its tx id is below the trusted tx id,
     that is a violation, and the state is not advanced.
  2. Fetch `immu_verifiable_tx` for 1 random tx id (greater than the
     trusted one, if there is a newer one), plus `immu_verifiable_sql_get`
     and `immu_verifiable_latest` for 5 random keys that exist in the
     oracle files. Take a key's expected row from its last oracle op
     (decode it from the live row in the same read transaction, and require
     its rendering hash to equal the oracle hash), so the expectation never
     comes from the proof.
  3. Verify each one with the `immu_verify_*` C functions, advancing
     through the returned next state.
  4. Append one line to `verifier.jsonl`:
     `{"t":ns,"trusted_tx":..,"checked":N,"rejected":N,"backwards":0|1,"detail":[...]}`.
- States are unsigned. Read `tests/test_verify.c` for how unsigned states
  are verified, which `immu_expect` fields to set, and how
  `immu_verify_cache` is used.
- Exit 0 on SIGTERM. Rejections are recorded and do not stop the run.

**Supervisor and metrics** (piece D):
- `bench/soak/supervisor.sh`:
  - `supervisor.sh RUN_DIR PROFILE HOURS [-replica PORT] [-twin] [-crash-mean-min 20] [-seed N]`.
  - Starts `soakd` (and the `-plain` twin, at the same time, on the same
    rate, if `-twin`) and the verifier.
  - With `-replica`: starts `build/bin/immudb` on `127.0.0.1:PORT`, with
    its data in `RUN_DIR/immudb`, a replica database `soak`, and
    `immu-ship`. Use the e2e test in `tests/ship-conformance/e2e_test.go`
    as the reference for flags and database creation.
  - Injects the faults of §3 at seeded random times, restarting with
    `soakd -resume`.
  - Runs `oracle -checkpoint N` every hour, with a `checkpoint` event.
  - Writes `pids` and `events.jsonl`, and stops cleanly on SIGTERM.
  - Stops everything when free disk space falls below 20%.
  - Uses `caffeinate -i` on macOS.
- `bench/soak/metrics.py` (`python3 -I`, standard library only):
  - `--status RUN_DIR` prints one watcher line (the fields in
    `.claude/agents/soak-watcher.md`) and `OK` or `ALERT: <criterion>`,
    using the thresholds of §5.
  - `--report RUN_DIR` prints the Markdown section for
    `docs/bench-results.md`: over time, immu against the twin; proof cost
    against tx count; RSS (from `ps` samples the supervisor appends to
    `host.jsonl` every 60 s); file growth; lag; crashes and recovery times.

## 11. Checkpointing (owner decision, 2026-11-16)

Every soak run uses the operating note of plan-changes 44, step 2.
`soakd` writers and the plain twin run with `wal_autocheckpoint = 0`, and
a separate connection inside `soakd` runs `PRAGMA wal_checkpoint(PASSIVE)`
every second (`-autockpt 0 -checkpointer 1000`), and `RESTART`
instead when the WAL holds more than 64 MiB (owner, 2026-11-16; reported
as `ckpt_restarts` on the `soakd-diag:` line). The full note is
`docs/operating-notes.md`. `supervisor.sh` passes
these flags by default (`SOAKD_FLAGS`). Both engines run the same way, so
the twin comparison stays fair.

Reason: with SQLite's default auto-checkpoint on the writers, immu-sqlite's
insert p99 under 4 writers was 527–1,285 ms. With the separate
checkpointer it is 7–9 ms, against 6 ms for plain SQLite (`docs/bench-results.md`,
"Phase 6: P6-2 diagnosis"). A soak run with the default
(`SOAKD_FLAGS=""`) is a separate, labelled measurement, not S1 or S2.

`temp_store = MEMORY` (plan-changes 45 step 1) was accepted on 2026-11-16
as a recommendation for applications, but S1 keeps `temp_store` at its
default so its results compare with the pilot. An absolute p99 bound
(44 step 4) is not decided.

Smoke check, 2026-11-16:
`bench/soak/supervisor.sh build/soak/p44-smoke oltp 0 -duration-min 4 -crash-mean-min 1 -checkpoint-min 2 -twin`.
- Exit 0. 3 kills of `soakd`, each restarted with `-resume`.
- Both oracle checkpoints clean. The verifier checked 264 proofs and rejected 0.
- Both `soakd` processes reported `autockpt=0 checkpointer_ms=1000`, with
  237 passive checkpoints (8 ms average) in the main process.
- `metrics.py --status` raised ALERTs. Neither says anything about the
  extension:
  - **Overhead vs twin.** Without `-rate`, the supervisor runs both engines
    unpaced, at the same time, on the same disk, so they compete for
    fsyncs.
  - **Memory slope.** Three samples from a 4-minute run are too few.
- **S1 and S2 must therefore set the rate.** Run them with
  `SOAKD_FLAGS="-autockpt 0 -checkpointer 1000 -rate 16"`: 16 tx/s per
  writer, which is 70% of the pilot's sustained rate.

## 12. Replica mode and the S1 command (planner, 2026-11-16)

**Replica database.** `supervisor.sh -replica PORT` creates the database
`soak` with replica=true by itself, through `oracle -create-replica`
(immudb's Go client, as `tests/ship-conformance/e2e_test.go` does). Port
3340 is used by the pharmacy example, so soak runs use 3350.

**Replica smoke run.**
`SOAKD_FLAGS="-autockpt 0 -checkpointer 1000 -rate 16" bench/soak/supervisor.sh build/soak/rep-smoke oltp 0 -replica 3350 -twin -duration-min 5 -crash-mean-min 2 -ship-crash-mean-min 1 -checkpoint-min 2`
- Exit 0, with 2 `kill -9`s of soakd and 4 of immu-ship, each one
  restarted.
- immu-ship resumed every time and ended at lag 0 (replica head tx 18,680
  = file head).
- 3 checkpoints, all clean. Every replica Alh up to the replica head
  equals `immu_tx_alh` (7,443, 14,921 and 18,680 compared). In the 1,000
  `VerifyRow` samples per checkpoint, 875–888 verified and the rest were
  absent: deleted rows or rows not yet replicated. None failed.
- The verifier checked 331 proofs and rejected 0.

**Rate.** At `-rate 16` the immu engine's insert p99 was 2–10 s, against
0.1–0.4 s for the twin. The latency was measured from the scheduled start,
and both engines and the immudb replica fsync on the same disk, so the
16 tx/s per writer measured in the pilot is not sustainable here. At
`-rate 8` (3 minutes, same setup), the insert p99 per 10 s was 77–130 ms
for immu-sqlite and 53–87 ms for plain SQLite, and both checkpoints were
clean. S1 therefore runs at 8 tx/s per writer: 32 tx/s per engine, about
2.8 M transactions a day. That is 19 M in 7 days for S2, above the 10 M
target.

**Verify timings.** The verifier writes `verify_us`, one value per
`immu_verify_*` call. The proof-cost criterion in `metrics.py` now uses
those values together with soakd's prove timings, and can pass.

**S1 command:**
```
SOAKD_FLAGS="-autockpt 0 -checkpointer 1000 -rate 8" \
  bench/soak/supervisor.sh build/soak/S1 oltp 24 -replica 3350 -twin -seed 1
```
The crash, ship-crash and checkpoint intervals are the defaults: 20, 120
and 60 minutes.
