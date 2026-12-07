<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Group commit: several commits behind one flush (plan-change 52)

Design, 19 Nov 2026. Status: **accepted by the owner on 2026-11-19, with
the Linux measurement first** (decisions 1 and 3 at the end). Decisions 2
and 4 are still open. No code in `src/` or `ship/` exists for it yet: step 1
of "Order of work" is the Linux measurement, and the owner sees its result
before step 2.

Nothing in `docs/plan.md`, `src/`, `ship/` or the Makefile was changed. One
probe was added under `spike/group-commit/`; its output is in "Evidence".

## Summary

| # | Decision proposed |
| --- | --- |
| 1 | The rule in operating notes §1 changes from "every ledgered commit is flushed" to "every **acknowledged or published** transaction is flushed". Nothing else in the contract changes: one SQLite transaction is still one immudb transaction |
| 2 | Two switches, both explicit. A file switch, `immu_group_commit('on')`, stored in the file so that every connection knows. A connection switch, `immu_defer_flush(1)`, which is the only way a ledgered write is accepted with `synchronous = NORMAL` |
| 3 | The flush is `SELECT immu_flush()`. It syncs the WAL itself and returns the last transaction id that is now on disk. The application acknowledges requests up to that id |
| 4 | Every publication function, `immu_head` included, syncs the WAL before it reads when the file switch is on. So a published transaction is always on disk, whoever wrote it. The shipper needs no change besides a rebuild |
| 5 | Deferred flush is refused outside WAL mode, on storage without power-safe overwrite, and for a connection that publishes |
| 6 | The crash test is a VFS that simulates power loss at every write and sync. It must also fail when the publication sync is removed, to prove it can detect the fork |
| 7 | Before any code: one measurement of the flush cost on Linux hardware. The gain exists only where the flush sets the pace |

## What the problem is

With `fullfsync` on, the flush of a commit takes about 4.4 ms on the
development machine (228 commits per second, Evidence E1). Every commit pays
it. Plan-change 50 gained 9–11 % there and step 1 of plan-change 51 gained
nothing measurable, because the CPU work per commit is small against the
flush.

Group commit lets several commits share one flush. The measurement in
plan-changes 52 gave 4.2× without the index and 2.4× with it, for 8 workers
feeding one writer. It did this below the extension, in a VFS shim, which is
the same as `synchronous = NORMAL`. That is unsafe for two reasons:

- The application could acknowledge a request whose commit a power loss
  drops.
- Another connection can read a commit before its flush. If it publishes
  that transaction and a power loss drops it, the transaction id is reused
  and the published history forks.

The design has to close both, in a way the extension enforces.

## Who gains and who does not

- **Gains:** an application that queues write requests behind one writing
  connection and can hold the answer to a request for a few milliseconds.
- **No gain:** a single interactive writer that must answer after each
  commit. It flushes after each commit and pays one flush per commit as
  today.
- **No gain where the flush is cheap.** On a disk with a fast, honest
  `fsync` the CPU work sets the pace and group commit adds little. This is
  why decision 7 asks for a Linux measurement first.

## Options

| | Option | Verdict |
| --- | --- | --- |
| A | Per-connection deferred mode owned by the extension; flush by syncing the WAL file through `SQLITE_FCNTL_JOURNAL_POINTER`; publishers sync before they read | **proposed** |
| B | A VFS shim registered by the extension that skips the sync (what was measured) | rejected |
| C | The application toggles `PRAGMA fullfsync` per commit | rejected |
| D | Flush by a `FULL` commit that writes a "durable up to" marker row; publishers read the marker | fallback |
| E | The application merges queued requests into one SQLite transaction, with a savepoint per request | available today, different trade-off |

**B, VFS shim.** A VFS is chosen when a connection is opened, before a
loadable extension is loaded. The extension would have to own the way every
connection is opened, in every wrapper. That breaks the two loading paths
of decisions phase5 §2. It also leaves the publication problem open.

**C, `fullfsync` toggle.** It works on macOS only, and the extension cannot
see it. Publication stays unsafe.

**D, marker row.** SQLite does the sync itself, in a normal `FULL` commit,
so no call below the SQL level is needed. The cost is a write transaction
per flush, a new table, and a publisher that cannot move forward alone: if
the writer dies with unflushed commits, publishers wait until some
connection writes a marker. It is the fallback if a VFS turns up on which
option A's sync does not work.

**E, merged transactions.** This needs no extension change and is allowed
today. It shares one flush across the batch as well, and saves the
per-transaction overhead on top. The trade-off is in what the ledger says:
- One immudb transaction then holds several requests. A proof of "this
  transaction" covers the whole batch, and two requests share one tx id.
- A failing request must be rolled back to its savepoint by the
  application.
- `max_entries` applies to the batch, not to one request.
- The contract holds formally (one SQLite transaction, one immudb
  transaction), but the transaction is no longer the request.

E is not rejected. It can go into the operating notes as the option that
needs no new code, whatever is decided about A. The owner may find E
sufficient; see "Decisions for the owner".

## The proposed design (option A)

### What stays true

- One committed SQLite transaction is exactly one immudb transaction.
- Publication covers committed transactions only, and never writes.
- A file on which group commit was never switched on behaves exactly as
  today. Its bytes do not change, and a ledgered write with `NORMAL` fails.

### What changes

Today: a transaction is on disk before its `COMMIT` returns.

Proposed, only with both switches on: a transaction is on disk before
`immu_flush()` returns an id at or above it, and before any publication
function returns anything that depends on it.

After a power loss the file holds a prefix of the committed transactions.
The prefix includes every transaction at or below the last id that
`immu_flush()` returned and every transaction that was published. The
transactions after it are gone and their ids are used again. Nobody outside
the process was told about them, so nobody can see the difference.

### The file switch: `immu_group_commit('on' | 'off')`

An admin function (`SQLITE_DIRECTONLY`, like `immu_enable`).

- It stores `deferred_flush = 1` or `0` in `_immu_meta`. Every connection
  already reads `_immu_meta` in its per-call check, so publishers learn of
  it at no extra cost.
- `'on'` fails unless the file is in WAL mode and the storage reports
  power-safe overwrite (see "Refusals").
- `'off'` is committed with `FULL`, so its own flush covers everything
  before it. A writer that still defers gets a loud error on its next
  ledgered write.
- Format: one new `_immu_meta` key, and the `_immu_meta_bu` trigger gains
  that key. A file that never calls `'on'` is unchanged. `immu_audit`
  accepts the old trigger body while the key is absent.

Why a file switch and not only a connection switch: the connection that
publishes is not the one that writes. It must know that unflushed commits
can exist. A switch in the file is the only thing both see.

### The connection switch: `immu_defer_flush(1 | 0)`

- `immu_defer_flush(1)` fails unless the file switch is on and no
  transaction is open. It sets `PRAGMA main.synchronous = NORMAL` itself and
  marks the connection.
- A ledgered write with `NORMAL` is accepted only on a marked connection
  and only while the file switch is on. The check runs once per
  transaction, with the transaction-boundary check. A connection that was
  set to `NORMAL` by general tuning advice still fails loudly, as today.
- `immu_defer_flush(0)` flushes, sets `FULL` and removes the mark.
- A marked connection may raise `synchronous` to `FULL` for a single
  commit. That commit is then flushed by SQLite as usual.
- Admin functions (`immu_init`, `immu_enable`, `immu_alter`,
  `immu_disable`, `immu_unfreeze`, `immu_group_commit`) refuse on a marked
  connection. They are rare, and one rule less is worth more than the
  speed.

### The flush: `immu_flush()`

- It fails inside a write transaction.
- It reads the last transaction id, then syncs the WAL file, then returns
  that id (0 for an empty ledger). Everything the read saw was written to
  the WAL before the sync began, so it is on disk when the function
  returns.
- The sync is `xSync` with `SQLITE_SYNC_FULL` on the file that
  `sqlite3_file_control(db, "main", SQLITE_FCNTL_JOURNAL_POINTER, …)`
  returns; in WAL mode that is the WAL file (documented SQLite interface;
  Evidence E2). `SQLITE_SYNC_FULL` is `F_FULLFSYNC` on macOS whatever
  `PRAGMA fullfsync` says, so this path does not depend on the application
  having set it.
- It works on any connection and covers the commits of all connections,
  because the sync is for the file.
- An error is returned as an error. The application must not acknowledge.

The writer's loop then looks like this:

```sql
SELECT immu_defer_flush(1);              -- once, after opening

-- for each queued request, up to the batch limit:
BEGIN IMMEDIATE;  …  COMMIT;             -- one request, one transaction

SELECT immu_flush();                     -- returns N
-- acknowledge every request whose transaction id is <= N
```

The application chooses the batch limit and never waits for more requests:
when the queue is empty it flushes at once. A single request then costs one
commit and one flush, as today.

### Publication, `immu_head` and the shipper

Every publication function passes one common check
(`check_publication_ex`). The check gains one step, taken only when the
file switch is on:

1. Hold a read snapshot for the rest of the call.
2. Sync the WAL as `immu_flush()` does, unless this connection already
   synced at the same data version.
3. Read and answer from the snapshot.

The snapshot is taken before the sync, so everything the function reads was
in the WAL before the sync. A commit that arrives during the call is not in
the snapshot and is not published.

- This covers `immu_state`, the proof functions, `immu_export_tx`,
  `immu_tx_alh`, `immu_latest_claim` and `immu_head`.
- `immu_record_state` writes, so it is not a publication function. It runs
  on a `FULL` connection, and its own commit flushes everything before it,
  the transaction it names included.
- Publication still requires `FULL` or `EXTRA` on its own connection. A
  connection that defers therefore cannot publish. It calls
  `immu_defer_flush(0)` first, or the application publishes on another
  connection.
- **The shipper** reads the file through `immu_head`, `immu_tx_alh` and
  `immu_export_tx` on its own `FULL` connection. With the rebuilt embedded
  extension it ships flushed transactions only, with no change to
  `ship/`. `immu-ship`'s admin path reads `_immu_tx` directly to show the
  head for an unfreeze; that should move to `immu_head`.
- Cost: one flush per publication call that sees new data. A sync with
  nothing to write costs nothing measurable (Evidence E3). On a file with
  the switch off there is no cost.

### What is not publication

Ordinary reads see commits before their flush: the application's own
`SELECT`s, `immu_history`, `immu_audit`, the monitor. This is the same as a
read on the writing connection today between `COMMIT` and the answer to the
client. The application decides whether to show such data. Anything it
hands out as final must come after `immu_flush()` or from a publication
function.

### Refusals

`immu_group_commit('on')` and `immu_defer_flush(1)` fail, with the reason,
when:

- **The journal mode is not WAL.** With a rollback journal, `NORMAL` can
  corrupt the file on power loss. In WAL mode it can only lose the last
  commits.
- **The storage does not report power-safe overwrite**
  (`SQLITE_IOCAP_POWERSAFE_OVERWRITE`; SQLite assumes it by default, and
  `psow=0` turns it off). Without it SQLite pads each flushed commit to a
  sector boundary, so that a torn later write cannot damage it. A deferred
  commit is not padded.
- A transaction is open, or the ledger is frozen.

### Older builds

A build without this change does not know that it must sync before it
publishes. It must never publish from a file with the switch on.
`format_version` is written at `immu_init` but no build checks it today, so
an older build cannot be made to refuse. Two consequences:

- The change should land before the first public release, so that no such
  build is in use.
- From this change on, every build checks a "features required" entry in
  `_immu_meta` and refuses a file that requires a feature it does not know.
  `immu_group_commit('on')` sets it.

## Power loss, case by case

| Case | Result |
| --- | --- |
| Power loss after `immu_flush()` returned N | Transactions 1…N are present. Later ones may be missing; they were not acknowledged |
| Power loss between a deferred commit and its flush | The commit may be missing. Its request was not acknowledged; the client repeats it |
| A publisher on another connection meets an unflushed commit | It syncs before it reads. What it publishes is on disk |
| The writer process dies, no power loss | The operating system keeps the written data. All commits survive, acknowledged or not. This is the case "committed but never answered" that exists today |
| A checkpoint runs between deferred commits | The checkpoint syncs the WAL before it copies and the database file after. Flushed data is not lost; the checkpoint acts as one more flush |
| The file switch is turned off while a writer defers | The `'off'` commit flushes everything before it. The writer's next ledgered write fails with the reason |
| A backup is taken before a flush, then power is lost | The backup can hold transactions that the file lost. If it is restored, the shipper sees a different `Alh` for a published id and freezes the ledger, as for any restored backup today. Take backups after `immu_flush()` |

## The crash test

**Method.** A test VFS under `tests/` that wraps the default VFS and keeps,
per file, the bytes that are on disk and the writes since the last sync. At
a chosen operation it stops ("power loss") and builds the files a real disk
could hold: the synced bytes, plus any subset of the later writes, in
sector-sized pieces chosen from a seed. The `-shm` file is always lost.
Synced bytes are never changed (the power-safe-overwrite model).

**Workload.** One deferring writer with batches of 1 to 16, a publishing
connection that calls `immu_state`, `immu_head` and `immu_export_tx`, and a
checkpointer that runs `PASSIVE`, `RESTART` and `TRUNCATE`, so that the WAL
restarts during the run. Index on and off.

**Recorded before the crash.** Every id returned by `immu_flush()`, and
every `(tx id, Alh)` a publication function returned.

**Pass condition, after reopening with the normal VFS:**
1. The file opens, `PRAGMA integrity_check` is `ok` and `immu_audit`
   returns no row.
2. The head is at or above every id that `immu_flush()` returned.
3. Every published `(tx id, Alh)` is present with the same `Alh`.
4. The rows of every acknowledged request are present.

**Coverage.** A crash at every write and sync operation of the workload,
each with several seeds. The number of crash points is reported.

**Negative control.** The same test is built once without the publication
sync and once with acknowledgement before `immu_flush()`. Both builds must
fail conditions 3 and 2. A crash test that cannot fail proves nothing.

**Not covered by this method.** A disk that reports a sync as done and
loses it; a failing `fsync`; storage that violates power-safe overwrite
while reporting it. A run on real hardware with power cuts, or on Linux
with `dm-log-writes`, would add confidence and is listed as optional.

## Evidence

Probe: `spike/group-commit/probe.c` (plain SQLite 3.54.1, no extension;
build line in its header). Run on 2026-11-19, macOS, `fullfsync` on:

```
sqlite 3.54.1
1. before WAL mode / before first use: wal_sync rc = 21
2. table-valued pragmas
  SELECT journal_mode FROM pragma_journal_mode -> wal
  SELECT synchronous FROM pragma_synchronous('main') -> 2
3. PRAGMA synchronous from inside a function
  SELECT setsync(1) -> 0
  SELECT synchronous FROM pragma_synchronous('main') -> 1
  SELECT setsync(0) -> rc 1 Safety level may not be changed inside a transaction
  SELECT synchronous FROM pragma_synchronous('main') -> 1
  SELECT setsync(0) FROM t LIMIT 1 -> rc 101 no more rows available
  SELECT setsync(0) -> 0
  SELECT synchronous FROM pragma_synchronous('main') -> 2
4. commits per second, one connection, fullfsync on
  FULL, every commit flushed by SQLite:             228
  NORMAL, no flush:                              123295
  NORMAL + xSync on the WAL after every commit:      226
  NORMAL + xSync after every 8 commits:            1718
  NORMAL + xSync after every 16 commits:           3162
5. flush from SQL, and from a second connection
  SELECT flush() -> 0
  second connection before it read anything: rc = 21
  second connection after a read:            rc = 0
  50 xSync calls from the second connection: 0.0 ms each
  NORMAL commit on connection 1, xSync on connection 2: 227 per second
6. PRAGMA from a function while a read statement is active
  SELECT setsync(0) FROM t LIMIT 1 -> 0
  SELECT synchronous FROM pragma_synchronous('main') -> 2
```

- **E1.** A flushed commit takes about 4.4 ms (228 per second).
- **E2.** The sync through `SQLITE_FCNTL_JOURNAL_POINTER` is a real flush:
  `NORMAL` plus that sync after every commit runs at the speed of `FULL`
  (226 against 228). It also works from a second connection for the first
  connection's commits (227). A connection must have read the database
  once before the WAL file is open (rc 21 before, 0 after); the functions
  read first anyway.
- **E3.** A sync with nothing to write returns at once (0.0 ms).
- **E4.** One flush per 8 commits gives 1,718 commits per second (7.5×),
  per 16 commits 3,162 (13.9×). This is the upper bound for a tiny
  transaction on plain SQLite; with real work per transaction,
  plan-changes 52 measured 4.2× and 2.4×.
- **E5.** A function can set `PRAGMA synchronous`, also while a read
  statement is active, and SQLite refuses it inside a transaction. So
  `immu_defer_flush` can set the pragma itself.
- **E6.** `pragma_journal_mode` can be read as a table, so the WAL check
  needs no statement that is re-prepared on every use.

Read in the SQLite 3.54.1 source, not tested here:
- A checkpoint syncs the WAL before it copies frames and the database file
  after (`walCheckpoint`), when the checkpointing connection has
  `synchronous` above `OFF`.
- The WAL header is synced when the WAL restarts (`syncHeader`).
- Padding to the sector boundary happens only for a commit that syncs, and
  only without power-safe overwrite (`padToSectorBoundary`).

The crash test is what turns these three from reading into evidence.

## Not covered, and open points

- **Linux.** All figures are from macOS, where the flush is unusually
  slow. No Linux figure exists.
- **A checkpointing connection with `synchronous = OFF`** can lose flushed
  data today as well, with or without this change. The extension is not
  called during a checkpoint and cannot refuse it. The operating notes
  already require `FULL` on checkpointing connections.
- **A failing sync.** `immu_flush()` returns the error. After a failed
  `fsync` the state of the file is not known on some systems, and a later
  sync may succeed wrongly. SQLite's own `FULL` commit has the same limit.
  The design does not improve on it.
- **Throughput with the real mechanism** is not measured. The 4.2× and 2.4×
  come from the VFS shim, 3.0× and 2.1× from the `fullfsync` toggle.
- **Latency.** A request waits for the rest of its batch. With batches of
  8 the measurement showed p50 9 ms and p99 17 ms for writes.
- **Several writing processes.** Each defers and flushes on its own; a
  flush by one covers the others. Not measured.

## If accepted: order of work and gate

1. Linux measurement of the flush cost and of the TPC-C-style run with the
   VFS shim, on real hardware. The owner sees it before step 2.
   Script: `spike/group-commit/measure.sh [DIR]`, with DIR on the disk to
   be measured. It runs on macOS and Linux and writes `machine.txt`,
   `probe.out`, `results.jsonl` and `summary.txt` into DIR. Checked on
   macOS only (short run, also with the driver's non-macOS code path built
   by `-DTPCC_POSIX`) and, on 2026-11-19, in a Linux container on the
   development Mac. Result (`docs/bench-results.md`, "Plan-change 52,
   step 1"): the mechanism works on Linux; with the container's cheap
   flush (0.16 ms) the gain is 1.1–1.8× without the index and 1.1–1.2×
   with it. Real Linux hardware is not measured.
2. The crash VFS and the crash test, with the negative controls, against a
   prototype of the three functions. Done on 2026-11-19; see "Step 2:
   prototype and crash test" below.
3. The functions and checks in `src/immu.c`; the "features required"
   check; `make test`, `make sanitize`. Done on 2026-11-19; see "Step 3:
   the functions in `src/`" below.
4. Benchmark on macOS and Linux, 8 workers feeding one writer, index on
   and off, against the current build; a run with the switch off to show
   the normal path is unchanged. Done on macOS on 2026-11-20; see
   "Step 4" below. Linux is not done.
5. Plan text ("Durable only", function table, failure table), operating
   notes §1 and §3, shipper rebuilt and its conformance tests run. Done on
   2026-11-20; see "Step 5" below.

Proposed gate for step 4, to be set by the owner:
- Crash test: no violation at any crash point; both negative controls
  fail.
- With `fullfsync` on, 8 workers: at least 2.5× without the index and 1.8×
  with it (the `fullfsync` toggle gave 3.0× and 2.1×).
- With the switch off: within 2 % of the current build.

Estimated size: about 250 lines in `src/immu.c` and about 500 lines of
tests, most of them the crash VFS.

## Step 2: prototype and crash test (2026-11-19)

The owner asked for step 2 after seeing the container figures.

### What exists

| File | What it is |
| --- | --- |
| `spike/group-commit/gc_proto.inc.c` | The three functions, the publication sync and the refusals, about 230 lines |
| `spike/group-commit/make_prototype.py` | Copies `src/` to `build/pc52/proto/src` and applies the prototype to the copy. `src/` is not changed |
| `tests/crash_vfs.c`, `.h` | The power-loss model |
| `tests/test_crash_gc.c` | The crash test and the checks of the functions and refusals |
| `spike/group-commit/crashtest.sh` | Builds the prototype and runs everything below |
| `spike/group-commit/snapshot_probe.c` | Evidence for finding 3 |

The test is not part of `make test`: it needs functions that `src/` does
not have until step 3.

### How the test works

The method differs from the text above in one point. The workload is not
run again for every crash point. It runs once, and the VFS records every
write, truncate and sync of the database and WAL files in order. For every
recorded operation k the test then builds the files a disk could hold if
power was lost after the first k operations, and opens them with the
normal VFS.

- **Images per crash point** (seeds): only the synced bytes; every write
  (a killed process); the unsynced writes up to a random cut; random
  subsets of the unsynced writes in pieces of 512 bytes. A gap inside a
  file that grew is filled with zeros or with noise.
- **Workload:** a deferring writer with batches of 1 to 16, a publisher
  (`immu_state`, `immu_head`, `immu_tx_alh`, `immu_export_tx`) and a
  checkpointer (`PASSIVE`, `RESTART`, `TRUNCATE`) on three connections.
  Also in the run: a single `FULL` commit on the deferring connection,
  `immu_defer_flush(0)` and `(1)` again, and the file switch going off and
  on under the writer. Run with the index off and on, and with the writer
  checkpointing by itself (`wal_autocheckpoint = 40`) or not.
- **Conditions per image:** as listed above, with condition 3 made
  stronger: the head's `Alh` must equal the recorded `Alh` of that
  transaction, so the file is a prefix of the recorded history. In
  addition a new transaction is written after recovery and the audit runs
  again.
- **Three controls.** The two negative controls from above, and a control
  of the model: the same workload without deferral must lose nothing at
  any crash point.

### Result

Command, on macOS 27.2, SQLite 3.54.1, against `src/` at commit 75028aa
with the prototype applied (35 minutes):

```
TXNS=150 SEEDS=6 RUNS=2 spike/group-commit/crashtest.sh
```

Two different workloads of 150 transactions each. Output in
`build/pc52/crash/crashtest.out`; it ends with `crashtest: ALL PASSED`.

| Run | Crash points | Images | Images that lost an unflushed transaction | Violations |
| --- | --- | --- | --- | --- |
| Design, index off, 2 workloads × 2 checkpoint settings | 11,702 | 70,212 | 22,380 | 0 |
| Design, index on, 2 workloads × 2 checkpoint settings | 14,356 | 86,136 | 26,878 | 0 |
| Model control (no deferral), 2 workloads | 6,382 | 38,292 | 0 | 0 |
| Negative control: acknowledged before the flush, 2 workloads | 6,122 | 36,732 | 10,300 | FLUSH 70, nothing else |
| Negative control: publication without the sync, 2 workloads | 6,015 | 36,090 | 16,354 | PUB 9,608, nothing else |

A crash point is one recorded write, truncate or sync after the setup. The
design runs cover 26,058 crash points and 156,348 images.

One line per design run, as printed:

```
== design: run 1, index off, writer autocheckpoint 0
recorded run: mode defer, index off, writer autocheckpoint 0, 150 transactions (head 152)
  2847 operations (2709 writes, 19 truncates, 119 syncs), 88 in the setup; 19 flush marks, 50 publications
crash points: 2760 (every operation after the setup, and the end), 6 seeds each: 16560 images
  unsynced pieces offered 2055732, written to images 1026266; images that lost a committed transaction: 6439
  violations: OPEN 0, FLUSH 0, PUB 0, PREFIX 0, ROWS 0, WRITE 0 (images with any: 0)
PASS: no violation expected
```

and the two negative controls of the first workload:

```
  violations: OPEN 0, FLUSH 30, PUB 0, PREFIX 0, ROWS 0, WRITE 0 (images with any: 30)
PASS: negative control, FLUSH violations expected and nothing else
  violations: OPEN 0, FLUSH 0, PUB 4977, PREFIX 0, ROWS 0, WRITE 0 (images with any: 4977)
PASS: negative control, PUB violations expected and nothing else
```

The test program built with AddressSanitizer and UBSan ran clean on a
smaller workload (2,922 images).

The prototype scripts (`make_prototype.py`, `crashtest.sh`) apply to
`src/` as it was at commit 75028aa. After step 3 the functions are in
`src/` and the test runs as `make group-commit`.

### Findings

1. **The design holds in the model.** No image violated a condition, and
   the model is not too kind: it lost unflushed transactions in a large
   share of the images, and both negative controls failed as required.
2. **The functions and refusals behave as designed** (55 checks in step 2): refused
   without WAL mode, with `psow=0`, inside a transaction and on a frozen
   ledger; `NORMAL` on an unmarked connection fails as today; a deferring
   connection cannot publish or run admin functions; a writer that still
   defers after `immu_group_commit('off')` fails with the reason.
3. **A statement that only calls a function holds no read snapshot.**
   `SELECT immu_state()` has no read transaction of its own, so two
   statements inside the function can see different commits
   (`snapshot_probe.c`: the second inner read sees a commit made after the
   first). The comment in `src/immu.c` ("the statement that calls them
   holds a read transaction") is true only when the calling statement
   reads a table. The prototype therefore holds the snapshot itself: it
   keeps one statement on its row until the publication function returns.
   Without the file switch, today's publication functions do not read one
   snapshot. I did not find a wrong result from that: transactions are
   immutable once committed. The current-value index is updated in place,
   so `immu_latest_claim` and `immu_verifiable_latest` are the functions
   to look at. This is a report, not a change; `src/` is untouched.
4. **`immu_flush()` on a connection that has not read the file yet.** The
   WAL file is opened by the first read. The prototype reads the last
   transaction id first, so the case does not arise.

### Left for step 3

All but the last item were done in step 3.

- The "features required" check (decision 4).
- A file made by an older build: `immu_group_commit('on')` has to replace
  the `_immu_meta_bu` trigger, and the audit has to accept the old body
  while the key is absent. The prototype works only on files it
  initialised itself.
- The journal mode is checked when the switches are set, not on every
  deferred write. A connection that leaves WAL mode afterwards is not
  caught.
- The sync before publication runs on every call. Skipping it at an
  unchanged data version is not built.
- `immu-ship`'s admin path still reads `_immu_tx` directly.

### Not covered

- **Threads and processes.** The three connections run in one thread and
  take turns between statements. A commit that arrives while a
  publication call is running is not exercised; the design relies on the
  snapshot for it.
- **The storage model's limits:** a disk that reports a sync and loses it,
  a failing sync, a torn write inside 512 bytes, a lost directory entry.
- **Opening and closing connections during the run.** All three stay open,
  so the WAL file is never deleted.
- **Linux.** The test ran on macOS only. It uses nothing specific to macOS.
- **Throughput with the real mechanism** (step 4).

## Step 3: the functions in `src/` (2026-11-19)

The owner asked for step 3 while the step 2 run was finishing. Step 3
includes the "features required" check (decision 4), so that decision is
taken as made.

### What was built

In `src/immu.c` (about 350 lines) and `src/immu_inspect.c` (5 lines):

- **`immu_group_commit('on' | 'off')`, `immu_defer_flush(1 | 0)`,
  `immu_flush()`**, as designed and as in the prototype.
- **Publication** is registered through a wrapper. With the file switch on
  it holds a read snapshot, syncs the WAL and then calls the function. The
  sync is skipped when this connection already synced at the same data
  version. With the switch off or never set, the wrapper costs one cached
  lookup in `_immu_meta`.
- **Admin functions** are registered through a wrapper that refuses on a
  connection that defers its flush.
- **Ledgered writes** accept `NORMAL` only on such a connection while the
  file switch is on. The switch is read with the catalog cache, so the
  normal write path runs no extra statement. Once per transaction a
  deferring connection checks that the file is still in WAL mode.
- **Files without the switch are unchanged.** `immu_init` creates the same
  schema as before. The first `immu_group_commit('on')` replaces the
  `_immu_meta_bu` trigger with one that also allows the new key, adds the
  key and adds `required_features = 1`, in one transaction. `'off'` on a
  file that never had the switch changes nothing. `immu_audit` expects the
  new trigger body exactly when the key exists.
- **"Features required".** `_immu_meta required_features` is a bit set; bit
  1 is the deferred flush. A build refuses ledgered writes and every
  publication function, `immu_head` included, on a file that requires a
  bit it does not know. It is set once and never cleared.
- **`IMMU_TEST_NO_PUBLICATION_SYNC`** is a compile switch for the negative
  control only. No release build sets it.

Tests: `make group-commit` (part of `make test` and `make test-core`) runs
the function and refusal checks and the crash test with all three
controls, at 50 transactions and 4 seeds. `make sanitize` and the tests of
the generated files (`test-dist`) each run a smaller pass.

### Evidence

Everything was built in a separate directory (`BUILD=build/pc52/t3`),
because `build/dist/immu.dylib` was in use by a demo and a soak run and
must not be rebuilt under them.

```
$ make BUILD=build/pc52/t3 test        # exit 0
build/pc52/t3/test_crash_gc build/pc52/t3/group-commit --basic --mode defer --txns 50 --seeds 4
basic: 75 checks, 0 failures
crash points: 797 (every operation after the setup, and the end), 4 seeds each: 3188 images
  violations: OPEN 0, FLUSH 0, PUB 0, PREFIX 0, ROWS 0, WRITE 0 (images with any: 0)
PASS: no violation expected
build/pc52/t3/test_crash_gc build/pc52/t3/group-commit --mode defer --index --autockpt 40 --txns 50 --seeds 4
crash points: 1052 (every operation after the setup, and the end), 4 seeds each: 4208 images
  violations: OPEN 0, FLUSH 0, PUB 0, PREFIX 0, ROWS 0, WRITE 0 (images with any: 0)
PASS: no violation expected
build/pc52/t3/test_crash_gc build/pc52/t3/group-commit --mode full --autockpt 40 --txns 50 --seeds 4
  violations: OPEN 0, FLUSH 0, PUB 0, PREFIX 0, ROWS 0, WRITE 0 (images with any: 0)
PASS: no violation expected
build/pc52/t3/test_crash_gc build/pc52/t3/group-commit --mode ackfirst --expect flush --autockpt 40 --txns 50 --seeds 4
  violations: OPEN 0, FLUSH 6, PUB 0, PREFIX 0, ROWS 0, WRITE 0 (images with any: 6)
PASS: negative control, FLUSH violations expected and nothing else
build/pc52/t3/test_crash_gc_nosync build/pc52/t3/group-commit --mode defer --expect pub --autockpt 40 --txns 50 --seeds 4
  violations: OPEN 0, FLUSH 0, PUB 686, PREFIX 0, ROWS 0, WRITE 0 (images with any: 686)
PASS: negative control, PUB violations expected and nothing else
group-commit: no violation in the design, both negative controls caught
...
build/pc52/t3/dist-test/test_crash_gc build/pc52/t3/dist-test/run/group-commit --basic --index --autockpt 40 --txns 20 --seeds 3
basic: 75 checks, 0 failures
PASS: no violation expected
test-dist: the generated build/dist files pass the suites above
make test exit 0

$ make BUILD=build/pc52/t3 sanitize    # exit 0
basic: 75 checks, 0 failures
  violations: OPEN 0, FLUSH 0, PUB 0, PREFIX 0, ROWS 0, WRITE 0 (images with any: 0)
PASS: no violation expected
sanitize: ASan+UBSan clean
```

`make test` there includes the shipper's unit, conformance and end-to-end
tests, built from the changed `src/`, and the gates against immudb.

### Not done, not covered

- **No benchmark** (step 4): neither the gain with the real mechanism nor
  the check that the normal path is within 2 % of the previous build.
- **`build/dist` in the main build directory is not rebuilt.** The demo and
  the soak still run the previous extension.
- **Plan text, README, operating notes** do not mention the three
  functions yet (step 5). `immu-ship`'s admin path still reads `_immu_tx`
  directly (step 5).
- **The long crash run** (150 transactions, 6 seeds, two workloads) was
  made against the prototype. Against `src/` the shorter `make
  group-commit` run was made; the code of the functions is the
  prototype's, the publication wrapper was changed (statement cache, skip
  at the same data version).
- **The skip at the same data version** is exercised by the crash test
  only as far as the publisher calls twice without a commit between.
- **`make wrappers`** (the language matrix) was not run.
- Everything listed under "Not covered" in step 2 still applies.

## Step 4: benchmark, and the long crash run against `src/` (2026-11-20)

Figures, commands and output: `docs/bench-results.md`, "Plan-change 52,
step 4". macOS only.

### Against the proposed gate

| Gate | Result |
| --- | --- |
| Crash test: no violation, both negative controls fail | Met, now also by the long run against `src/` (below) |
| `fullfsync` on, 8 workers: at least 2.5× without the index | 4.45× (21,623 against 4,857 new-orders per minute) |
| At least 1.8× with the index | 3.03× (11,916 against 3,936) |
| Switch off: within 2 % of the build before | TPC-C-style, `fullfsync` on: −1.0 % without the index, +5.3 % with it (+0.2 % without one slow run of the old build). CPU time per small transaction: 0.0 % and +0.3 % |

The gate was proposed, not set; whether it is met is the owner's call.

### What the benchmark showed besides

- **The real mechanism is slower than the shim method of step 1** (4.45×
  against 4.97×, 3.03× against 3.84×), and the shim figure is the unfair
  one: in the shim runs the checkpointer almost always gave up and the WAL
  grew to between 2.6 and 10.3 GiB, so those runs did not pay for their
  checkpoints. With the real mechanism the WAL stayed at or below 366 MiB.
- **With the index, the 99th percentile of a write is 367 ms** (p50
  13.8 ms). Likely cause: WAL restarts of 0.5 to 0.8 s about every 1.25 s,
  under a checkpoint policy tuned for a third of this rate. Not shown by a
  separate test. Without the index p99 is 17 ms.
- **The TPC-C-style run with `fullfsync` off was too noisy** for a 2 %
  check (−23 % to +25 % between single runs). The CPU-time comparison
  (`spike/group-commit/normal_path.sh`) replaces it.

### The long crash run against `src/`

Step 3 had only the short run of `make group-commit` against `src/`. The
run of step 2, with the same settings, now against the programs built from
`src/` (da30000):

```
PROGS=build/pc52/t3 TXNS=150 SEEDS=6 RUNS=2 spike/group-commit/crashtest.sh build/pc52/crash-src
...
crashtest: ALL PASSED
```

| Runs | Crash points | Images | Images that lost an unflushed transaction | Violations |
| --- | --- | --- | --- | --- |
| Design, index off | 11,664 | 69,984 | 22,753 | 0 |
| Design, index on | 14,366 | 86,196 | 26,777 | 0 |
| Control without deferral | 6,344 | 38,064 | 0 | 0 |
| Negative control: acknowledged before the flush | 6,084 | 36,504 | 10,662 | FLUSH 60, nothing else |
| Negative control: publication without the sync | 5,977 | 35,862 | 16,637 | PUB 9,522, nothing else |

Output: `build/pc52/crash-src.out` (not in git). 35 minutes.

### Not done, not covered

- Linux: no benchmark and no crash run there.
- Step 5: plan text, README, operating notes, `immu-ship`'s admin path.
- A checkpoint policy for the higher write rate, and a test of the cause
  of the 367 ms.
- Threads, several writing processes, batches other than 8.
- `make wrappers`.

## Step 5: plan text, notes, README, shipper (2026-11-20)

- **`docs/plan.md`:** the "Durable only" rule now names the exception; new
  subsection "Group commit (plan-changes 52)" after "Publication"; a
  power-loss row in the failure table; the three functions in the function
  table; `deferred_flush` and `required_features` in the `_immu_meta`
  comment and the permitted-change table; the "Durability" and "Prefer one
  writer" operating notes.
- **`docs/operating-notes.md`:** §1 has the writer's loop, its rules and
  the measured gain; §3 names the shared flush next to batching; the
  deployment summary points to it.
- **`README.md`:** a passage after the one-writer advice, and one line
  under "Keep durability as loaded".
- **`immu-ship`:** the head shown by `status` and `unfreeze` is read
  through `immu_head` in every case (`ship/shipper/admin.go`). It read
  `_immu_tx` directly while the ledger was frozen; `immu_head` works while
  frozen and syncs before it reads. New test `TestFileGroupCommit`: on a
  file with group commit on and a deferring writer, the shipper's
  connection reads head, `Alh` and export; the displayed head is the same
  frozen and not; `immu_head` fails on the deferring connection.

Evidence, in a separate build directory:

```
make BUILD=build/pc52/t3 test        exit 0
  ok  	immu-sqlite/ship/shipper
  ok  	immu-sqlite/ship/wire
  group-commit: no violation in the design, both negative controls caught
  test-dist: the generated build/dist files pass the suites above
```

`make test` includes the shipper unit tests, its conformance tests and the
end-to-end test against the pinned immudb server.

Not done, not covered: an end-to-end run of the shipper against a server
while a writer defers (only the file side is tested); the Python and Node
bindings and `make wrappers`; `make sanitize` was not run again (no change
in `src/`); the status line in `CLAUDE.md`; Linux; the comment in
`src/immu.c` about the read transaction of a publication call (finding of
step 2).

## The write tail under group commit (2026-11-20)

Step 4 left a p99 of 367 ms for writes with the index. Examined on
2026-11-20 (`docs/bench-results.md`, "Plan-change 52: the write tail under
group commit"; scripts `spike/group-commit/tail.sh`, `tail_trace.py`).

- **Cause, shown by a trace:** every slow write waits for a `RESTART`
  checkpoint (688 of 688 in one run). The `RESTART` holds the write lock
  for about 320 ms, and 83 % of that is the sync of the database file. A
  `PASSIVE` that does not reach the end of the WAL writes pages without
  syncing them; the `RESTART` syncs them all under the lock.
- **Why it appears with group commit:** the write rate is three times
  higher, so the WAL passes 64 MiB every second, and the `RESTART` now gets
  the lock every time (the flush is outside the lock). Before, most
  `RESTART`s gave up. Step 4's guess (the policy at the higher rate) was
  right in outline; the mechanism is the unsynced `PASSIVE`.
- **It is not in the extension.** Nothing in `src/` is involved. Plain
  SQLite with the same checkpointer was measured on 2026-11-22
  (`docs/bench-results.md`, "tuning sweep on macOS"): it shows no tail
  because its `RESTART` mostly gives up, and its WAL grows to 1.0–1.2 GB
  instead. The original sentence here ("would behave the same") was
  reasoning and was wrong in that detail. With the writer running the
  `RESTART`, plain SQLite keeps the WAL at 135 MiB and p99.9 at 17–18 ms.
- **Remedy, measured:** before a `RESTART`, the checkpointer syncs the
  database file itself and runs `PASSIVE` again, three rounds. Write p99
  with the index falls from 367 ms to 37–41 ms, p99.9 from 382–389 ms to
  139 ms, and throughput rises 20 % (11 % without the index). The gain of
  group commit over a flush per commit becomes 3.65× with the index
  (14,354 against 3,936) and 4.94× without (23,998 against 4,857), against
  3.03× and 4.45× in step 4; the base figures are step 4's, from the
  morning of the same day.
- **Operating notes §1 and §2** now describe the remedy and its limits.

Not done: a helper in the extension or in `immu-ship` that does the
rounds for the application (a possible plan-change, not proposed here).

### In a Linux container (2026-11-21)

Crash test, step 4 benchmark and write tail again in the Linux container
of step 1 (`docs/bench-results.md`, "crash test, step 4 benchmark and
write tail in a Linux container"; script `spike/group-commit/linux.sh`).
A flush is cheap there (0.16 ms), so this is not a statement about Linux
hardware.

- **Crash test:** `make group-commit` passes.
- **Gain:** 1.81× without the index (1.27× against the new build with the
  switch off), 1.07× with the index, which is no gain. The base runs
  without the index varied by 30 % between two repetitions.
- **Tail:** the same cause (a `RESTART` holding the lock about 290 ms).
  The sync rounds shorten the `RESTART`, but with the index every write
  over 200 ms then waits during the checkpointer's own sync, which holds
  no SQLite lock: p99 195 ms instead of 326–413 ms, not the 37–41 ms of
  macOS. Without the index p99.9 falls from 524 to 64–67 ms.
- **Consequence for the advice:** "sync before a `RESTART`" is confirmed
  on macOS only. In the container it helps less (reason below). Operating
  notes §2 says so.

**Why the sync delays commits there (examined 2026-11-21,**
`docs/bench-results.md`, "why a sync of the database file delays commits
in the Linux container"):

- The call that waits is the writer's `fsync` of the WAL: 0.9 ms alone,
  up to 263 ms while the checkpointer's `fsync` of the database file runs
  (`strace`).
- It is not the ext4 journal, as first guessed: SQLite with `fdatasync`
  behaves the same.
- A two-file program without SQLite shows the same: the sync of a
  preallocated log file is delayed from 0.07 ms to a median 9 ms, up to
  195 ms, while 64 MiB of another file is synced. Unsynced dirty pages do
  no harm. The two syncs meet at the virtual disk. Which layer makes the
  flush wait was not examined.
- The delay follows the size of the piece being synced. In the benchmark,
  a `PASSIVE` every 25–100 ms with a sync after each gives p99 86–110 ms
  with the index (three rounds: 180–191 ms) at the same throughput.
  Without the index it costs a quarter to a third of the throughput, so
  three rounds stay better there.

This is a property of that virtual disk. Whether a real disk behaves so
is not known.

Not done: Linux on real hardware.

## Decisions for the owner

1. **Accept the changed rule** (summary 1), or keep "every ledgered commit
   is flushed" and close plan-change 52.
2. **Option E** (merged transactions with savepoints): describe it in the
   operating notes as the route that needs no new code, instead of A or in
   addition to it.
3. **Linux measurement first** (recommended), or code first.
4. **"Features required" check** in every build from now on, before the
   first public release.
