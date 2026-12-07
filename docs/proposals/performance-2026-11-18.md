<!-- SPDX-License-Identifier: AGPL-3.0-only -->

# Performance research after the TPC-C-style benchmark (2026-11-18)

**Status:** research only. Nothing in `src/` was changed. Prototypes are copies of
the extension built under `build/perf-research/`; their patches, drivers,
scripts and raw results are kept in `spike/perf-2026-11-18/`. The proposals
that need owner decisions are plan-changes 49–51.

**Rechecked on 2026-11-19** against the raw results and the prototype code;
the corrections are marked "Recheck" and collected in the last section.

**Starting point.** `docs/bench-results.md`, "TPC-C-style OLTP benchmark":
- With fullfsync, immu-sqlite runs at 0.89× plain SQLite's NOPM without the index and 0.65× with it.
- Without fullfsync, it runs at 0.43× and 0.12×.
- With several writers, the slowest transaction takes 24–59 s in every engine.
- The WAL is unbounded under nonstop load: up to 9 GiB with the index.

**How it was measured.** Three research agents worked in parallel, each in its own area:
- the ledger write path;
- the index write path;
- the system around the extension.

Each agent measured with counts (statements, WAL frames, bytes per file kind) and CPU profiles (`sample`). Timings were compared by running variants interleaved.

**Caveat.** The machine was shared: two other agents and the beads_rust soak test were running at the same time. Absolute timings varied up to 3× between repetitions, so only the counts and the interleaved ratios are reliable. Everything was measured on macOS only.

## Summary, ranked by gain per unit of risk

| # | Change | Kind | Measured gain | Contract / formats |
| --- | --- | --- | --- | --- |
| 1 | Fair write admission: one writer with a queue, or a FIFO ticket lock | application + operating notes | max latency 23–46 s → 0.2–0.7 s; NOPM unchanged | no change |
| 2 | Checkpointer in the same queue (fair RESTART or TRUNCATE) | application + operating notes | WAL in use 0.8–2.7 GiB → 95–220 MiB; RESTART succeeds every time | no change |
| 3 | Group commit with deferred acknowledgement | **needs a `src/` design** (Recheck: the measured form bypasses the extension's `synchronous` check) | 2.4× (index) to 4.2× (no index) NOPM | one SQLite tx = one immudb tx still holds; publication must follow a flush |
| 4 | `_immu_index`: one row per chunk of 6 levels; inner hashes recomputed on read | `src/`, internal layout | 1.35–1.6× NOPM with the index; index WAL −44 % (−28 % with 4 levels) | roots and proofs identical |
| 5 | Ledger write path: no `idx` renumbering, one `n_entries` write, pragma check cached per transaction | `src/`, internal | ledger user CPU −30 %; throughput gain not shown | hashed data unchanged; the cache needs commit and rollback invalidation (Recheck) |
| 6 | `_immu_entries_key` off the per-commit path | `src/`, internal + read paths | −36 % WAL frames per transaction | derived data; read paths must merge the tail |
| 7 | `mmap_size` | operating notes | +15 % for the index with fullfsync; +29–36 % with a cheaper flush | no change |
| 8 | Require `fullfsync` (and `checkpoint_fullfsync`) on macOS | operating notes or `src/` check | none: this is a durability fix | none |

Not recommended:
- 16 KiB pages: the WAL in use is 2–3× larger.
- A larger `cache_size`: 0–8 %, except for large index transactions.
- A longer RESTART timeout: no effect.
- Checkpoints during bulk load: slower.
- Wider chunks with today's one-row-per-node layout: 4–21 % more WAL.
- `synchronous = NORMAL` and barrier fsync: these give up per-commit durability.

## 1. The system around the extension

Evidence: `spike/perf-2026-11-18/system/` (`tpcc_sys.c`, a copy of the driver with `-mode`, `-group`, `-fsync`, `-ckfair` and pragma flags; 117 runs in `results.jsonl`, all passing the end checks; `agg.py <prefix>` summarises). Setup: 4 warehouses, 45 s runs after a 5 s warm-up, fullfsync on unless stated, two interleaved reps.

**Starvation is the busy handler, and a fair lock removes it** (immu, 4 workers):

| Admission | NOPM | max | p99.9 |
| --- | --- | --- | --- |
| retry on `SQLITE_BUSY` | 5,304 / 5,301 | 28.4 / 29.9 s | 4.6–7.3 s |
| FIFO ticket lock (shared memory) | 5,575 / 5,516 | 0.56 / 0.46 s | 0.11–0.27 s |
| single writer + queue | 5,391 / 5,557 | 0.6–1.1 s | |
| `flock` (8 workers) | 3,577 / 4,396 | 3.7–4.2 s | |

macOS `flock` is not fair, so it should not be recommended.

Recheck:
- Fair admission moves the wait, it does not remove it. In this closed loop the write p50 rises from 5 ms to 20 ms and p99 from 11 to 31 ms, while p99.9 and the maximum fall.
- The benchmark's ticket lock is a spin lock in shared memory. A worker that dies while holding or waiting for a ticket blocks everyone, so an application needs a crash-safe lock, or the single writer with a queue.
- One early 8-worker pair with the fair checkpointer was noisy: 3,725 / 1,163 NOPM.

**Why RESTART gives up: writers, not readers.**
- 33,810 of 33,844 busy-handler polls during a RESTART found a writer inside its transaction (all 117 runs; Recheck: the first write-up quoted a partial count).
- 2,404 of 2,423 RESTARTs that gave up had already backfilled every frame.
- A 2 s RESTART timeout did not help.
- When the checkpointer takes the same ticket as the writers, every RESTART succeeds:

  | Engine | WAL in use, fair RESTART | WAL in use, baseline |
  | --- | --- | --- |
  | immu | 94–96 MiB | 0.77–1.1 GiB |
  | immu with the index | 131–135 MiB | 2.2–2.7 GiB |

- The cost is 3 % against the ticket lock alone (5,344 / 5,388 against 5,575 / 5,516 NOPM), and 10–25 % with batching. With batching, write p99 also rises from 17 ms to 169 ms, because writers wait for each RESTART.
- TRUNCATE costs the same as RESTART and gives the file space back.

**Group commit without merging transactions.**
- One writer runs each queued request as its own `BEGIN IMMEDIATE … COMMIT`. While more requests are waiting, it commits without the full flush and holds the acknowledgement. The next F_FULLFSYNC covers them all, and only then are they acknowledged.
- The ledger counts matched in every run: each request remains one SQLite transaction and one immudb transaction.

| Engine | NOPM, single writer | NOPM, batches of up to 8 | NOPM, batches of up to 16 (16 workers) |
| --- | --- | --- | --- |
| immu | 5,391 / 5,557 | 23,061 / 23,585 (4.2×) | 31,087 / 31,775 |
| immu with the index | 3,369 / 3,261 | 7,988 / 8,169 (2.4×) | |

- With batches of 8, immu's write latency was p50 9 ms and p99 17 ms.
- With fair RESTART added, the WAL stays at 128–222 MiB.
- Toggling `PRAGMA fullfsync` per commit, which needs no custom VFS, still gives 3.0× (2.1× with the index).

**Recheck: what an application can actually use.**
- The 4.2× figure comes from a VFS shim that skips the sync of the deferred commits. That is the same as committing with `synchronous = NORMAL`, done below the extension, which refuses `NORMAL`. It is not something to recommend to applications.
- The `fullfsync` toggle is a macOS effect only: elsewhere `PRAGMA fullfsync` does nothing and every FULL commit pays the real flush.
- So group commit needs a design in the extension: a way to commit without the flush that the extension knows about, an explicit flush call, and publication that never covers an unflushed commit. This is plan-change 52.

**The catch for publication.** Other connections can read a commit before its flush. Publication must therefore run on the writer after a flush. Alternatively, a small `src/` change could make publication sync the WAL first. That change was not built.

**Flush level** (4 workers, retry):

| Engine | full | barrier | plain fsync |
| --- | --- | --- | --- |
| plain SQLite | 4,029–5,095 | 28,683–34,453 | 42,973–70,708 |
| immu | 5,301–5,304 | 15,628–16,449 | |
| immu with the index | 3,320–3,424 | 5,507–5,816 | |

- SQLite 3.54.1 has no F_BARRIERFSYNC; the barrier was tested through a VFS shim.
- A barrier flush keeps write order but does not make a commit durable. If a transaction that was already published is lost, its id is reused and the history forks. This is an owner decision and is not recommended here.

**Pragmas.**
- With fullfsync, page size, cache and mmap make no difference to immu, and `mmap_size = 4 GiB` gives the index +15 %.
- With plain fsync, mmap gives +29–36 %.
- 16 KiB pages do not change the file size but make the WAL in use 2–3× larger.

**A durability gap, not a speed-up.**
- The extension checks `synchronous` (`src/immu.c`, `check_settings`) but not `fullfsync`.
- Under macOS defaults, a FULL commit is `fsync()` only, which Apple SSDs do not make durable against power loss.
- The README says so ("On macOS, add `PRAGMA fullfsync = ON`"). `docs/operating-notes.md` §1, "Durability is not negotiable", does not.

## 2. The current-value index

Evidence: `spike/perf-2026-11-18/index/`:
- `trace.c`: a single-process TPC-C run with a VFS shim that counts bytes per file kind, plus index counters;
- `immu_index.c.patch` and `crow.inc`: the prototype;
- `*.out`: the results.

**Where the cost goes.**
- The cost is pages, not hashing.
- A new-order writes 178 distinct WAL pages, of which 118 are `_immu_index` leaf pages. That is 5.3 leaf pages per changed key: a key's path crosses 5–6 chunk levels, and a chunk's 27–31 node rows often straddle two pages.
- Profile:

  | Part | Share |
  | --- | --- |
  | tree update | 41 % |
  | of which reading chunks | 30 % |
  | `pread` of index pages that miss the 2 MB cache | 33 % |
  | checkpoint | 32 % |
  | hashing | 0.3 % |

**Per transaction, index off → on:**

| | CPU µs | WAL KiB |
| --- | --- | --- |
| new-order | 651 → 2,400 | 218 → 735 |
| delivery | 2,100 → 13,400 | 616 → 2,966, plus 305 cache spills |

**One row per chunk** (prototype `-DIDX_CROW -DIDX_DERIVE`).
- Each chunk is one rowid row. It stores the leaves and the chunk's bottom internal level; leaf and inner hashes are recomputed when the chunk is read.

  | | today | one row per chunk |
  | --- | --- | --- |
  | node statements per new-order | 542 | 95 |
  | WAL KiB, new-order | 735 | 507 |
  | WAL KiB, delivery | 2,966 | 1,966 |
  | CPU, whole run | 8.5–9.1 s | 5.5–6.1 s |
  | NOPM (`bench_tpcc`, 4 interleaved pairs) | 5,488 / 6,366 / 7,048 | 7,528 / 9,524 / 10,318 (1.35–1.6×) |
  | delivery p50 | 16–17 ms | 10–12 ms |
  | `immu_index_enable` backfill | 62 s | 26 s |

- Roots match after backfill and after 800 fixed-clock TPC-C transactions.
- `test_index`, rerun on 2026-11-19 for 4 and 6 levels per chunk: 184 of 12,374 checks fail.
  - Root and proof failures occur only in the two deep-prefix vectors (100- and 255-bit), because the prototype keys chunks by a 52-bit rowid.
  - The other failures are checks of the old layout: row counts in `_immu_index` and `immu_audit` findings.
  - The prototype remembers the connection it created its table for. A test that reopens databases must build with `-DCROW_NOCACHE`; without it the saved 6-level test binary reports 3,814 false failures.
- A real version needs a blob key or a fallback for deep prefixes, and new node checks in `immu_audit`.
- The figures in the table are for 6 levels per chunk. With 4 levels, new-order writes 591 KiB of WAL, so the index's share falls 28 % instead of 44 %.

**Batching tree updates to just before COMMIT** (prototype `-DIMMU_PR_FLUSH`).
- Gain: node statements −22–30 % and CPU −8–27 %. WAL bytes are unchanged. Load time 58–80 s → 37 s, and 22 s combined with one row per chunk.
- Roots are identical and `immu_audit` is clean.
- SQLite gives an extension no point where it may still write just before commit. Batching therefore needs an explicit call such as `SELECT immu_flush()` before COMMIT, with the commit hook vetoing any commit whose queue is not empty. This is ranked below one row per chunk because it changes the API.

**Settings.**
- Keep `temp_store = MEMORY` with the index: with FILE, CPU rises 47–64 % and the statement journal writes 1.2–6.8 MiB per transaction.
- `cache_size = 64 MiB` removes delivery's spills (−15–25 % CPU for delivery) but has a mixed total effect.

## 3. The ledger write path, without the index

Evidence: `spike/perf-2026-11-18/ledger/`:
- `measure.c`: per-transaction CPU, WAL growth and statement counts, on the same code as `bench/tpcc/tpcc.c`;
- `v1`–`v5` patches;
- profiles summarised in `*.txt`.

**Per TPC-C transaction, plain → immu:**

| Measure | plain | immu |
| --- | --- | --- |
| user + system CPU | 211–247 µs | 541–676 µs |
| WAL frames | 12.85 | 37.53 |
| statements run | 25 | 177 |

**Where the extra time goes.**
- **Statements per changed row (5):**
  - the settings check, which reads two pragma virtual tables and re-prepares a PRAGMA on each call;
  - a re-read of the row;
  - the boundary SELECT;
  - the entry upsert;
  - `UPDATE _immu_tx SET n_entries + 1`, which also fires its guard trigger.
- **Finalising the previous transaction:** the `idx` renumbering `UPDATE` rewrites almost every entry and fires the guard trigger per entry.
- **Extra WAL frames, 24.7 per transaction:**

  | Source | Frames | Share |
  | --- | --- | --- |
  | `_immu_entries_key` | 13.4 | 54 % |
  | `_immu_entries` | 6.8 | 28 % |
  | `_immu_nodes` | 2.6 | |
  | `_immu_tx` | 1.0 | |

  Entries arrive in random key order, so `_immu_entries` rewrites about 6.5 pages per commit while only about 1.9 are new.
- **Profile:**

  | Part | Share |
  | --- | --- |
  | commit `pwrite` | 47 % |
  | checkpoint I/O | 16 % |
  | the extension's SQL | about 20 % |
  | SHA-256 | 0.2 % |

- **File size:** the extra 896 MiB is `_immu_entries` (778 MiB) and its key index (117 MiB). immudb's value encoding is 1.5–6× SQLite's record, and each entry also stores `hvalue` and the key twice.

**Prototypes.** All variants give the same last Alh (`5E441B39…`) on a fixed-clock run.

| Variant | Change | WAL frames per tx | user CPU, 6,000 tx |
| --- | --- | --- | --- |
| base | | 37.53 | 1.56–1.78 s |
| v2 | no `idx` renumbering; `n_entries` written once at finalize | 36.75 | 1.41–1.50 s |
| v3 | v2 + nodes in a post-order rowid table | 35.11 | 1.39–1.50 s |
| v5 | v3 + pragmas checked once per data version | 35.11 | 1.24–1.26 s |
| v5-noidx | v5 without `_immu_entries_key` | 21.99 | 1.07–1.11 s |

- The v5 variants change what `immu_audit` checks: its `idx` check fails from v1 on.
- Recheck of v5's pragma caching:
  - SQLite refuses to change `synchronous` inside a transaction ("Safety level may not be changed inside a transaction"), so it cannot be lowered between two writes of one transaction.
  - The prototype has a hole all the same. The data version it uses as the cache key does not change on ROLLBACK. A ledgered write, `ROLLBACK`, `PRAGMA synchronous = NORMAL`, then another write hits the cache and is accepted. Tested with `SQLITE_FCNTL_DATA_VERSION` on plain SQLite: the version stays the same across the rollback.
  - A real version must drop the cache in the commit and rollback hooks. Then `synchronous` is safe. `recursive_triggers` can still be changed mid-transaction and needs its own answer.
- v5's gain is in user CPU. User + system CPU falls less (3.3–3.6 s against 3.6–4.5 s for 6,000 transactions), and the real driver showed no clear gain in three rounds (14.7k / 15.9k / 11.8k against 12.5k / 13.3k / 20.4k NOPM).
- `_immu_entries_key` serves the key lookups (history, proofs by key, audit). Taking it off the per-commit path, by batching it every K commits or making it optional, means those read paths must merge in the entries not yet indexed.

## Recheck (2026-11-19)

Done on the Fable model, without rerunning the heavy benchmarks, because the overnight run was using the machine.

**Confirmed:**
- Every figure quoted from the three studies matches the raw files in `spike/perf-2026-11-18/`, apart from the two RESTART counts corrected above.
- All 117 system runs passed their end checks, with ledger growth equal to the expected count.
- The WAL-frame and statement counts are identical across repetitions (37.53 / 36.75 / 35.11 / 21.99 frames; 734.8 and 506.5 KiB per new-order).
- `idx` in `_immu_entries` is read only by the new-entry test in the upsert and by `immu_audit`; hashing, proofs and publication order entries by key. Dropping the renumbering therefore cannot change a hash.
- `src/immu.c` checks `synchronous` and not `fullfsync`, and SQLite 3.54.1 has no `F_BARRIERFSYNC`.

**Corrected:**
- Group commit is not an application-only change (section 1).
- The pragma cache in v5 has a rollback hole, and its stated risk was wrong (section 3).
- The index figures are for 6 levels per chunk, and the test result is stated exactly (section 2).
- Fair admission raises the median and p99 while it removes the long tail (section 1).

**Resulting order.** Fair admission and the fair checkpointer first (no extension change). Then one row per chunk for the index. Group commit is the largest gain but needs a design. The ledger write-path changes come last: their throughput gain is not shown.

## Not measured

- Linux, or a quiet machine.
- More than 4 warehouses, and runs longer than 45 s.
- Prototypes 4–6 with fullfsync on; the effect there is expected to be smaller, because the flush dominates.
- The combination of 4 + 5 + group commit.
- Value compaction in C.
- A power-loss test of any flush setting: the durability statements come from SQLite's and Apple's documentation and the source.
- Proof and audit timing on the changed layouts.
- immudb on the same workload.
