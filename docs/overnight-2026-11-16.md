<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Overnight stress run, 16–17 Nov 2026

SQLite and immu-sqlite only, without immudb or Go. About 9 h on the owner's
Mac (Apple silicon, macOS), every job watched by immu-monitor.

## Summary

- **No extension failure in 73 jobs.** All 71 jobs with a working harness
  passed. The other 2 FAILs were a bug in the harness (below).
  - The contract held exactly in every stress job.
  - `immu_audit` and `immu_check` were empty and `integrity_check` ok
    everywhere.
  - About 4,700 proofs verified per job (9,400 with two publishers).
  - A transaction over 1,024 entries was refused every time.
  - The soakd verifier rejected nothing across 8 soak jobs and their kill -9
    restarts.
  - `make test-core` passed 6 of 6 times; `make sanitize` passed 2 of 2.
- **The 64 MiB WAL bound from the operating notes (§2) holds only under
  paced load.**
  - Paced, it holds: 66–92 MiB, checkpoint p99 at most 1.2 s.
  - With writers running flat out, the WAL in use reached 0.45–1.3 GiB, and
    8.7 GiB with 50-row transactions.
  - Each RESTART checkpoint then waits about 10.7 s: the checkpointer's whole
    10 s busy timeout.
- **Several writers flat out on one file get long lock waits and SQLITE_BUSY,
  for little extra throughput.**
  - 4 writers vs 1 writer: 175 vs 165 tx/s.
  - The longest lock wait is 10.6 s vs 0.3 s.
  - The driver counted 41–207 SQLITE_BUSY errors per 8-minute job (none with
    one writer).
  - Plain SQLite with 4 writers shows the same 10.6 s waits, so this is
    SQLite's lock handling, not the extension.
- **The monitor caught every bottleneck.** It also raised two false alerts,
  both at startup; one is fixed. It undercounts SQLITE_BUSY, and one of its
  messages blames a long reader when there is none (details below).

## What ran

`bench/overnight/overnight.mjs` (commit f00bada, fixed in ab9165f):

```sh
node bench/overnight/overnight.mjs --hours 9   --minutes-per-scenario 8 --out build/overnight/2026-11-16-night     # 22:17-00:41 CET, stopped
node bench/overnight/overnight.mjs --hours 6.5 --minutes-per-scenario 8 --out build/overnight/2026-11-16-night-b   # 00:41-07:14 CET, "overnight: done"
```

Each round ran these jobs, in this order:

1. `make test-core`;
2. `make sanitize` (round 1 only);
3. the 11 `monitor/stress.mjs` scenarios, 8 min each;
4. `soakd` with the oltp and mixed-16 profiles, 8 min each, killed with
   kill -9 three times and resumed, with the C verifier running alongside.

The first run did 1 round plus part of round 2. The restarted run did 3
rounds plus part of round 4. Every job recorded the monitor (`--record`),
which wrote `rec/report.md` in its folder.

Stress setup:

- each writer has a separate connection and inserts N rows per transaction;
- busy_timeout 10000 and `synchronous=FULL`;
- "note" means the operating notes' setup: `wal_autocheckpoint=0`, plus a
  checkpointer that runs PASSIVE every second and RESTART above 64 MiB;
- "unpaced" means writers commit as fast as they can.

## Results per job

| Job | Runs | Pass | Evidence |
| --- | ---: | ---: | --- |
| make test-core | 6 | 6 | each ends `test-core: passed (immudb comparisons skipped; make test runs them)`; `test_verify: 119238 checks, 0 failures`; hooks 85 passed / 0 failed; dataversion 83 / 0; `check_symbols: ok (51 exported symbols ...)` |
| make sanitize | 2 | 2 | `sanitize: ASan+UBSan clean`; `test_p256 ... 167592 checks, 0 failures` |
| stress (11 scenarios) | 57 | 57 | contract exact (e.g. w4-note: ledger grew 79,140 = 79,140 commits); audit 0, immu_check 0, integrity ok; about 4,700 proofs each |
| stress crash | 5 | 5 | 24 kill -9 per job; ledger growth within [commits, commits + uncertain] (e.g. 51,238 in [51,238, 51,264]) |
| stress oversize | 4 | 4 | the oversized transaction was refused: "transaction would exceed 1024 entries" |
| soakd oltp / mixed-16 | 8 | 6 | verifier 537–540 checked, 0 rejected, 0 violations, 0 backwards in all 8; the 2 FAILs are below |

Logs: `build/overnight/2026-11-16-night{,-b}/<round>-<job>/` (make.log,
result.json, rec/report.md). Databases from passing jobs were deleted.

### The two failures (harness bug, fixed)

- **Jobs:** `soakd oltp` and `soakd mixed-16`, round 1 of the first run.
- **Evidence:**
  - All of the extension's checks were clean: verifier 517/518 checked, 0
    rejected; integrity ok; audit 0; check 0.
  - The verdict failed only because the last soakd exit was SIGKILL instead
    of 0.
  - There were 12 and 9 kills instead of the 3 planned.
- **Cause:**
  - After the third kill the harness set the kill timer to `Infinity`.
  - Node treats any `setTimeout` delay above 2^31−1 ms as 1 ms. The tab
    showed TimeoutOverflowWarning, and a repro fired after 4 ms.
  - So every resumed soakd was killed at once, and the soak did almost
    nothing after its third kill.
- **Fix:** ab9165f stops arming the timer after the third kill. In the
  restarted run, all 6 soakd jobs passed with exactly 3 kills each.

## Bottlenecks per scenario

Ranges cover all runs of a scenario; lock-wait p99 is the median second's p99.
RESTARTs are counted in run b, round 3. SQLITE_BUSY is the driver's error
count per 8-minute job.

| Scenario | Setup | tx/s | Lock p99 | Lock max | WAL in use max | Ckpt p99 max | RESTARTs | Pages/commit | SQLITE_BUSY |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| w1-note | 1 writer, unpaced | 164–165 | 0.04 ms | 0.1–0.3 s | 517–762 MiB | 10.7 s | 39 | 29.7 | 0 |
| w4-note | 4 writers, unpaced | 173–179 | 0.5 ms–2.2 s | 10.6–10.7 s | 448–1,071 MiB | 10.7 s | 45 | 26–27 | 55–65 |
| w4-default | 4 writers, SQLite default checkpoints | 95–104 | 1.6–1.9 s | 4.6–9.1 s | 53–85 MiB | – | 188 | 12–18 | 0 |
| w8-note-batch | 8 writers, 50 rows/tx | 114–120 | 10.7 s | 10.8–10.9 s | 5.7–8.7 GiB | 11.0–11.7 s | 39 | 265–278 | 196–207 |
| w16-note | 16 writers, 20 tx/s each | 146–148 | 2.1–2.2 s | 5.1–6.4 s | 79–92 MiB | 0.3–1.2 s | 96 | 25–26 | 0 |
| long-reader | 2 writers, 20 s reads | 155–157 | 0.05 ms | 10.6–10.7 s | 949–1,331 MiB | 10.7 s | 29 | 41 | 25–30 |
| crash | 4 writers, 30 tx/s, kill every 20 s | 106–109 | 161–178 ms | 0.8–1.5 s | 76–77 MiB | 0.15–0.74 s | 79 | 28 | 0 |
| schema | 2 writers, `immu_alter` every 30 s | 60 | 5–12 ms | 79–155 ms | 70–71 MiB | 48–51 ms | 54 | 28 | 0 |
| noindex | 4 writers, unpaced, index off | 197–207 | 0.2 ms–1.2 s | 10.6–10.7 s | 184–289 MiB | 10.6–10.7 s | 35 | 9.2–9.7 | 41–60 |
| plain | 4 writers, unpaced, plain SQLite | 224–225 | 21 ms–1.0 s | 10.6 s | 75–88 MiB | 9.6–10.6 s | 8 | 1.4 | 46–47 |
| oversize | 2 writers, 20 tx/s | 40 | 4–12 ms | 76–110 ms | 66–67 MiB | 37–40 ms | 86 | 27 | 0 |
| soakd oltp | C driver, rate 8 | 32 | – | – | 68–78 MiB | – | – | 54–57 | – |
| soakd mixed-16 | C driver, 16 workers | 123–124 | – | – | 166–269 MiB | – | – | 58–61 | – |

What the numbers say:

1. **The WAL bound holds only while the checkpointer gets time.**
   - Paced scenarios (w16-note, crash, schema, oversize) stay at 66–92 MiB
     with checkpoint p99 at most 1.2 s, even with 16 writers.
   - With unpaced writers, every RESTART above the bound waits out the
     checkpointer's 10 s busy timeout, and checkpoint p99 reaches 10.7 s.
     In the meantime the WAL grows at the write rate: w4-note writes about
     8.7 GiB of WAL in 8 minutes, about 18 MiB/s.
   - With a 20 s reader (long-reader), RESTART cannot pass the reader, as
     the notes already warn.
   - The C soak driver shows the same with 16 workers: 269 MiB.
   - The notes say "its effect is not measured yet"; this run measures it.
2. **Long lock waits come from contention between writers, not from the
   ledger.**
   - One writer never waits more than 0.3 s, even though RESTART is
     constantly waiting in the background.
   - With 4 unpaced writers the longest wait is 10.6 s, the busy timeout,
     with immu-sqlite and with plain SQLite alike. SQLite's busy handler
     polls with back-off rather than queueing writers, so a writer can lose
     every attempt until it times out with SQLITE_BUSY.
   - Whether the RESTART checkpoint adds to these waits was measured on
     2026-11-17 (`docs/phase6-results.md`). It does not: with RESTART capped
     at 0.3 s the longest wait stays at 10.5 s. Both numbers equal a 10 s
     busy timeout, which is why they matched.
3. **One writer is nearly as fast as four.**
   - Throughput: 165 vs 175 tx/s.
   - Lock wait p99: 0.04 ms vs up to 2.2 s.
   - SQLITE_BUSY errors: 0 vs about 60 per job.
   - This supports §3 of the operating notes (one writer with a queue).
4. **The cost of SQLite's default checkpoints.**
   - w4-default keeps the WAL inside the bound (53–85 MiB).
   - It costs 40 % of throughput (100 vs 175 tx/s) and puts lock p99 at
     1.6–1.9 s all the time.
   - This confirms §2's reason for a separate checkpointer.
5. **The current-value index's write cost** (4 unpaced writers):
   - Pages per commit: 27 with the index, 9.4 without, 1.4 for plain SQLite.
   - Throughput relative to plain SQLite: 0.78× with the index, 0.90×
     without.
   - This is consistent with §5 and plan-change 45.

## immu-monitor: caught, missed, false

**Caught.** In every unpaced job:

- the WAL above the bound: crit above 256 MiB, warn above 80 MiB;
- lock wait at warn and crit;
- SQLITE_BUSY errors.

There were no alarms in the paced jobs (0–3 critical seconds, all of them
startup noise). The WAL figures matched the drivers' own figures.

**False:**

- **Fixed:** "`stress.db` does not exist" was a 1 s crit at the start of
  every stress job, because the monitor starts before the app creates the
  file. It became the "top finding" for quiet jobs. Since ab9165f, a missing
  file within the first 15 s is an info item ("Waiting for ... to appear"),
  and crit after that. Checked on a scratch database (ports 7090/7091):
  info at 3 s, crit at 17 s. 0 occurrences in run b.
- **Fixed after the run:** "Could not read the ledger: unable to open
  database file", a 1 s warn at startup in 42 of 53 run-b jobs. It is the
  same race, on the ledger read; it is now an info item in the first 15 s.

**Missed or mis-stated (fixed after the run, commit below):**

- **SQLITE_BUSY is undercounted.** The probe totals were 12–54 per job; the
  drivers counted 41–207.
- **The WAL crit blames a reader.** Its mascot line says "Somebody is
  holding a read open." In w1-note and w4-note no reader is long-lived:
  RESTART waits for the writers' turnover. The text should name both causes,
  or pick one from the probe's longest open transaction.
- **No link between checkpoint and lock wait.** When the longest lock wait
  equals the checkpoint duration, a finding could say the checkpoint is the
  likely cause.

## Monitor and harness changes overnight

`git log --oneline f00bada..` (local, not pushed):

- ab9165f Overnight harness: no 1 ms kill after the third soakd kill;
  monitor: missing file in the first 15 s is waiting, not crit

## Recommendations

1. **Operating notes §2:** plan-change 47 in `docs/plan-changes.md`
   (proposed, not applied).
   - Record that the bound holds only under paced load, with the numbers
     above.
   - Give the checkpointer a short busy timeout for RESTART, retried on the
     next tick.
   - Add back-pressure in the single writer when the WAL in use exceeds 4×
     the bound.
   - The last two are not measured; they should be measured with the same
     scenarios before they are accepted.
2. **Operating notes §3:** quote the one-writer numbers (165 vs 175 tx/s, 0
   vs about 60 SQLITE_BUSY per job). Applications with several writers must
   retry SQLITE_BUSY.
3. **Monitor:** done after the run. A 2-minute w4-note check on ports
   7090/7091 shows SQLITE_BUSY 14 in the monitor and 14 in the driver
   (overnight: about a quarter). The WAL alert names the slow checkpoint, and
   the lock-wait alert links to it. Blocked connections stay listed as silent.
4. **Harness:** run the next overnight run with `w1-note` paced at its
   measured capacity, to find the highest rate at which the 64 MiB bound
   still holds.
