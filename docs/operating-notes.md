<!-- SPDX-License-Identifier: AGPL-3.0-only -->

# Operating notes: running immu-sqlite under concurrent writers

**Status: accepted by the owner on 2026-11-16, with a WAL bound of
64 MiB.** This is the text of plan-changes 44 (step 2) and 45 (steps 1 and
3); the plan's summary is in `docs/plan.md`, "Operating notes", and the
README's in "Running under load".

**Extended on 2026-11-19 (plan-changes 49, accepted by the owner):** fair
write admission (§3), the checkpointer in the same admission (§2),
`fullfsync` on macOS (§1) and `mmap_size` with the index (§4). The evidence
is `docs/proposals/performance-2026-11-18.md`: a TPC-C-style workload, 4
warehouses, 4–16 workers, fullfsync on, two interleaved repetitions, macOS
only and on a shared machine. Trust the ratios, not the absolute times.

Each recommendation says whether it was measured, and where. The figures
are from `docs/bench-results.md`, "Phase 6: P6-2 diagnosis": `oltp`
profile, 4 writers and 2 readers, durable commits (fullfsync), WAL, 60 s,
one run per configuration, so they are indicative.

None of this changes what is written to the ledger, the byte formats,
proofs, the verifier or the contract (one committed SQLite transaction is
one immudb transaction). These are settings the application chooses. The
extension starts no threads and sets no pragma besides `synchronous`
(plan-changes 35).

## 1. Durability is not negotiable

`synchronous` must be `FULL` or `EXTRA` on every connection that writes a
ledgered table or publishes. Registration sets `FULL`. A ledgered write
with `NORMAL` or `OFF` fails, by design: a commit that a power loss could
drop must never be published. Advice to use `synchronous = NORMAL` for
speed does not apply to ledgered databases.

**One exception, and it is explicit: group commit (plan-changes 52).** A
single writer may let several transactions share one flush. The rule is
then: every acknowledged or published transaction is on disk.

```sql
SELECT immu_group_commit('on');     -- once per file, on a FULL connection
SELECT immu_defer_flush(1);         -- on the writer, after opening

-- for each queued request, up to the batch limit:
BEGIN IMMEDIATE;  ...  COMMIT;      -- one request, one transaction
SELECT immu_flush();                -- returns N
-- acknowledge every request whose transaction id is <= N
```

- Acknowledge nothing before `immu_flush()` returned an id at or above it.
  If `immu_flush()` fails, do not acknowledge.
- Do not wait for more requests: when the queue is empty, flush at once.
- `immu_defer_flush(1)` sets `synchronous = NORMAL` itself. Setting
  `NORMAL` by hand is still refused.
- Publication (`immu_state`, proofs, `immu_export_tx`, `immu_head`) runs
  on another connection with `FULL`. It syncs the WAL before it reads, so
  what it hands out is on disk. Admin functions also need a connection
  that does not defer.
- The application's own reads see commits before their flush. Show them
  as final only after `immu_flush()`.
- Refused outside WAL mode and on storage without power-safe overwrite
  (`psow=0`).
- Checkpointing connections keep `synchronous = FULL` (§2).
- Take backups after `immu_flush()`. A backup taken before it can hold
  transactions that a later power loss removes from the file.
- A build older than this change must never open the file for writing or
  publication once the switch was on. Builds from this change on refuse
  such a file if they do not know a feature it requires.

The gain exists where the flush sets the pace. Measured on macOS with
`fullfsync` on, 8 workers feeding one writer, batches of up to 8
(`docs/bench-results.md`, "Plan-change 52, step 4"): 21,623 against 4,857
new orders per minute without the index (4.45×), 11,916 against 3,936 with
it (3.03×). In a Linux container with a cheap flush (0.16 ms) the method
gave 1.1–1.8× without the index and 1.1–1.2× with it; the real mechanism
gave 1.81× and 1.07× there (2026-11-21). A write waits for
the rest of its batch: p50 8.5 ms and p99 17 ms without the index. With
the index p99 was 367 ms under the plain checkpoint policy of §2, because
every write waited for the `RESTART` checkpoint once a second. With the
sync rounds of §2 ("Sync before a RESTART") it is 37–41 ms, and throughput
is 20 % higher (14,354 new orders per minute).

**Make the batch all waiting requests**, not a fixed number (2026-11-22,
`docs/bench-results.md`, "tuning sweep on macOS"). With 16 workers and
batches of up to 16: 18,842 new orders per minute with the index and
35,143 without, against 14,522 and 24,382 with 8 and 8. With 32 and 32
throughput rises further (20,546 and 45,510), but p99 with the index
reaches 215 ms. A cap of 16 is a reasonable start.

`immu_flush()` syncs the WAL with `SQLITE_SYNC_FULL` itself, which on
macOS is `F_FULLFSYNC` even if `PRAGMA fullfsync` is off. The pragmas
below still matter for commits without group commit and for checkpoints.

**On macOS, also set `PRAGMA fullfsync = ON` and
`PRAGMA checkpoint_fullfsync = ON`** on every writing and checkpointing
connection (plan-changes 49). Without them a `FULL` commit calls `fsync()`
only, which on macOS does not force the data onto the disk, so the commit
does not survive power loss. The extension checks `synchronous` but not
`fullfsync`: it does not catch this, and the application must set it. The
cost is large (TPC-C-style, 4 workers: 5,597 against 44,167 new orders per
minute), and it is the price of a commit that may be published.

## 2. Take checkpoints off the commit path (plan-changes 44, step 2)

**Accepted; used by the Phase 6 soak since 2026-11-16.**

With SQLite's defaults, the commit that crosses `wal_autocheckpoint` (1,000
pages) runs the checkpoint itself. immu-sqlite writes about 6× the bytes
per row of a plain table, so this happens about 6× as often. Each one
stalls the writer that runs it. The other writers then poll the busy
handler with back-off and can lose the race repeatedly. The result is a
long tail of lock wait in `BEGIN IMMEDIATE`, not slow commits.

Recommended setup:

- **Writers:** `PRAGMA wal_autocheckpoint = 0;` on every writing
  connection.
- **One checkpointer:** a separate connection (a thread or a timer in the
  application) runs `PRAGMA wal_checkpoint(PASSIVE);` every second.
- **When idle:** `PRAGMA wal_checkpoint(TRUNCATE);` to give the WAL file's
  space back. *Not measured.*
- **Bound the WAL:** a long-lived reader stops a passive checkpoint short,
  and the WAL keeps growing. When the WAL in use exceeds 64 MiB, the
  checkpointer runs `RESTART` instead of `PASSIVE`.
- **No long read transactions while writes go on** (*measured*
  2026-11-22, `docs/bench-results.md`, "tuning sweep on macOS"). SQLite
  cannot restart the WAL while a reader uses it. A reader that held its
  snapshot 1 s at a time, with 0.2 s between two, let the WAL reach
  18.7 GB in 135 s with the index and cut throughput by 23 %. Read in
  short transactions; do not keep a statement or a `BEGIN` open across
  user think time. Do not give the `RESTART` a long busy timeout to wait
  for such a reader: it holds the write lock while it waits (6 s timeout:
  1,772 new orders per minute instead of 14,522).
  The extension's own long readers (plan-changes 54): `immu_audit` reads
  the whole ledger in one read transaction (15 s for 2.1 million entries,
  70 s for 8.1 million on this Mac); run it at a quiet time, or expect the
  WAL to grow by the writes of that time and `immu_checkpoint()` to report
  `"restart":"busy"` until it ends. `immu-ship` ends each batch's read
  transaction after 25 ms (`--batch-time`); longer ones (300 ms every
  350 ms) made most `RESTART`s give up.
- **`SELECT immu_checkpoint();` about once a second on the checkpointer's
  own connection (not the writer) does all of the following in one call**
  (plan-changes 53):
  one `PASSIVE`; above 256 MiB of WAL, three rounds of "sync the database
  file, then `PASSIVE`" and a `RESTART` that waits at most 250 ms for
  readers (`immu_checkpoint(bound_mib, rounds, wait_ms)` changes them). It
  returns JSON; `"restart":"busy"` means a reader held the WAL. It works
  from any language, without the C below, and with or without group
  commit. Do not call it on the writer: it then copies and syncs in the
  writer's path, and with the index write p99 was 326 ms.
- **Under group commit, let the writer run the `RESTART`** between two
  batches, after the sync rounds below, and use a bound of 256 MiB
  (*measured on macOS*, 2026-11-22): 15,480 new orders per minute with the
  index and p99 30–31 ms, the WAL below 700 MiB. Plain SQLite with a
  separate checkpointer, by contrast, let the WAL grow to 1.2 GB because
  its `RESTART` gave up.
- **Give RESTART a short busy timeout:** run it with a busy timeout of
  100–250 ms on the checkpointer's connection, and retry it on the next tick
  instead of waiting. A RESTART holds off new writers while it waits for
  readers. With the writers' 10 s timeout it waits the full 10 s whenever
  writes run flat out. *Measured* (`docs/phase6-results.md`, 2026-11-17, at
  250 ms): the longest RESTART falls from 10.4–11.0 s to 0.3–0.7 s, with
  throughput within ±2 % or better. It does not bound the WAL. Under load
  most RESTARTs give up, and the WAL stays down only with shared admission
  (next item) or the writer pause of §3.
- **Sync before a RESTART** (plan-changes 52, *measured on macOS*). A
  `PASSIVE` that does not reach the end of the WAL writes its pages into
  the database file and does not sync them. The `RESTART` after it syncs
  them all while it holds the write lock, and every writer waits. Under
  sustained writes, run two or three rounds of "sync the database file,
  then `PASSIVE`" before the `RESTART`:

  ```c
  sqlite3_file *f = NULL;
  sqlite3_file_control(db, "main", SQLITE_FCNTL_FILE_POINTER, &f);
  for (int i = 0; i < 3; i++) {
    f->pMethods->xSync(f, SQLITE_SYNC_FULL);   /* no lock held */
    sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_PASSIVE, NULL, NULL);
  }
  sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_RESTART, NULL, NULL);
  ```

  - An extra sync is always safe; the `RESTART` still does its own.
  - Outside C, a second process may open the database file and call
    `fsync` (on macOS `F_FULLFSYNC`). Do not open and close the file a
    second time inside a process that has it open through SQLite: closing
    any descriptor of the file drops that process's SQLite locks.
  - Measured with group commit, 8 workers and the index
    (`docs/bench-results.md`, "the write tail under group commit"): the
    `RESTART` falls from 331 to 96 ms, write p99 from 367 to 37–41 ms,
    p99.9 from 382–389 to 139 ms. One round gives p99 207 ms.
  - A higher bound alone (512 MiB) gives p99 30 ms and a longer stall less
    often (p99.9 578 ms).
  - **On Linux this helped less** (container, ext4 on a virtual disk,
    2026-11-21; not real hardware). The `RESTART` gets short (346 to
    66 ms), but with the index the writes then wait during the sync
    itself: p99 195 ms against 326–413 ms without the rounds. Without the
    index p99.9 fell from 524 to 64–67 ms and p99 rose from 6.5 to
    36–39 ms. Measure on the target system before relying on it.
  - **Why, there:** a sync of the WAL is delayed while any other file on
    the same disk is being synced (0.07 ms alone, up to 195 ms during a
    64 MiB sync, shown with two plain files). It is not the ext4 journal.
    The delay follows the size of the piece: with the index, a `PASSIVE`
    every 25–100 ms followed by a sync gave p99 86–110 ms at the same
    throughput. Without the index that cost a quarter to a third of the
    throughput; keep the rounds before the `RESTART` there.
  - Not measured on Linux, with `fullfsync` off, or with a long-lived
    reader.
- **Let the checkpointer take the same admission as the writers**
  (plan-changes 49, *measured*). Where writers queue for a fair lock or for
  one writer (§3), the checkpointer joins the same queue before it runs
  `RESTART` or `TRUNCATE`. See "Why RESTART gives up" below.
  The 10.5 s lock waits with several writers stay: they come from the
  writers themselves, not from the checkpoint.

**What the bound holds (plan-changes 47, measured in
`docs/overnight-2026-11-16.md`):**

- **Paced writers:** the bound holds while writes leave the checkpointer
  time. With paced writers, 16 of them at 20 tx/s each included, the WAL in
  use stayed at 66–92 MiB, with checkpoint p99 at most 1.2 s.
- **Writers flat out:** the bound does not hold.
  - The WAL in use reached 0.45–1.3 GiB with 1–4 writers, 5.7–8.7 GiB with
    50-row transactions, and 269 MiB in the C soak with 16 workers.
  - Each RESTART waited out a 10 s busy timeout (checkpoint p99 10.7 s),
    and the WAL grew at the write rate meanwhile, about 18 MiB/s with 4
    writers.
- **The remedy is shared admission** (below). Back-pressure (§3) is the
  fallback for applications that cannot share admission.

**Why RESTART gives up, and what fixes it (plan-changes 49, measured in
`docs/proposals/performance-2026-11-18.md`):**

- A RESTART needs the write lock, and it loses it to the writers. Of 33,844
  busy-handler polls during a RESTART, 33,810 found a writer inside its
  transaction. Readers were not the cause, and a longer timeout (2 s) did
  not help.
- 2,404 of the 2,423 RESTARTs that gave up had already copied every frame
  back. Only the final step, which needs the lock, failed.
- When the checkpointer waits in the same fair queue as the writers, every
  RESTART succeeds:

  | Engine | WAL in use, shared admission | WAL in use, RESTART with a timeout |
  | --- | ---: | ---: |
  | immu-sqlite, index off | 94–96 MiB | 0.77–1.1 GiB |
  | immu-sqlite, index on | 131–135 MiB | 2.2–2.7 GiB |

- The cost is 3 % of throughput against fair admission alone. With writes
  batched into larger transactions it is 10–25 %, and the write p99 rises
  from 17 to 169 ms, because writers wait for each RESTART.
- `TRUNCATE` costs the same as `RESTART` and gives the file's space back.
- With one writer and a queue, the same thing is a checkpoint request put
  into the writer's queue: the writer runs it between two transactions.
  *Not measured.*

In C, the checkpointer's loop is one call:

```c
int nlog = 0, nckpt = 0;
sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_PASSIVE, &nlog, &nckpt);
/* nlog frames of (page_size + 24) bytes each: above 64 MiB, run
   SQLITE_CHECKPOINT_RESTART instead */
```

Measured effect (insert p99 / throughput vs plain SQLite):

| Configuration | Default checkpoints | Separate checkpointer |
| --- | --- | --- |
| Plain SQLite | 6 ms / 1 | 6 ms / – |
| immu-sqlite, index off | 1,285 ms / 0.79× | **9 ms / 0.80×** |
| immu-sqlite, index on | 527 ms / 0.47× | **7 ms / 0.73×** |

Raising `wal_autocheckpoint` to 10,000 pages instead helps only partly
(p99 31 ms index off, 101 ms index on).

What stays the same: every commit still syncs the WAL. Checkpointing only
copies committed pages into the main file, so publication and proofs see
exactly the same transactions.

## 3. Prefer one writer, or admit writers fairly (accepted; measured 2026-11-17 and 2026-11-18)

Even plain SQLite starves some writers under 4 contending connections:
maximum insert latency reached 52–60 s with a 10 s `busy_timeout` and
retries, and every immu-sqlite configuration showed the same kind of
outlier (4–30 s). This is SQLite's busy handling, not the extension, and
the checkpointer does not cure it.

- **Best:** one writer connection, with other threads or requests handing
  their writes to it through a queue. No lock contention, no busy handler.
- **Batching:** the writer may group queued writes into one transaction,
  which divides the fsync cost. Each SQLite transaction is then one immudb
  transaction holding all of them, so batch only writes that may share a
  transaction, and keep each one within 1,024 entries.
- **Shared flush:** where each request must stay its own transaction, the
  writer defers the flush and calls `immu_flush()` once per batch (§1,
  group commit). Each request is still one immudb transaction.
- **Back-pressure:** when the WAL in use exceeds 4× the bound (256 MiB),
  the writer pauses its queue until a RESTART succeeds, so writes cannot
  outrun the checkpointer for long. *Measured* (`docs/phase6-results.md`,
  2026-11-17, with the 250 ms RESTART):
  - The WAL in use stays at 280–300 MiB with 1 or 4 writers, down from
    0.35–1.3 GiB. With 8 writers making 50-row transactions it stays at
    643 MiB, down from 6.2 GiB. Check more often than once a second if
    bursts are that large.
  - One writer loses nothing (211 vs 178 tx/s), and 8 writers lose 3 %.
  - A long reader stops every RESTART, so the writer waits for it: with a
    20 s reader, writes were paused 83 s of 300 and throughput fell 14 %.
    Keep read transactions short.
- **If several writers are unavoidable, admit them fairly** (plan-changes
  49): every writer takes a first-come, first-served lock before
  `BEGIN IMMEDIATE` and releases it after `COMMIT` or `ROLLBACK`. SQLite's
  own busy handling is not a queue. A waiting writer polls, and a writer
  that has just committed usually wins the lock again. See the table below.
  - The lock must be fair. `flock` on macOS is not: with 8 workers the
    longest wait was 3.7–4.2 s and throughput fell.
  - The lock must survive a crashed holder. The benchmark's lock is a spin
    lock in shared memory, and a worker that dies while holding or waiting
    for it blocks everyone. Use a lock the system releases when its holder
    dies, or use one writer with a queue.
  - The checkpointer takes the same lock (§2).
  - Keep `BEGIN IMMEDIATE`, `busy_timeout` and the retry on `SQLITE_BUSY`
    as well: a connection outside the lock, such as an admin tool, can
    still hold the write lock.
- **Retry on `SQLITE_BUSY` alone** is acceptable only where one connection
  writes at a time anyway. Start write transactions with `BEGIN IMMEDIATE`
  (a read transaction that upgrades to a write can get `SQLITE_BUSY` that
  waiting does not resolve) and set `busy_timeout`. This includes admin
  calls such as `SELECT immu_backfill(...)` in autocommit (issue P6-1).

**Measured** (plan-changes 49; immu-sqlite with the index off, 4 workers,
two repetitions):

| Admission | New orders per minute | Longest wait | p99.9 |
| --- | ---: | ---: | ---: |
| Retry on `SQLITE_BUSY` | 5,304 / 5,301 | 28.4 / 29.9 s | 4.6–7.3 s |
| Fair lock (first come, first served) | 5,575 / 5,516 | 0.56 / 0.46 s | 0.11–0.27 s |
| One writer with a queue | 5,391 / 5,557 | 0.6–1.1 s | – |
| `flock`, macOS (8 workers) | 3,577 / 4,396 | 3.7–4.2 s | – |

Across all engines and 4–16 workers, retry on `SQLITE_BUSY` gave a longest
wait of 23–46 s, and the fair lock 0.2–0.7 s at the same throughput.

Fair admission moves the wait; it does not remove it. Every writer now
waits its turn: in this closed loop the median write rose from 5 to 20 ms
and the p99 from 11 to 31 ms, while the p99.9 and the longest wait fell.

**Measured** (`docs/overnight-2026-11-16.md`, 8-minute jobs, writers flat
out, the §2 checkpointer):

| | One writer | Four writers |
| --- | ---: | ---: |
| Throughput | 165 tx/s | 175 tx/s |
| Lock wait p99 (median second) | 0.04 ms | 0.5 ms–2.2 s |
| Longest lock wait | 0.1–0.3 s | 10.6 s (the busy timeout) |
| `SQLITE_BUSY` per job | 0 | 55–65 |

Plain SQLite with 4 writers shows the same 10.6 s waits. Applications that
keep several writers must retry `SQLITE_BUSY`; they will see it under load.

The pharmacy example's group commit (commits `bb5bfb4`, `e4d1b31`) shows
the queue and batch pattern.

## 4. Statement journals in memory with the index (plan-changes 45, step 1)

**Accepted as a recommendation.** This revisits plan-changes 35: the
extension still does not set `temp_store`; the application does.

With the current-value index on, a row statement journals about 10 pages
instead of 4. Once a transaction's statement journal passes 64 KiB, SQLite
moves it to a temp file. `PRAGMA temp_store = MEMORY;` keeps it in memory.
It is a performance setting only: it changes nothing written to the
database file.

| Index on, 4 writers | Throughput vs plain | Insert p99 |
| --- | ---: | ---: |
| Defaults | 0.47× | 527 ms |
| `temp_store = MEMORY` | 0.60× | 680 ms |
| Separate checkpointer | 0.73× | 7 ms |
| Both | **0.79×** | **6 ms** |

It does not touch the tail (§2 does); it adds throughput. With the index
off, the gain is small (0.80× → 0.81×), so it is recommended for ledgers
with the index on. `immu_check` does not report it.

**Memory-mapped reads with the index (plan-changes 49).** Also set
`PRAGMA mmap_size`, at least as large as the database file. *Measured* at
4 GiB on a 1.6 GiB file: +15 % throughput with the index on and fullfsync;
no difference with the index off. It is a performance setting only and
changes nothing written to the file. SQLite's own caveats apply: an I/O
error on a mapped file arrives as a signal instead of an error code, and a
stray pointer in the application can damage the mapped pages.

## 5. Turn the index on only when you need it (plan-changes 45, step 3)

The current-value index is needed only for `immu_verifiable_latest`
(proving that a row is the *current* value), which immudb does not offer.
Without it, a ledger proves inclusion and consistency as immudb does.

| 4 writers, durable, separate checkpointer + `temp_store = MEMORY` | vs plain SQLite |
| --- | ---: |
| Index off | 0.81× |
| Index on | 0.79× |

Under SQLite's defaults the gap is larger (0.79× against 0.47×). Before the
§2 and §4 settings it was the main reason to leave the index off; with them
the cost is small.

Since plan-changes 50 (2026-11-19) the index stores one row per chunk of
the tree instead of one row per node. On the TPC-C-style benchmark with
`fullfsync` on this raised throughput with the index by 9–11 %, to
0.73–0.78× plain SQLite (index off: 0.80–0.85×). The table above was
measured with the earlier layout and a different workload and was not
repeated.

## Summary for a deployment

```sql
-- every writing connection
PRAGMA journal_mode = WAL;
PRAGMA synchronous = FULL;          -- set by registration; never NORMAL by hand
                                    -- (group commit: immu_defer_flush(1), §1)
PRAGMA wal_autocheckpoint = 0;      -- §2
PRAGMA fullfsync = ON;              -- §1, macOS only
PRAGMA checkpoint_fullfsync = ON;   -- §1, macOS only
PRAGMA busy_timeout = 10000;        -- §3, only with several writers
PRAGMA temp_store = MEMORY;         -- §4, index on
PRAGMA mmap_size = 4294967296;      -- §4, index on; at least the file size
-- one checkpointer connection, every second
PRAGMA wal_checkpoint(PASSIVE);     -- RESTART above 64 MiB of WAL; TRUNCATE when idle
```

With several writers, each takes a fair lock around its transaction, and
the checkpointer takes the same lock for `RESTART` and `TRUNCATE` (§2, §3).

## Still open

1. Whether the Python and Node bindings offer a checkpointer helper.
2. A measurement of the single-writer pattern (§3) and of the WAL bound
   (§2): proposed as a pilot after S1.
3. Plan-changes 44 step 3 (fewer bytes per commit) and step 4 (an absolute
   p99 bound for the soak) are not part of this note. 45 step 2 (index
   layout) was done as plan-changes 50.
4. Whether the extension refuses ledgered writes on macOS when `fullfsync`
   is off, as it does for `synchronous` (plan-changes 49, an owner
   decision and a `src/` change).
5. A crash-safe fair lock is described here but not provided or tested;
   the measurements used the benchmark's spin lock. Fair admission and
   `mmap_size` were measured on macOS only.
