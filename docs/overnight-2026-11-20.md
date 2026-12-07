<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Overnight run, 20 Nov 2026

The follow-up recommended in [overnight-2026-11-19.md](overnight-2026-11-19.md). It is
the same run with one more change: long-reader and w8-note-batch now also pause their
writers while the WAL is above 256 MiB, as w1-note already did.

- Harness: 93bda37, run with `--pause-scenarios w1-note,long-reader,w8-note-batch`.
  Every stress scenario still gets `--ckpt-timeout 250`.
- Machine: the owner's Mac (Apple silicon, macOS), under `caffeinate -is`.
- Time: 01:30 to 09:41 CET, run by `build/overnight/2026-11-20-night/run.sh`.
- Order: `make loadable`, `make test`, then the 8 h harness.
- Output: `build/overnight/2026-11-20-night/`.
- **Code: commit da30000, which is not the code of the two earlier nights.** Plan-change
  52 step 3 (group commit) changed `src/` on the evening of 19 Nov. The stress and soak
  drivers never switch group commit on. They do run the code it added to every ledgered
  write and publication: the `required_features` check. Differences between this night
  and 19 Nov therefore mix two causes, the extra pausing and the new code.

## Summary

- **`make test` passed** (exit 0). That includes `make group-commit` (new in da30000).
  - `immudb-verify: 19757 checks, 0 failures`; its `claims-negative` part was 1,349
    this time. That count varies from run to run (see the 19 Nov report).
  - `test_verify: 119238 checks, 0 failures`.
  - `test_index: 12419 checks, 0 failures`; it was 12,374 before da30000.
  - The Go ship tests passed.
- **The overnight run: 63 of 64 jobs passed.**
- **The one failure was the harness's timing, not the database.**
  - Job: `soakd mixed-16`, round 1.
  - Each soakd job kills the driver three times at random moments and must end with
    a clean run. The harness only starts that clean run when at least 15 s are left.
  - The third kill landed about 13 s before the end (03:23:43; the job ended at
    03:23:56). So the last exit was SIGKILL, and the "last run exited 0" criterion
    failed.
  - Everything else in that job was clean:
    - integrity ok, `immu_audit` 0, `immu_check` 0;
    - the verifier checked 529 states with 0 rejected, 0 violations, 0 backwards.
  - Afterwards I resumed a copy of the killed database with soakd for 30 s (exit 0,
    3,528 transactions, 0 errors). The verifier then checked it again (0 rejected,
    trusted tx 57,513 to 61,040), and integrity, audit and check were clean.
  - **Fix:** the random kill time is clamped so that at least 10 s remain, but a
    resume needs 15 s. The harness should not arm a kill when less than about 90 s
    are left. That fix has not been made (see Recommendations).
- **All other checks passed:**
  - **Contract.** It held exactly in all 50 stress jobs. The crash jobs stayed within
    [commits, commits + uncertain], with 24 kill -9 each.
  - **Checks.** `immu_audit` and `immu_check` were empty and integrity was ok.
  - **Proofs.** 4,687–9,456 verified per job.
  - **Oversize.** The oversize transaction was refused every time.
  - **Soak.** The other 7 soakd jobs passed: 0 rejected, 3 kills each.
  - **Suites.** `make test-core` passed 5 of 5; `make sanitize` 1 of 1.
- **The monitor's busy count matched the drivers' in 27 of 28 jobs.** In the other,
  w8-note-batch round 3, the monitor reported 148.2 against 147. That is the same
  fractional-count artefact as one job on 18 Nov (63.9 against 64), not a missed event.
- **Pausing bounded the WAL in both new scenarios:**

  | Scenario | WAL max 19 Nov | WAL max 20 Nov | tx/s 19 → 20 | Critical s/job 19 → 20 |
  | --- | ---: | ---: | --- | --- |
  | long-reader | 1.0–3.4 GiB | 282–292 MiB | 156.0 → 141.4 (−9 %) | 329 → 211 |
  | w8-note-batch | 8.5–12.8 GiB | 538–633 MiB | 108.2 → 126.0 (+16 %) | 501 → 502 |

  - **long-reader** now stays near the threshold, like w1-note. It pays about 9 % in
    throughput.
  - **w8-note-batch** overshoots the threshold by up to 2.5×, because 8 writers commit
    50-row batches within the 1 s between checkpointer ticks. It is still 15–20 times
    smaller than without the pause, and throughput went up rather than down. That
    rise may come partly from the new code or from machine variance: w4-default, which
    pauses nothing and has no checkpointer, also went from 98 to 144 tx/s.
- **Lock waits did not change.** They stayed at 10.6–10.8 s in every scenario with
  several unpaced writers, as expected: they come from the writers' 10 s busy timeout.
- **The monitor's "critical" time for w8-note-batch stayed at about 500 s of 480 s** (it
  counts overlapping findings). A 600 MiB WAL is still far above the 64 MiB bound.

## Stress jobs: 19 Nov against 20 Nov

Median tx/s, worst value over all rounds otherwise. Busy errors are the mean per job.
The marked rows are the scenarios whose settings changed.

| Scenario | tx/s 19 | tx/s 20 | WAL max 19 | WAL max 20 | Ckpt p99 max 19 | Ckpt p99 max 20 | Commit max 19 | Commit max 20 | Lock max 19 | Lock max 20 | Busy/job 19 | Busy/job 20 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| w1-note (pause both nights) | 168.1 | 177.3 | 284 MiB | 276 MiB | 397 ms | 388 ms | 122 ms | 47 ms | 123 ms | 139 ms | 0 | 0 |
| w4-note | 167.6 | 176.4 | 688 MiB | 595 MiB | 389 ms | 394 ms | 47 ms | 37 ms | 10.7 s | 10.7 s | 57 | 60 |
| w4-default | 98.2 | 144.1 | 53 MiB | 40 MiB | – | – | 139 ms | 104 ms | 10.6 s | 10.7 s | 0 | 1 |
| **w8-note-batch (pause new)** | 108.2 | 126.0 | 12.8 GiB | 633 MiB | 922 ms | 894 ms | 49 ms | 444 ms | 10.8 s | 10.8 s | 209 | 141 |
| w16-note | 133.4 | 140.9 | 101 MiB | 90 MiB | 366 ms | 340 ms | 85 ms | 431 ms | 7.8 s | 6.5 s | 0 | 0 |
| **long-reader (pause new)** | 156.0 | 141.4 | 3.4 GiB | 292 MiB | 432 ms | 427 ms | 36 ms | 145 ms | 10.6 s | 10.7 s | 20 | 14 |
| crash | 107.5 | 111.7 | 77 MiB | 84 MiB | 331 ms | 384 ms | 70 ms | 445 ms | 1.2 s | 1.2 s | 0 | 0 |
| schema | 59.9 | 59.9 | 71 MiB | 68 MiB | 303 ms | 201 ms | 441 ms | 416 ms | 676 ms | 594 ms | 0 | 0 |
| noindex | 189.4 | 190.3 | 252 MiB | 339 MiB | 350 ms | 347 ms | 87 ms | 55 ms | 10.7 s | 10.7 s | 56 | 61 |
| plain (no ledger) | 209.1 | 210.7 | 89 MiB | 89 MiB | 332 ms | 331 ms | 127 ms | 44 ms | 10.7 s | 10.6 s | 56 | 56 |
| oversize | 40.0 | 39.9 | 67 MiB | 64 MiB | 41 ms | 34 ms | 420 ms | 15 ms | 501 ms | 80 ms | 0 | 0 |

Throughput was 5–9 % higher this night in w1-note, w4-note and w16-note, and 47 %
higher in w4-default. Those scenarios had the same settings on both nights. So this
night's numbers are not directly comparable with 19 Nov: either the new code or the
machine was faster. A single night cannot tell which. The rate-limited scenarios
(schema, oversize) and plain, which does not load the extension, changed by under 1 %.

Commit max rose to 0.43–0.44 s in w8-note-batch, w16-note and crash. Single spikes
like these appeared on 18 Nov too and did not repeat across rounds.

## WAL per round, the scenarios that now pause

| Scenario | Night | Round 1 | Round 2 | Round 3 | Round 4 | Round 5 |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| long-reader | 19 Nov | 1,135 MiB | 1,192 MiB | 1,545 MiB | 1,043 MiB | 3,487 MiB |
| long-reader | 20 Nov | 282 MiB | 290 MiB | 292 MiB | 286 MiB | 286 MiB |
| w8-note-batch | 19 Nov | 11,849 MiB | 9,596 MiB | 8,656 MiB | 13,124 MiB | 11,608 MiB |
| w8-note-batch | 20 Nov | 624 MiB | 633 MiB | 567 MiB | 577 MiB | 538 MiB |

## Recommendations

1. **Fix the soak kill timing in the harness.** Do not arm a kill when less than about
   90 s of the job are left, so every soakd job ends with a clean run. This is a
   one-line change in `bench/overnight/overnight.mjs`. The C driver and the extension
   need no change.
2. **Keep pausing for long-reader and w8-note-batch.** It bounds their WAL at a cost of
   at most 9 % in throughput. With 50-row batches the WAL overshoots the threshold. If
   the bound matters there, check WAL size more often than once a second while writers
   are active.
3. **Separate the new code from machine variance.** Before using this night's
   throughput as a baseline, run the plain and w4-default scenarios on a1d7ef1 and
   da30000 back to back. Group commit's own benchmark is plan-change 52's business,
   not this run's.
4. **Still open from 18 and 19 Nov:**
   - record machine load every minute;
   - stop the monitor's silent-connection warning for paced writes;
   - run a paced w1-note capacity test;
   - try a pause threshold near 64 MiB.

## Not tested

- Group commit itself: the drivers never switch it on. This run only covers the
  default path of the new code.
- immudb outside `make test`.
- Machine load.
- Pause thresholds other than 256 MiB.
- Linux.
