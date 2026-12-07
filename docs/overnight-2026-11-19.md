<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Overnight run, 19 Nov 2026

The same run as on 18 Nov ([overnight-2026-11-18.md](overnight-2026-11-18.md)), with
one change: the stress jobs now use the checkpoint settings the operating notes
recommend (bb8d85f). Every stress scenario got `--ckpt-timeout 250`, the busy timeout
of the RESTART checkpoint in ms; on 18 Nov it was 10000. The single-writer scenario
w1-note also got `--pause-above 256`, which pauses the writer while the WAL is above
256 MiB until a RESTART succeeds.

- Machine: the owner's Mac (Apple silicon, macOS), under `caffeinate -is`.
- Code: commit 58d6820. `src/` is unchanged since 18 Nov, and
  `build/dist/immu.dylib` was not rebuilt.
- Time: 01:30 to 09:35 CET, run by `build/overnight/2026-11-19-night/run.sh`.
- Order: `make loadable`, `make test`, then
  `node bench/overnight/overnight.mjs --hours 8 --out build/overnight/2026-11-19-night`.
- Output: `build/overnight/2026-11-19-night/`, which holds `run.log`, `make-test.log`,
  `results.jsonl`, `summary.md` and one directory per job with its monitor recording.

## Summary

- **`make test` passed** (exit 0).
  - The immudb gates: `immudb-verify: 19754 checks, 0 failures`.
  - `test_verify: 119238 checks, 0 failures`.
  - `test_index: 12374 checks, 0 failures`.
  - `vtx-negative: 14910 checks, 0 failures`.
  - The Go ship tests passed.
  - `immudb-verify` reports one check fewer than on 18 Nov (19,755). That is not a
    lost check: the `claims-negative` count varies from run to run. This run had
    1,346; earlier logs have 1,347 and 1,349. All other parts are identical.
- **The overnight run had no failures: 65 of 65 jobs passed** over 4 full rounds and
  part of a fifth, the same jobs as on 18 Nov.
  - **Contract.** It held exactly in every stress job: ledger growth equalled commits.
    In the crash jobs it stayed within [commits, commits + uncertain].
  - **Checks.** `immu_audit` and `immu_check` were empty and `integrity_check` was ok
    in every job.
  - **Proofs.** About 4,700 proofs verified per job, and about 9,400 in w16-note.
  - **Oversize.** The 1,025-entry transaction was refused every time.
  - **Soak.** All 8 soakd jobs had 3 kill -9 restarts each. The verifier checked
    536–540 states per job: 0 rejected, 0 violations, 0 backwards.
  - **Suites.** `make test-core` passed 5 of 5 times; `make sanitize` passed 1 of 1.
- **Monitor.** Its SQLITE_BUSY count again matched the drivers' in every job that had
  busy errors (24 of 24).
- **Checkpoint stalls are gone.**
  - The slowest 1 % of checkpoints (p99) now take at most 0.3–0.9 s, against
    10.7–11.3 s on 18 Nov. A RESTART that cannot finish within 250 ms gives up and
    is retried on the next tick.
  - The slowest single commit fell in 5 of the 11 scenarios, for example from 443 ms
    to 36 ms in long-reader.
- **Pausing bounds the WAL for the single writer, at about 5 % of throughput.**
  - In w1-note the WAL peaked at 275–284 MiB in every round, against 558–947 MiB on
    18 Nov.
  - Time in the monitor's critical state fell from 70–126 s to 8–14 s per job.
  - Throughput fell from 176.5 to 168.1 tx/s.
  - The WAL still stays above the 64 MiB bound for most of the job (warnings for
    234–262 s of the 480 s): pausing at 256 MiB bounds the WAL near 256 MiB, not at 64 MiB.
- **With several unpaced writers, the WAL is not bounded.** Those scenarios do not
  pause, as recommended. A short RESTART gives up rather than waiting for readers to
  finish, so in two scenarios the WAL grew larger than on 18 Nov:
  - long-reader: up to 3.4 GiB, against 1.1 GiB on 18 Nov.
  - w8-note-batch: up to 12.8 GiB, against 10.0 GiB.

  In return, long-reader's throughput went up by 13 %. Lock waits of 10.7 s remain
  in every scenario with four or more unpaced writers. They come from the writers'
  own 10 s busy timeout, not from the checkpoint.
- **No slow window this time.**
  - On 18 Nov, throughput dropped by 15–40 % after 07:30. Tonight round 5 (07:37
    onwards) was no slower than round 1.
  - For example, w1-note ran at 168.6 tx/s in round 5 and 168.0 in round 1;
    long-reader ran at 169 and 155.8, faster rather than slower.
  - This fits the 18 Nov explanation, that other activity on the machine slowed that
    run, but does not prove it: machine load is still not recorded.

## Stress jobs: 18 Nov against 19 Nov

The 18 Nov column for tx/s is the median of rounds 1–4, which leaves out the slow
window after 07:30. The other 18 Nov figures are the worst value of rounds 1–4. The
19 Nov figures are the median tx/s and the worst value of all rounds.

| Scenario | tx/s 18 | tx/s 19 | WAL max 18 | WAL max 19 | Ckpt p99 max 18 | Ckpt p99 max 19 | Commit max 18 | Commit max 19 | Lock max 18 | Lock max 19 | Busy errors 18 (r1–4) | Busy errors 19 (r1–5) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| w1-note (pause 256) | 176.5 | 168.1 | 947 MiB | 284 MiB | 10.7 s | 397 ms | 24 ms | 122 ms | 226 ms | 123 ms | 0 | 0 |
| w4-note | 176.8 | 167.6 | 968 MiB | 688 MiB | 10.8 s | 389 ms | 29 ms | 47 ms | 10.7 s | 10.7 s | 261 | 286 |
| w4-default | 102.4 | 98.2 | 59 MiB | 53 MiB | – | – | 50 ms | 139 ms | 8.3 s | 10.6 s | 0 | 1 |
| w8-note-batch | 108.1 | 108.2 | 10.0 GiB | 12.8 GiB | 11.3 s | 922 ms | 28 ms | 49 ms | 10.8 s | 10.8 s | 862 | 1046 |
| w16-note | 141.8 | 133.4 | 85 MiB | 101 MiB | 1.2 s | 366 ms | 441 ms | 85 ms | 5.5 s | 7.8 s | 0 | 0 |
| long-reader | 138.0 | 156.0 | 1.1 GiB | 3.4 GiB | 11.3 s | 432 ms | 443 ms | 36 ms | 10.7 s | 10.6 s | 98 | 100 |
| crash | 110.6 | 107.5 | 78 MiB | 77 MiB | 1.6 s | 331 ms | 431 ms | 70 ms | 3.0 s | 1.2 s | 0 | 0 |
| schema | 59.9 | 59.9 | 71 MiB | 71 MiB | 372 ms | 303 ms | 433 ms | 441 ms | 924 ms | 676 ms | 0 | 0 |
| noindex | 197.9 | 189.4 | 339 MiB | 252 MiB | 10.7 s | 350 ms | 78 ms | 87 ms | 10.7 s | 10.7 s | 263 | 223 |
| plain (no ledger) | 216.6 | 209.2 | 129 MiB | 89 MiB | 10.7 s | 332 ms | 518 ms | 127 ms | 10.7 s | 10.7 s | 213 | 226 |
| oversize | 39.9 | 40.0 | 69 MiB | 67 MiB | 167 ms | 41 ms | 447 ms | 420 ms | 853 ms | 501 ms | 0 | 0 |

w4-default uses the default setup, which has no checkpointer, so the new flags do not
apply to it. Its differences show how much the numbers vary between nights.

Busy errors are counted over 4 rounds on 18 Nov and 5 on 19 Nov. Per job they are
about the same, for example 55–60 in w4-note against 60–73.

Most scenarios lost 3–6 % of throughput against 18 Nov's clean rounds. That includes
plain and w4-default, where the checkpoint settings change nothing or do not apply,
so this is likely variation between nights rather than an effect of the settings.
Only w1-note shows a cost that the pause plausibly explains.

## WAL per round, the scenarios that changed most

| Scenario | Night | Round 1 | Round 2 | Round 3 | Round 4 | Round 5 |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| w1-note | 18 Nov | 558 MiB | 852 MiB | 947 MiB | 656 MiB | 685 MiB |
| w1-note | 19 Nov | 279 MiB | 275 MiB | 284 MiB | 277 MiB | 277 MiB |
| long-reader | 18 Nov | 880 MiB | 803 MiB | 1,137 MiB | 735 MiB | 576 MiB |
| long-reader | 19 Nov | 1,135 MiB | 1,192 MiB | 1,545 MiB | 1,043 MiB | 3,487 MiB |
| w8-note-batch | 18 Nov | 9,219 MiB | 5,025 MiB | 10,190 MiB | 4,720 MiB | 6,296 MiB |
| w8-note-batch | 19 Nov | 11,849 MiB | 9,596 MiB | 8,656 MiB | 13,124 MiB | 11,608 MiB |

## Recommendations

1. **Use pausing wherever WAL size matters, not only with one writer.**
   - `--pause-above` held w1-note's WAL near its threshold in every round.
   - Without it, the short RESTART lets the WAL grow larger behind long readers and
     batch writers.
   - A follow-up run should give long-reader and w8-note-batch `--pause-above 256`
     as well, and measure what it costs them in throughput and lock waits.
2. **Pick a lower threshold if 64 MiB is the target.** Pausing at 256 MiB gives a WAL
   of about 280 MiB. Reaching the 64 MiB bound needs `--pause-above` near 48–64, at
   a throughput cost that has not been measured.
3. **Keep the remaining open items from 18 Nov.**
   - Record machine load every minute.
   - Stop the monitor warning about connections that are silent only because their
     writes are paced. It still fires: for example, "6 connections have sent nothing
     for over 2.5 s" in w1-note.
   - Run a paced w1-note capacity test.
4. **Leave the writers' busy timeout as it is.** The 10.7 s lock waits with four or
   more unpaced writers come from that timeout. They are the expected queueing at
   full write load, and plan-change 47 already covers them.

## Not tested

- immudb was not part of the overnight run; only `make test` exercised the immudb
  gates.
- Machine load during the night was not recorded, so throughput comparisons between
  the nights carry unknown noise of a few per cent.
- `--pause-above` was tested only with the single writer and only at 256 MiB.
