<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Overnight run, 18 Nov 2026

The full `make test`, followed by 8 h of `bench/overnight/overnight.mjs` (SQLite and
immu-sqlite, no immudb in the overnight part). It ran on the owner's Mac (Apple
silicon, macOS) from 01:28 to 09:34 CET, and immu-monitor watched every job.

## Summary

- **`make test` passed** (exit 0, 01:28–01:30 CET). That includes the immudb gates and
  `immudb-verify: 19755 checks, 0 failures`.
- **The overnight run had no failures: 65 of 65 jobs passed** over 4 full rounds and
  part of a fifth.
  - **Contract.** It held exactly in every stress job: ledger growth equalled commits.
    In the crash jobs it stayed within [commits, commits + uncertain], with 24 kill -9
    per job.
  - **Checks.** `immu_audit` and `immu_check` were empty and `integrity_check` was ok
    in every job.
  - **Proofs.** About 4,700 proofs verified per job, and about 9,400 with two
    publishers (w16-note).
  - **Oversize.** The 1,025-entry transaction was refused every time.
  - **Soak.** The soakd verifier checked 537–540 states per job: 0 rejected, 0
    violations, 0 backwards. That covers 8 soak jobs, each with exactly 3 kill -9
    restarts.
  - **Suites.** `make test-core` passed 5 of 5 times; `make sanitize` passed 1 of 1.
- **The monitor's SQLITE_BUSY count now matches the drivers' exactly.** It agreed in
  all 23 jobs that had busy errors (for example w8-note-batch: 215 and 215). On 16 Nov
  it was about a quarter. This confirms the fix in e3560a4.
- **Throughput dropped 15–40 % in some jobs from about 07:30 CET.** In the same window,
  fsync spikes appeared: commit max went from 13–47 ms to 0.4–0.8 s. Two other Claude
  sessions on the same machine were active then (see "Slower jobs after 07:30").
  Nothing points to the extension: all checks stayed clean. The numbers from that
  window are not used for comparisons below.
- **The bottleneck pattern is the same as on 16–17 Nov.** Both behaviours below are
  already in plan-change 47 and the operating notes.
  - With unpaced writers the WAL grows past the 64 MiB bound: 0.6–1.1 GiB, and up to
    10 GiB with 50-row batches.
  - Several writers produce 10.7 s lock waits.

## What ran

```sh
make test                                                   # 01:28-01:30 CET, exit 0
node bench/overnight/overnight.mjs --hours 8 --out build/overnight/2026-11-18-night
                                                            # 01:30-09:34 CET, "overnight: done", exit 0
```

**Tree.** Commit a1d7ef1. `build/overnight/2026-11-18-night/provenance.txt` records the
commit and the working tree. The only uncommitted files were the beads_rust trial
files under `docs/trials/` and `docs/use-cases.html`, and no test reads them.

**Jobs.** The jobs per round are the same as on 16–17 Nov (`docs/overnight-2026-11-16.md`,
"What ran"):
- `make test-core`;
- `make sanitize`, in round 1 only;
- the 11 `monitor/stress.mjs` scenarios, 8 minutes each;
- `soakd` oltp and mixed-16, 8 minutes each, with three kill -9 and resume, and the C
  verifier running alongside.

The run did rounds 1–4 completely. Round 5 did `make test-core` and the first 7 stress
scenarios before the deadline.

**Checkpoint setup.** The stress harness still uses a 10 s busy timeout for the RESTART
checkpoint (the `--ckpt-timeout` default) and no writer pause. These are the old
settings, not the ones measured in a1d7ef1 (plan-change 47 items 2 and 3). The run
therefore measures the same setup as 16–17 Nov.

## Results per job

| Job | Runs | Pass | Evidence |
| --- | ---: | ---: | --- |
| make test (full, once) | 1 | 1 | `make test exit=0`; `immudb-verify: 19755 checks, 0 failures`; `test_verify: 119238 checks, 0 failures`; `test_index: 12374 checks`; `vtx-negative: 14910 checks, 0 failures`; Go ship tests PASS (`TestE2E`, `TestNoImmudbDependency`) |
| make test-core | 5 | 5 | each ends `test-core: passed (immudb comparisons skipped; make test runs them)`; `check_symbols: ok (51 exported symbols ...)` |
| make sanitize | 1 | 1 | `sanitize: ASan+UBSan clean` |
| stress, 9 non-crash scenarios with the extension | 41 | 41 | contract exact (e.g. w1-note: ledger grew 85,100 = 85,100 commits; w4-note 84,885 = 84,885); audit 0, immu_check 0, integrity ok; 4,539–4,708 proofs (9,329–9,432 in w16-note) |
| stress crash | 5 | 5 | 24 kill -9 each; ledger growth within the bound (e.g. 53,575 in [53,575, 53,603]) |
| stress oversize | 4 | 4 | refused with "immu: transaction would exceed 1024 entries; commit smaller transactions" |
| stress plain (plain SQLite) | 4 | 4 | integrity ok (no ledger to check) |
| soakd oltp / mixed-16 | 8 | 8 | verifier "50 cycles, checked 537–540, rejected 0, violations 0, backwards 0" in all 8; 3 kills each |

Logs: `build/overnight/2026-11-18-night/<round>-<job>/` (stress.log or make.log,
result.json, rec/report.md), plus `results.jsonl` and `summary.md`. Databases from
passing jobs were deleted. The folder is 23 MB.

## Bottlenecks per scenario

The figures are from rounds 1–3 only, which ran on a quiet machine. Each cell is the
range over those 3 runs. "Lock p99" is the median second's p99 as the monitor reports
it. RESTARTs are the stress driver's count of RESTART checkpoints that succeeded or
returned BUSY.

| Scenario | tx/s | 16–17 Nov tx/s | Lock max | WAL in use max | Ckpt p99 max | RESTART ok/busy | Pages/commit | SQLITE_BUSY |
| --- | ---: | ---: | ---: | ---: | ---: | --- | ---: | ---: |
| w1-note | 176–178 | 164–165 | 0.1–0.2 s | 558–947 MiB | 10.7 s | 35–42 / 15–16 | 26.5 | 0 |
| w4-note | 176–178 | 173–179 | 10.7 s | 605–968 MiB | 10.7–10.8 s | 32–43 / 13–14 | 26.5 | 60–73 |
| w4-default | 100–103 | 95–104 | 7.4–8.3 s | 47–59 MiB | – | 0 / 0 | 12–15 | 0 |
| w8-note-batch | 108–109 | 114–120 | 10.8 s | 5.0–10.0 GiB | 11.0–11.3 s | 27–31 / 25–27 | 228 | 210–223 |
| w16-note | 140–143 | 146–148 | 5.2–5.5 s | 81–85 MiB | 0.9–1.2 s | 108–110 / 0 | 28 | 0 |
| long-reader | 137–139 | 155–157 | 10.7 s | 803–1,137 MiB | 10.7–10.8 s | 21–37 / 16–23 | 35 | 20–25 |
| crash | 110–112 | 106–109 | 0.8–1.1 s | 75–78 MiB | 0.1–0.7 s | 50–84 / 0 | 28.7 | 0 |
| schema | 60 | 60 | 0.05–0.7 s | 71 MiB | 0.05–0.1 s | 32–37 / 0 | 28 | 0 |
| noindex | 198–199 | 197–207 | 10.7 s | 210–339 MiB | 10.7 s | 27–34 / 5–9 | 10.0 | 58–65 |
| plain | 216–217 | 224–225 | 10.7 s | 71–129 MiB | 5.2–10.7 s | 7–8 / 1–5 | 1.3 | 50–66 |
| oversize | 40 | 40 | 0.05–0.1 s | 65–69 MiB | 0.04 s | 2–12 / 0 | 27 | 0 |
| soakd oltp | 32 | 32 | – | 68–72 MiB | – | – | 53–58 | – |
| soakd mixed-16 | 123–124 | 123–124 | – | 183–370 MiB | – | – | 59–61 | – |

What the numbers say:

1. **Nothing new about the extension.** Every check is as clean as on 16–17 Nov. The
   conclusions of that report still hold with these numbers:
   - the WAL bound holds only under paced load;
   - lock waits come from writers competing, not from the ledger;
   - one writer is about as fast as four;
   - the index costs 27 vs 10 pages per commit, so with the index throughput is
     0.82× plain SQLite and 0.91× without it.
2. **Throughput against 16–17 Nov:**
   - w1-note: +7 %;
   - long-reader: −11 %;
   - w8-note-batch: −7 %;
   - plain: −3 %;
   - the others: within ±3 %.

   `src/` has not changed between the two runs. `monitor/stress.mjs` gained extra
   instrumentation in a1d7ef1 (lock-wait and RESTART timing), and the monitor changed
   in e3560a4. Neither has been measured in isolation. Treat differences of this size
   as run-to-run and harness variance, not as a regression.
3. **The monitor's lock-wait p99 is not comparable with 16–17 Nov.** w4-note shows
   6.0–9.8 s now against 0.5 ms–2.2 s then, with the same lock max (10.7 s) and similar
   BUSY counts (60–73 vs 55–65). The monitor was changed in e3560a4 to keep blocked
   connections in the lock statistics, which moves the p99. The driver's own figures
   (lock max, BUSY) are unchanged.

## Slower jobs after 07:30 CET

From round 4 w16-note (finished 07:30 CET) to the end, several jobs were slower than in
rounds 1–3:

| Job | Rounds 1–3 tx/s | Rounds 4–5 tx/s | Commit max, rounds 1–3 | Commit max, rounds 4–5 |
| --- | ---: | ---: | ---: | ---: |
| long-reader | 137–139 | 91–93 | 16–443 ms | 78–360 ms |
| crash | 110–112 | 66, 104 | 17–431 ms | 54–118 ms |
| noindex | 198–199 | 137 | 15–59 ms | 78 ms |
| plain | 216–217 | 174 | 13–15 ms | 518 ms |
| w4-note (round 5) | 176–178 | 106 | 15–29 ms | 176 ms |
| w4-default (round 5) | 100–103 | 68 | 45–47 ms | 789 ms |

**Ruled out:**
- The disk was 7 % full and the run's folder is 23 MB.
- `pmset` shows no sleep or wake in the window.

**What coincides:**
- The beads_rust trial session was active until 09:23
  CET. It had been compiling and running a release `cargo test` earlier in the night.
- The Phase 0 session was active until 07:22 CET.
- Commit max (one durable fsync) rose to 0.4–0.8 s, which points to competing disk or
  CPU load rather than to the extension.

The cause is not proven: the run does not record other processes' load. The contract,
audit, integrity and proof checks were unaffected.

## immu-monitor: caught, missed, false

**Caught.** In every unpaced job the monitor raised:
- the WAL above the bound: crit above 256 MiB, warn above 80 MiB;
- lock waits, with the linked cause "as long as the slowest checkpoint" in the jobs
  where the two match;
- the SQLITE_BUSY rate;
- the open transaction in long-reader ("A transaction has been open for N s");
- automatic checkpoints still on in w4-default (a settings warning, which is correct
  for that scenario).

**Exact.** SQLITE_BUSY matched the drivers in all 23 jobs that had any (e3560a4).

**False:**
- The startup alerts of 16–17 Nov (missing file, ledger unreadable) did not appear.
- The noisiest finding is "N connections have sent nothing for over 2.5 s": 9,550
  warn-seconds over all jobs, including the paced schema jobs.
  - In the unpaced jobs these connections are writers blocked on the lock, which the
    monitor now lists on purpose (e3560a4).
  - In schema they are writers idle between paced commits plus the `immu_alter`
    pauses. That is a false warning for a paced application.

## Recommendations

1. **Harness.** Run the stress scenarios with the settings the operating notes now
   recommend: `--ckpt-timeout 250`, and `--pause-above 256` for the single-writer
   scenarios. The overnight run then tests the recommended setup instead of the old
   one. This is a change to `bench/overnight/overnight.mjs` only.
2. **Monitor.** Do not warn about a silent connection when its writes are paced. For
   example, warn only while another connection holds or waits for the write lock, or
   when the silence exceeds the connection's own usual commit gap.
3. **Harness.** Record the machine's load (load average, and other processes' disk and
   CPU time) every minute, so that a slow window like 07:30–09:30 can be attributed.
4. Carried over from 16–17 Nov and still open: run `w1-note` paced at its measured
   capacity, to find the highest rate at which the 64 MiB bound holds.

