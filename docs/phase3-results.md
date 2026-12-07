<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Phase 3 results: transport

Phase 3 (plan, "Build phases"): `immu_export_tx`, shipper, divergence
detection. Exit test: a replica follows a SQLite file under load and reports
the same state; a rolled-back file is detected and frozen. Decisions:
`docs/decisions/phase3-4.md` §1–4 (agents, owner's delegation);
plan-changes 26–29, applied to `docs/plan.md`.

## What exists

- **Extension functions** (`src/immu.c`): `immu_export_tx`, `immu_head`,
  `immu_tx_alh`, `immu_record_state`, `immu_freeze`, `immu_unfreeze`; a
  frozen ledger refuses ledgered writes and publication (except
  `immu_head`, so an operator can read the head to unfreeze).
- **`immu-ship`** (`ship/`, Go + cgo): reads the file through the extension,
  talks to an immudb replica with hand-encoded immudb wire messages over a
  raw gRPC codec, imports no immudb package (`go list -deps` check), uses no
  code generation. Replication with integrity checks on, a window of
  concurrent `replicateTx` calls (default 10), resume from `CurrentState`,
  divergence by comparing heads, recorded states, flock, keepalive,
  `status` and `unfreeze` commands.

## Evidence

| Check | Command | Result |
| --- | --- | --- |
| Export bytes equal immudb's own export for all 35 vector transactions | `make sql` | identical |
| Head, recorded states, freeze/unfreeze rules | `make transport` | 33 checks, 0 failures |
| Wire messages byte-equal to immudb's marshal, both directions; no immudb dependency | `make ship-conformance` | pass |
| Shipper logic: divergence table (13 cases), extension functions on a real file, window with out-of-order completion and errors mid-window (under `-race`) | `make ship-unit` | pass |
| End to end against the pinned immudb server | `make ship-e2e` | pass (see below) |

End to end (`tests/ship-conformance/e2e_test.go`, server on 127.0.0.1):
three writers commit 2,101 mixed transactions while `immu-ship` follows;
the replica's `CurrentState` equals `immu_head()` (tx id and Alh), row
counts match, and immudb's real client `VerifyRow` passes on 25 sampled
rows; `_immu_states` records the replica's signed head. Exit cases:
(a) a copy of the file taken mid-run is restored → frozen "file at tx 1752
is behind replica at tx 3701", ledgered writes and `immu_state()` fail;
(b) the same restore plus new writes → frozen "fork at tx 3701", and an
operator unfreeze is re-frozen on the next comparison; (c) two shippers →
no freeze, replica equal; (d) shipper killed mid-transfer and restarted →
resumes, no freeze. A non-replica database is refused at startup.

One of eight end-to-end runs after the window change failed in or after
case (c); the error line was not captured, and 15 further runs passed. It
is recorded here as an unexplained flake to watch, not as fixed.

## Benchmark

`docs/bench-results.md`, section "Phase 3": with the window, catch-up runs
at 400 tx/s against immudb's own replication at 421 tx/s; lag is a few tens
of milliseconds at steady rates; in rollback-journal mode a writer at full
speed starves the shipper (use WAL with a replica).

## Bugs found and fixed in Phase 3

| Bug | Found by | Fix |
| --- | --- | --- |
| `immu_head` refused while frozen, so `immu_unfreeze` (which needs the exact head) could not be used | shipper agent | `immu_head` allowed while frozen |
| Frozen message said "fell behind" also for forks | shipper agent | neutral message pointing to `frozen_reason` |
| Files created before `frozen_reason`/`frozen_at` existed recorded no reason | shipper agent | `immu_freeze` inserts the rows if missing |
| Sequential shipping could not keep up above about 50 tx/s | replication benchmark | window of concurrent calls (decision's own rule) |
| Data race on shutdown in the shipper | `-race` | fixed |

## Known issues

### `ship-e2e`: "replica did not reach tx 3701 in 2m0s"

Seen about 1 in 8 runs, on the Phase 4 code (`64e4ed3`) and on the Phase 5
code alike (`docs/phase5-results.md`). Investigated on 2026-11-15 (about 25
minutes, logs only, no code changed). **Root cause, with high confidence: a
livelock between the two racing shippers in case (c2), caused by the
shipper's retry back-off, not by the replica or the extension.** Fixed on
2026-11-15, see "Fix" below.

Where it fails. tx 3701 is the head after the (c2) backlog: main run 2,101
transactions (including setup), (d) 800, (c1) 400, (c2) 400. (c2) starts two
`shipper.Run` instances with separate lock files, so both really send. The
failing run (`build/e2e-6.log`) timed out with the replica at **3381 = 3301
+ 80**: 80 transactions in two minutes, against about 400 tx/s normally.

Mechanism (`ship/shipper/shipper.go`):

1. Both shippers read `CurrentState` = R and send R+1 … R+64 with 10 calls
   in flight. Each transaction is committed by whichever call arrives first;
   the other call gets `tx already committed`.
2. `replicate()` treats that as an error: it cancels its calls in flight and
   `step()` returns the error. So in a collision **both** shippers usually
   fail the step, after about one window (≈10 transactions) was committed
   between them.
3. `Run()` then sleeps `backoff = min(max(2*backoff, 1s), 30s)`: 1, 2, 4, 8,
   16, 30, 30 … s, with no jitter, and resets it only after a step without
   any error. The two shippers started together and failed together, so
   they compute the same sleep, wake together and collide again.

Each round therefore commits about one window and doubles the sleep. Eight
rounds are 1+2+4+8+16+30+30+30 = 121 s, past the test's two minutes, and
commit about 8 × 10 = 80 transactions: exactly the 3301 → 3381 of the
failing run.

Evidence from the passing runs. The time (c2) needs to reach tx 3701 is
quantized on the cumulative back-off ladder, with a little transfer time
added. It is not spread out, which you would expect from slow transfers.
The values come from the logs `build/e2e-{1..8}.log` and
`build/ship-e2e.log`:

```
$ for f in build/e2e-*.log build/ship-e2e.log; do echo "$f: $(grep -o 'tx 3701 alh [0-9a-f]* ([0-9.]*s)' $f | head -1 | grep -o '([0-9.]*s)') $(grep -o '[0-9]* retried errors' $f)"; done
build/e2e-1.log: (1.2s) 2 retried errors
build/e2e-2.log: (1.2s) 2 retried errors
build/e2e-3.log: (1.2s) 2 retried errors
build/e2e-4.log: (2.3s) 3 retried errors
build/e2e-5.log: (2.3s) 3 retried errors
build/e2e-6.log:                          <- the failure
build/e2e-7.log: (62.4s) 13 retried errors
build/e2e-8.log: (32.3s) 11 retried errors
build/ship-e2e.log: (7.8s) 4 retried errors
```

The sums of the ladder are 1, 3, 7, 15, 31, 61, 91 and 121 s. The runs
above took 1.2, 7.8, 32.3 and 62.4 s, each just above a rung; 2.3 s fits two
1 s sleeps that did not overlap, one per shipper. The failure would have
needed the 121 s rung. Each run's logged retries are `tx already committed`
with "retry in 1s / 2s / 4s".

What was not done. The failure was not reproduced with extra logging. The
test does not print `raceErrs` when `waitSync` fails, so the failing run
has no error lines. A run of the e2e test takes 1.5 to 2 minutes and fails
about 1 time in 8, so reproducing it was not worth the time budget.

The other `ship-e2e` failure from `docs/phase5-results.md` ("COMMIT: disk
I/O error" in all three writers, seen once) is a different problem. It is
not explained by this.

#### Fix (2026-11-15)

`ship/shipper/shipper.go`:

- `tx already committed` is the other sender's progress, not a failure:
  `step()` ends the batch (after every call in flight returned) and
  returns "compare again" with no error, no disconnect and no back-off. The
  next `CurrentState`, with the Alh check against the file, decides what to
  send, so no trust is taken from the race.
- immudb can answer "already committed" before `CurrentState` shows that
  commit. A race without a visible head advance is retried after a 10–50 ms
  random pause, up to 5 times in a row; only then does it count as a failure
  with the full back-off.
- The back-off itself (`retryDelay`) sleeps a random time in [d/2, d], so
  senders that failed together no longer wake together, and resets to 1 s
  after a failed step that still confirmed transactions.
- The summary line counts races ("N races with another sender").

Tests:

- `TestRunTwoSendersRace` (`ship/shipper/window_test.go`) runs two `Run`
  instances with separate lock files against the fake replica (600
  transactions, window 10, out-of-order answers). It requires catch-up within
  5 s, no logged error, every transaction committed once, and at least one
  race. On the old `shipper.go` it fails (`--- FAIL: TestRunTwoSendersRace
  (2.40s)`, errors logged); with the fix it catches up in about 0.7 s.
- `TestRetryDelay` checks the ladder (1, 2, 4, 8, 16, 30, 30 s), the sleep
  range, the reset after progress and that sleeps vary.
- The e2e race step's budget went from 2 minutes to 30 s, so a return of
  the livelock fails instead of passing slowly.

Evidence, `make ship-e2e` against the pinned immudb, run back to back:

```
fix without the stalled-race pause, 2-minute budget (8 runs):
run 1..8 rc=0; racing catch-up 1.2-1.9 s; 2-4 retried errors each
  e.g. error: replica reports tx already committed but did not advance past tx 3301 (retry in 921ms)
final fix, 30-second budget (build/e2e-fix2-summary.txt, 8 runs):
run 1 rc=0 two racing shippers (no shared lock): replica = file at tx 3701, not frozen; 0 retried errors (1.1s)
...
run 8 rc=0 two racing shippers (no shared lock): replica = file at tx 3701, not frozen; 0 retried errors (1.1s)
```

Before the fix the same step took 1.2 to 62 s in passing runs and timed out
about 1 run in 8. `make ship-unit`: `ok immu-sqlite/ship/shipper`, `ok
immu-sqlite/ship/wire`.

Racing shippers are a library-only case: two `immu-ship` processes on one
file exclude each other with the lock, as case (c1) shows. The production
risk is therefore a slow catch-up, not a wrong replica. No run froze, and
the Alh check stayed in force.

## Not covered

TLS (`immudbs://`) and non-loopback hosts, KeepAlive across more than three
minutes idle, a replica on another machine, the "replica lost data" and
"limits mismatch" cases end to end (unit tests only), re-import after
divergence (out of v1).
