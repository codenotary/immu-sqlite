<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Benchmark: SQLite, immu-sqlite, immudb

Run of 2026-11-15 on the Phase 1 write path after two rounds of
optimization (plan-changes items 14 to 16).
immu-sqlite here is `immu_record()` plus finalizing; there are no proofs,
signing or catalog entries yet. The first, unoptimized run is summarised
under "Before and after".

## How to run

```
make bench                         # 3 repetitions, median, ~12 minutes
make bench BENCH_REPS=5 BENCH_ARGS="-reads 200000 -n1 2000"
make bench-smoke                   # tiny run, part of make test
```

Drivers: `bench/sqlite/bench.c` (plain SQLite and immu-sqlite, WAL and
DELETE journal) and `bench/immudb/` (immudb at the pinned commit, in-process
`pkg/database` and the pinned server over gRPC on 127.0.0.1:3324).
`bench/run.sh` runs both, `bench/report.py` takes the median. Raw data:
`build/bench/results.jsonl`.

## Workload

Table `orders(id INTEGER PRIMARY KEY, customer TEXT, total REAL)`, the same in
every engine (immudb: `VARCHAR[64]`, `FLOAT`).

| Workload | What | Size |
| --- | --- | --- |
| `insert_single` | one-row insert, one transaction each | 1,000 |
| `insert_batch` | 100 rows per transaction | 100 transactions |
| `update_single` | `total = total + 1` by key, one transaction each | 1,000 |
| `read_point` | `SELECT customer, total` by key, no transaction | 200,000 |

Differences in statement shape: the SQLite driver uses prepared statements and
100 single-row `INSERT`s inside `BEGIN`/`COMMIT`; the immudb driver sends
literal SQL and one 100-row `INSERT`. Both are one transaction of 100 rows.

## Durability: read this before the numbers

- SQLite rows run with `synchronous = FULL`. Rows without "no-fullfsync"
  also set `fullfsync` and `checkpoint_fullfsync`, so commits use
  `F_FULLFSYNC` on macOS and flush the drive cache, as immudb's Go
  `File.Sync` does. That is the like-for-like comparison.
- "no-fullfsync" rows use plain `fsync()`, which on macOS does not flush the
  drive cache. They show CPU cost, not durable throughput.
- immudb runs with its defaults: synced commits with a group-commit wait
  (about 5 ms) before syncing the value log, transaction log and commit log.
  About 20 ms per commit with one client. Indexing is asynchronous.
- So the durable write rows compare durability policies as much as engines.
  Single client only; immudb's group commit would gain with concurrency,
  which this benchmark does not measure.

Machine: Darwin 27.2.0 arm64, Apple M4 Max. Repetitions: 3; every figure is the median.

### Single-row insert, one transaction each (`insert_single`)

| Engine | ops/s | tx/s | p50 ms | p99 ms | vs sqlite-wal | disk MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| sqlite-wal | 218 | 218 | 4.262 | 5.538 | 1.00× | 4.16 |
| immu-sqlite-wal | 200 | 200 | 5.157 | 9.634 | 0.92× | 4.67 |
| sqlite-delete | 65 | 65 | 15.488 | 19.097 | 0.30× | 0.04 |
| immu-sqlite-delete | 61 | 61 | 16.585 | 19.963 | 0.28× | 0.52 |
| sqlite-wal no-fullfsync | 28,161 | 28,161 | 0.034 | 0.058 | 129.05× | 4.16 |
| immu-sqlite-wal no-fullfsync | 15,353 | 15,353 | 0.060 | 0.139 | 70.35× | 4.67 |
| sqlite-delete no-fullfsync | 5,864 | 5,864 | 0.166 | 0.254 | 26.87× | 0.04 |
| immu-sqlite-delete no-fullfsync | 3,335 | 3,335 | 0.292 | 0.444 | 15.28× | 0.52 |
| immudb-embedded | 48 | 48 | 20.807 | 24.077 | 0.22× | 5.43 |
| immudb-server | 46 | 46 | 21.685 | 26.270 | 0.21× | 5.45 |

### Batch insert, 100 rows per transaction (`insert_batch`)

| Engine | ops/s | tx/s | p50 ms | p99 ms | vs sqlite-wal | disk MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| sqlite-wal | 21,690 | 217 | 4.228 | 5.541 | 1.00× | 4.16 |
| immu-sqlite-wal | 14,637 | 146 | 6.256 | 16.343 | 0.67× | 6.71 |
| sqlite-delete | 6,338 | 63 | 15.778 | 18.007 | 0.29× | 0.31 |
| immu-sqlite-delete | 5,481 | 55 | 18.489 | 21.021 | 0.25× | 2.62 |
| sqlite-wal no-fullfsync | 1,979,414 | 19,794 | 0.052 | 0.067 | 91.26× | 4.16 |
| immu-sqlite-wal no-fullfsync | 175,356 | 1,754 | 0.526 | 1.849 | 8.08× | 6.71 |
| sqlite-delete no-fullfsync | 430,293 | 4,303 | 0.239 | 0.293 | 19.84× | 0.31 |
| immu-sqlite-delete no-fullfsync | 112,064 | 1,121 | 0.891 | 1.050 | 5.17× | 2.62 |
| immudb-embedded | 4,126 | 41 | 23.923 | 26.893 | 0.19× | 8.55 |
| immudb-server | 4,067 | 41 | 24.642 | 27.613 | 0.19× | 8.56 |

### Single-row update, one transaction each (`update_single`)

| Engine | ops/s | tx/s | p50 ms | p99 ms | vs sqlite-wal | disk MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| sqlite-wal | 223 | 223 | 4.250 | 5.731 | 1.00× | 4.43 |
| immu-sqlite-wal | 198 | 198 | 5.179 | 10.245 | 0.89× | 7.23 |
| sqlite-delete | 65 | 65 | 15.395 | 18.564 | 0.29× | 0.31 |
| immu-sqlite-delete | 60 | 60 | 16.737 | 20.183 | 0.27× | 3.07 |
| sqlite-wal no-fullfsync | 40,896 | 40,896 | 0.023 | 0.033 | 183.67× | 4.43 |
| immu-sqlite-wal no-fullfsync | 15,868 | 15,868 | 0.059 | 0.102 | 71.26× | 7.23 |
| sqlite-delete no-fullfsync | 5,674 | 5,674 | 0.173 | 0.256 | 25.48× | 0.31 |
| immu-sqlite-delete no-fullfsync | 2,858 | 2,858 | 0.333 | 0.550 | 12.83× | 3.07 |
| immudb-embedded | 48 | 48 | 20.812 | 23.974 | 0.21× | 14.42 |
| immudb-server | 45 | 45 | 22.241 | 25.260 | 0.20× | 14.43 |

### Point read by primary key (`read_point`)

| Engine | ops/s | tx/s | p50 ms | p99 ms | vs sqlite-wal | disk MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| sqlite-wal | 1,223,010 | – | 0.001 | 0.002 | 1.00× | 4.43 |
| immu-sqlite-wal | 1,263,552 | – | 0.001 | 0.002 | 1.03× | 7.23 |
| sqlite-delete | 390,020 | – | 0.002 | 0.006 | 0.32× | 0.31 |
| immu-sqlite-delete | 387,115 | – | 0.002 | 0.006 | 0.32× | 3.07 |
| sqlite-wal no-fullfsync | 1,548,419 | – | 0.001 | 0.001 | 1.27× | 4.43 |
| immu-sqlite-wal no-fullfsync | 1,545,989 | – | 0.001 | 0.001 | 1.26× | 7.23 |
| sqlite-delete no-fullfsync | 412,233 | – | 0.002 | 0.003 | 0.34× | 0.31 |
| immu-sqlite-delete no-fullfsync | 404,880 | – | 0.002 | 0.004 | 0.33× | 3.07 |
| immudb-embedded | 117,628 | – | 0.008 | 0.022 | 0.10× | 14.42 |
| immudb-server | 12,852 | – | 0.076 | 0.132 | 0.01× | 14.44 |

`disk MB` in WAL mode includes the `-wal` file, which is not truncated after
checkpoints. immudb's figure is its whole data directory, index included;
the server's also includes its system databases (about 14 KB).

## Reading the results

- **Durable writes (fullfsync), one row per transaction:** immu-sqlite costs
  about 8–11% against plain SQLite in WAL mode (5.2 ms against 4.3 ms per
  commit) and about 7% in DELETE mode. It commits about 4× as many
  transactions per second as immudb (about 20 ms per commit).
- **Durable writes, 100 rows per transaction:** immu-sqlite in WAL mode
  reaches 0.67× of plain SQLite (6.3 ms per transaction against 4.2 ms), and
  about 3.5× immudb.
- **CPU cost alone (no-fullfsync):** about 1.8× plain SQLite per single-row
  insert in WAL mode (60 µs against 34 µs; updates 59 µs against 23 µs), and
  about 10× for a 100-row batch (5.3 µs per row against 0.5 µs).
- **Reads:** immu-sqlite reads the plain table, so it reads at SQLite speed.
  The WAL rows with and without fullfsync differ by about 25% because the
  read phase (about 0.15 s) starts right after the write phases (CPU state),
  for plain SQLite and immu-sqlite alike. immudb in-process reads at about
  0.1× SQLite WAL, over gRPC at about 0.01×.
- **Disk:** immu-sqlite's DELETE-mode file is 3.07 MB against 0.31 MB for
  11,000 rows and 12,000 entries: every version is kept twice (live row and
  encoded entry, with its hash and key index). immudb uses 14.4 MB, mostly its
  B-tree index.

## Before and after the optimizations

Same machine, same workload, medians of 3 (WAL mode, p50):

| Measure | Unoptimized | Round 1 | Round 2 | Plain SQLite |
| --- | ---: | ---: | ---: | ---: |
| Durable single-row insert | 5.21 ms | 5.17 ms | 5.16 ms | 4.26 ms |
| Durable 100-row transaction | 10.23 ms | 7.12 ms | 6.26 ms | 4.23 ms |
| CPU per single-row insert (no-fullfsync) | 105 µs | 63 µs | 60 µs | 34 µs |
| CPU per 100-row transaction (no-fullfsync) | 4.29 ms | 0.68 ms | 0.53 ms | 0.05 ms |
| DELETE-mode file after the run | 3.83 MB | 3.07 MB | 3.07 MB | 0.31 MB |

Round 1 (`src/immu.c`, plan-changes items 14 and 15):

1. **Statement cache.** `immu_record()` prepared 12–15 statements per row;
   they are now cached per connection, owned by an internal eponymous virtual
   table so that `sqlite3_close()` still succeeds.
2. **No re-preparation.** Cached statements with a bound key and `ORDER BY`
   (now `CAST(?1 AS INTEGER)`) and `PRAGMA` reads (now table-valued pragmas)
   were re-prepared on every use. A test fails if that returns.
3. **One-pass finalizing.** `_immu_entries` is keyed by `(tx_id, key)`, so
   finalizing sets `idx` in place instead of deleting and reinserting every
   entry twice.

Round 2 (plan-changes item 16):

4. **Catalog cache.** Table, column and limit definitions are cached per
   connection and invalidated by a `catalog_version` that triggers set to a
   new random value on every catalog change. Per row, about 15 small queries
   became about 5: one for pragmas, frozen flag and catalog version, one for
   the boundary and entry count, the entry upsert (`INSERT ... ON CONFLICT
   ... RETURNING`), and the count update.
5. **SHA-256 instructions.** On ARMv8 with SHA-256 (Apple M-series) the hash
   uses the CPU's SHA-256 instructions; it was about 14% of the CPU profile
   before. Elsewhere the portable C is used; both are tested.

## Where the remaining time goes

Profile of the 100-row batch before step 5: `pwrite` to the WAL about 15%
(immu-sqlite writes the entry, its key index, the transaction row and tree
nodes as well as the row), SHA-256 about 14% (now reduced), and SQLite's own
statement execution for the five statements per row. A GPU would not help
here: each row hashes about 100 bytes, far below what a GPU offload's
latency can pay for. What remains is mostly the price of writing each version
a second time, plus its index.

## Phase 1: proofs and signatures

Run of 2026-11-15 after Phase 1 (signed states, proofs, latest claims, C
verifier; commit `5555b5e` plus the bench fix), same machine, 3 repetitions,
medians. Write and read tables of this run match the ones above within
noise. Workloads on the same 11,000-row table: `state` (2,000 signed states),
`prove_row` (2,000 row proofs by random key, each proving from the previous
proof's target, as a client advances its trusted state), `verify_row`
(verifying those proofs). For the immudb server, `client.VerifyRow` proves
and verifies in one call (`prove_verify_row`).

### Signed state (`state`)

| Engine | ops/s | tx/s | p50 ms | p99 ms | vs immu-sqlite-wal | disk MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| immu-sqlite-wal | 169,348 | – | 0.005 | 0.008 | 1.00× | 7.23 |
| immu-sqlite-delete | 52,051 | – | 0.018 | 0.025 | 0.31× | 3.07 |
| immu-sqlite-wal no-fullfsync | 169,866 | – | 0.005 | 0.007 | 1.00× | 7.23 |
| immu-sqlite-delete no-fullfsync | 52,429 | – | 0.018 | 0.026 | 0.31× | 3.07 |
| immudb-embedded | 66,286 | – | 0.015 | 0.019 | 0.39× | 14.42 |
| immudb-server | 12,412 | – | 0.078 | 0.134 | 0.07× | 14.44 |

### Prove a row (`prove_row`)

| Engine | ops/s | tx/s | p50 ms | p99 ms | vs immu-sqlite-wal | disk MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| immu-sqlite-wal | 7,788 | – | 0.133 | 0.158 | 1.00× | 7.23 |
| immu-sqlite-delete | 4,095 | – | 0.246 | 0.317 | 0.53× | 3.07 |
| immu-sqlite-wal no-fullfsync | 7,677 | – | 0.135 | 0.151 | 0.99× | 7.23 |
| immu-sqlite-delete no-fullfsync | 4,148 | – | 0.244 | 0.301 | 0.53× | 3.07 |
| immudb-embedded | 20,264 | – | 0.050 | 0.066 | 2.60× | 14.42 |
| immudb-server | 6,604 | – | 0.150 | 0.247 | 0.85× | 14.44 |

### Verify a row (`verify_row`)

| Engine | ops/s | tx/s | p50 ms | p99 ms | vs immu-sqlite-wal | disk MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| immu-sqlite-wal | 2,530 | – | 0.395 | 0.436 | 1.00× | 7.23 |
| immu-sqlite-delete | 2,571 | – | 0.389 | 0.465 | 1.02× | 3.07 |
| immu-sqlite-wal no-fullfsync | 2,580 | – | 0.389 | 0.419 | 1.02× | 7.23 |
| immu-sqlite-delete no-fullfsync | 2,559 | – | 0.388 | 0.434 | 1.01× | 3.07 |
| immudb-embedded | 21,170 | – | 0.047 | 0.058 | 8.37× | 14.42 |

### Prove and verify a row (client) (`prove_verify_row`)

| Engine | ops/s | tx/s | p50 ms | p99 ms | vs immu-sqlite-wal | disk MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| immudb-server | 4,377 | – | 0.225 | 0.328 | – | 14.44 |

What the numbers mean:

- **Signatures dominate.** The first run of these workloads (before the
  signature cache) took 0.74 ms per state and 0.87 ms per proof; a profile
  put 84% of that in ECDSA (signing plus the self-check of every signature
  before publishing) with the portable micro-ecc. The extension now
  memoizes the last signatures by digest: consecutive states and proofs
  mostly target the same state, so each new state is signed once. A signed
  state now costs 0.005 ms (3× immudb in-process), a row proof 0.13 ms
  (immudb in-process 0.05 ms, server 0.15 ms).
- **Verification is ECDSA-bound** at about 0.39 ms per proof (immudb's Go
  verifier 0.05 ms, with Go's assembly-optimized P-256). The C verifier does
  more checks than immudb's client (strict decoding, Eh rebuilt from the
  transaction's entries), but those are microseconds; 93% is the P-256
  verification. A faster P-256 is the remaining lever (not done).
- **Proofs are the same size**: 7,830 bytes on average for immu-sqlite, 7,866
  for immudb, for the same rows and the same trust chain.
- DELETE journal mode proves at about half the rate of WAL (more page reads
  outside a WAL snapshot).

Fairness: immudb-server rows include gRPC over loopback; immu-sqlite and
immudb-embedded are in-process. Embedded `prove_row` excludes protobuf
marshalling (about 6 µs), immu-sqlite returns protobuf bytes. `prove_verify_row`
includes the client's file-backed state cache and always targets the latest
transaction.

## Phase 2: the SQL layer

Run of 2026-11-15 after Phase 2 (commit `1fa1af6`), 3 repetitions,
medians. immu-sqlite engines now set up the ledger the way an application
does: `immu_init` plus `immu_enable('orders')`, no hand-written triggers.
New workloads: `alter_add_column` (20 nullable columns, one per
transaction), `enable_existing` (make a pre-filled 20,000-row table
tamper-evident: immu-sqlite `immu_enable(..., '{"backfill":"chunked"}')`
then `immu_backfill` until 0; immudb `CREATE TABLE` plus 1,000-row
`INSERT`s, how existing data gets into immudb), `audit` (one full
`immu_audit` over the whole ledger after every other workload).

The write, read and proof workloads match the Phase 1 run within noise
(durable single-row insert p50 4.29 ms against 4.26 ms for plain SQLite;
100-row transaction 6.23 ms against 4.33 ms; update 4.49 ms against
4.30 ms), so the SQL layer added no cost to the write path.

### ALTER TABLE ADD COLUMN (`alter_add_column`)

One ADD COLUMN per transaction, 20 fresh nullable columns on the 11,000-row orders table. immu-sqlite goes through immu_alter.

| Engine | ops/s | tx/s | p50 ms | p99 ms | vs sqlite-wal | disk MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| sqlite-wal | 200 | 200 | 5.202 | 5.408 | 1.00× | 4.43 |
| immu-sqlite-wal | 168 | 168 | 5.333 | 10.325 | 0.84× | 7.26 |
| sqlite-delete | 59 | 59 | 16.909 | 18.706 | 0.29× | 0.31 |
| immu-sqlite-delete | 66 | 66 | 14.795 | 17.934 | 0.33× | 3.08 |
| sqlite-wal no-fullfsync | 1,528 | 1,528 | 0.605 | 1.111 | 7.63× | 4.43 |
| immu-sqlite-wal no-fullfsync | 1,065 | 1,065 | 0.814 | 1.596 | 5.32× | 7.26 |
| sqlite-delete no-fullfsync | 1,252 | 1,252 | 0.724 | 1.227 | 6.25× | 0.31 |
| immu-sqlite-delete no-fullfsync | 782 | 782 | 1.216 | 1.662 | 3.90× | 3.08 |
| immudb-embedded | 52 | 52 | 18.770 | 22.557 | 0.26× | 14.46 |
| immudb-server | 51 | 51 | 18.875 | 22.980 | 0.25× | 14.48 |

### Make an existing 20,000-row table tamper-evident (`enable_existing`)

ops/s is rows per second; tx/s counts immudb transactions; p50/p99 are per call (immu-sqlite: immu_enable, then each immu_backfill; immudb: CREATE TABLE, then each INSERT of up to 1,000 rows). Plain SQLite has no counterpart.

| Engine | ops/s | tx/s | p50 ms | p99 ms | vs immu-sqlite-wal | disk MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| immu-sqlite-wal | 94,864 | 100 | 9.229 | 18.034 | 1.00× | 10.43 |
| immu-sqlite-delete | 46,347 | 49 | 20.591 | 22.795 | 0.49× | 7.36 |
| immu-sqlite-wal no-fullfsync | 251,196 | 264 | 3.867 | 6.217 | 2.65× | 10.43 |
| immu-sqlite-delete no-fullfsync | 237,411 | 249 | 4.215 | 4.493 | 2.50× | 7.36 |
| immudb-embedded | 29,191 | 31 | 29.820 | 75.264 | 0.31× | 19.27 |
| immudb-server | 28,925 | 30 | 30.966 | 76.157 | 0.30× | 19.29 |

### Full audit (`audit`)

One SELECT count(*) FROM immu_audit over the whole ledger; immudb has no equivalent (verification is per proof, client side).

| Engine | ops/s | tx/s | p50 ms | p99 ms | vs immu-sqlite-wal | disk MB |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| immu-sqlite-wal | 20 | – | 50.795 | 50.795 | 1.00× | 10.43 |
| immu-sqlite-delete | 19 | – | 52.685 | 52.685 | 0.96× | 7.36 |
| immu-sqlite-wal no-fullfsync | 22 | – | 45.949 | 45.949 | 1.11× | 10.43 |
| immu-sqlite-delete no-fullfsync | 22 | – | 45.066 | 45.066 | 1.13× | 7.36 |

What the numbers mean:

- **Adopting an existing table** with chunked backfill records about 95,000
  rows/s with durable commits, 3.3× immudb's batched `INSERT` (29,000 rows/s),
  in about one durable commit per 1,024 rows. Not like for like: the rows are
  already in SQLite and only get recorded, while immudb must ingest them;
  but this is what each takes to make that data tamper-evident.
- **`immu_alter`** adds about 0.1 ms to a durable `ALTER TABLE ADD COLUMN` in
  WAL mode (5.33 against 5.20 ms p50) and about 0.2 ms of CPU; it never
  rewrites rows. immudb's `ALTER` costs one of its commits (about 19 ms).
- **A full audit** of this ledger (about 2,200 transactions, 32,000 entries,
  31,000 live rows, every hash, tree node and row re-checked) takes about
  50 ms; immudb has no local equivalent.
- The enable transaction itself costs one durable commit (about 5 ms in WAL
  mode).

## Phase 3: replication to an immudb replica

`bench/run-replication.sh` (not part of `make bench`; about 10 minutes):
the pinned immudb server on 127.0.0.1, the real `build/bin/immu-ship`,
writers with `synchronous = FULL` and `fullfsync`. Workload: 2,000
committed transactions (1,500 single-row inserts, 400 updates, 100
transactions of 20 rows; 3,900 rows). One repetition per configuration.

| Measure | immu-ship sequential (first run) | immu-ship, window 10 | immudb's own replication |
| --- | ---: | ---: | ---: |
| Catch-up of 2,000 transactions, WAL file | 56 tx/s | 400 tx/s | 421 tx/s |
| Catch-up, DELETE file | 53 tx/s | 398 tx/s | – |
| Lag p50 / p99 following 20 tx/s (WAL) | 73 / 118 ms | 25 / 32 ms | – |
| Lag p50 / p99 following 40 tx/s (WAL) | 60 / 118 ms | 32 / 43 ms | – |
| Lag p50 / p99 following 20 tx/s (DELETE) | 72 / 129 ms | 23 / 35 ms | – |
| Lag p50 / p99 following 40 tx/s (DELETE) | 2,985 / 4,006 ms (growing) | 53 / 436 ms | – |
| Writer commit p50 / p99, WAL 20 tx/s, alone → with shipper | 5.4 / 10.3 → 5.2 / 12.6 ms | 5.4 / 9.5 → 4.9 / 8.9 ms | – |
| Writer commit p50 / p99, WAL 40 tx/s, alone → with shipper | 5.1 / 9.3 → 7.2 / 13.8 ms | 5.1 / 9.4 → 8.9 / 17.1 ms | – |

What the numbers mean:

- **Each replicated transaction costs one durable commit on the replica**
  (about 20 ms with its group-commit wait and a full drive flush), whether
  immu-ship or immudb's replicator sends it. The first, sequential shipper
  therefore topped out near 50 tx/s; the decision's rule ("add a window if
  the load test shows lag") applied, and with 10 calls in flight the
  replica groups commits as it does for its own replicator: immu-ship now
  catches up as fast as immudb replicates (400 against 421 tx/s), and both
  replicas end byte-for-byte the same size, since both wrote the same
  transactions.
- **Lag** is a few tens of milliseconds at steady rates. Ceiling runs
  (10 s): in WAL mode the shipper keeps up to the writer's own maximum (at
  200 tx/s offered, the writer reached 132 tx/s with lag p99 81 ms). In
  DELETE (rollback journal) mode, a writer committing flat out (about
  66 tx/s with full flushes) holds the database lock almost continuously
  and starves the shipper's read transactions; lag then grows (seconds).
  Use WAL mode with a replica, or keep DELETE-mode write rates moderate.
- **The writer** is not slowed in WAL mode at 20 tx/s and pays about 2–4 ms
  at 40 tx/s, partly from sharing one SSD with the replica on this machine.
- Fairness: everything on one machine and one SSD (loopback gRPC); a replica
  on another machine would not compete for the drive. immudb's replicator
  settings at the pinned commit were its defaults (`replicationCommitConcurrency
  = 10`, `prefetchTxBufferSize = 100`, `waitForIndexing = false`);
  immu-ship sends `wait-for-indexing = true`, which measured no slower.

## Phase 4: the current-value index

Run of 2026-11-15 after Phase 4 (commit `3cc85a1`), `bench/run.sh
build/bench-p4 3 -reads 200000`, 3 repetitions, medians, 16 minutes. New
engines `immu-sqlite-idx-wal` and `immu-sqlite-idx-delete` set up the ledger
with `immu_init('bench', '{"index": true}')`; the setup checks that every
finalized transaction carries a root and the plain engines carry none.
Full report: `build/bench-p4/report.md` (regenerate with the command above).
Other processes used some CPU during the run.

New workloads: `prove_latest` (`immu_verifiable_latest` for 2,000 random
existing ids, trusted = the previous answer's state), `verify_latest`
(`immu_verify_latest` on those answers), `prove_absent` (2,000 ids never
written, every answer verified as absent with `IMMU_REQUIRE_PROOF`). **immudb
has no current-value or absence proof**: `VerifiableSQLGet` proves that an
entry is included, not that it is the latest one, so there is no immudb line
for these three.

### What the index costs on writes (p50 ms, index off → on)

| Workload | WAL durable | WAL no-fullfsync | DELETE durable | DELETE no-fullfsync | immudb-embedded |
| --- | ---: | ---: | ---: | ---: | ---: |
| `insert_single` | 5.145 → 5.206 | 0.062 → 0.101 | 15.79 → 16.42 | 0.301 → 0.452 | 20.58 |
| `insert_batch` (100 rows) | 6.29 → 16.56 | 0.559 → 8.112 | 17.10 → 26.01 | 0.912 → 9.447 | 23.84 |
| `update_single` | 5.141 → 5.226 | 0.061 → 0.128 | 16.35 → 17.20 | 0.350 → 0.605 | 20.70 |
| `alter_add_column` | 5.264 → 5.354 | 0.830 → 0.965 | 15.66 → 15.85 | 1.154 → 1.453 | 19.51 |
| `enable_existing` (per call) | 9.26 → 63.23 | 3.99 → 45.60 | 20.66 → 86.34 | 4.25 → 50.29 | 31.83 |

- Durable single-row commits barely notice the index: it hides under the
  fsync (+0.06 to 0.8 ms). Without full flushes it is +40 to 150 µs per
  transaction.
- **Per changed row the index costs about 75–85 µs** (batches; confirmed
  at 67 µs by `build/test_index ... 10000`). The decision's budget
  (phase3-4 §6) expected a cost comparable to the ledger's own ~7 µs per
  row; it is about 9 times that. Durable WAL batches fall from 14,795 to
  5,504 rows/s (immudb: 4,158), and `enable_existing` from 96.6k to 16.1k
  rows/s, now **slower than immudb's 28k rows/s** for the same load.
- Disk: 7.36 MB → 13.68 MB (+86%) for the final DELETE-mode file; 75,944
  `_immu_index` rows for 32,030 entries.
- Update p99 jumps (WAL durable 9.4 → 16.8 ms; no-fullfsync 0.11 →
  1.99 ms).
- `audit` with the tree rebuild: 109 → 139 ms (+28%), clean.
- Reads, `state`, `prove_row`, `verify_row`: unchanged within noise.

### Current-value and absence proofs (WAL durable, p50)

| | Index off (signed claim) | Index on (proof) | immudb |
| --- | ---: | ---: | --- |
| `prove_latest` | 0.901 ms, ~8.4 KB | 0.182 ms, ~9.1 KB | none |
| `verify_latest` | 1.130 ms, strength CLAIMED | 0.746 ms, strength PROVEN, `IMMU_REQUIRE_PROOF` | none |
| `prove_absent` | not available (claim only) | 0.036 ms, ~0.9 KB | none |
| verify absent | – | 0.35–0.37 ms | none |

With the index, answering is about 5 times faster than without, because a
claim needs a fresh ECDSA signature per call (2,000 answers made 2,500
signer calls; the index engines made none beyond the memoized state
signature). DELETE-mode engines are about 2 times slower to prove.

### Verdict

The exit test's measurement is done: proofs work and are cheap, and
single-row durable writes pay almost nothing. Bulk writes and backfill pay
too much. Phase 4b (below) changes the storage and the update path.

## Phase 4b: index write cost

Run of 2026-11-15 after commit `06b7d22`. Same machine and SQLite 3.54.1
as Phase 4. The Phase 4 code (identical `src/` at `145683b` and `108792e`)
and the Phase 4b code ran the same subset of workloads, interleaved per
repetition, 3 repetitions, medians:
`bench/p4b.sh build/bench-p4b 3 <phase-4 bench binary>`, then
`python3 -I bench/p4b_compare.py build/bench-p4b` (output in
`build/bench-p4b/comparison.txt`, raw JSONL beside it). Workloads
`insert_single, insert_batch, update_single, prove_latest, verify_latest,
prove_absent, enable_existing, audit`, engines `immu-sqlite-wal`,
`-idx-wal`, `-delete`, `-idx-delete`, durable and no-fullfsync, default
sizes. immudb-embedded ran `insert_single, insert_batch, update_single,
enable_existing` in the same loop. The subset skips `read_point`, `state`,
`prove_row`, `verify_row` and `alter_add_column`, so absolute numbers can
differ slightly from the full Phase 4 run. **Other processes used CPU
during the run**: load average 1.9–3.2 on the machine; the top consumers
sampled between repetitions were the Claude desktop renderer (up to 54%),
`duetexpertd` (76% once), XProtect, WindowServer and a `voxunel` process
(about 20–25%). Before and after alternate, so both saw the same load.

### What changed

The tree, its roots, hashes, proofs and the `immu.idx` metadata are
unchanged (`tests/vectors/smt.json`, `index_extra.json`, `make index`,
`gate-idx`, `vectors-check` pass unchanged). Only storage and the update
path changed (`src/immu_index.c`; plan-changes 33):

1. **Chunked key.** `_immu_index` is keyed by `path` alone, a chunk byte,
   the first 4·g bits of K and a heap position within four levels. The
   nodes of four levels under one prefix are adjacent in the b-tree, and a
   node and its sibling are in the same chunk. A root-to-leaf path touches
   about depth/4 pages instead of one row per level scattered by depth
   (the old key sorted by depth first). The walk down reads one chunk per
   query (5 range reads instead of 17 node-and-sibling reads at 10k keys).
2. **Batched update.** Changes are queued and applied by one depth-first
   pass over the sorted keys: shared upper paths are read and written once,
   each node at most once, the last change of a key wins. A row change
   flushes at once (same statement, same transaction, as before);
   `immu_backfill`, inline backfill and `immu_index_enable` flush once per
   call, still inside the call.
3. **No nested statement journals.** Profiling the Phase 4 code showed the
   largest single cost was not hashing or b-tree reads but SQLite's
   statement journal: every upsert ran as a nested statement with its own
   savepoint, so each page it touched was copied again (one 4 KiB copy per
   node), which overflowed the journal's 64 KiB in-memory limit and sent
   the rest of the transaction's copies to a temp file (`pwrite`). The node
   writes are now `INSERT OR IGNORE` (multi-row) and `UPDATE OR IGNORE`,
   which SQLite runs without a journal of their own; the caller's statement
   still journals each page once and undoes the writes on failure. The flush
   knows which nodes exist, and every statement's change count is checked,
   so nothing is ignored silently.

The fallback named in phase3-4 §6 (both child hashes per internal row) was
not used: reads were not the bottleneck once a chunk is one query, and
wider rows would put fewer nodes on a page.

### Writes, p50 ms (Phase 4 → Phase 4b)

| Workload | WAL durable | WAL no-fullfsync | DELETE durable | DELETE no-fullfsync | immudb-embedded |
| --- | ---: | ---: | ---: | ---: | ---: |
| `insert_single`, index off | 4.325 → 4.380 | 0.062 → 0.062 | 15.10 → 14.81 | 0.303 → 0.294 | 20.43 |
| `insert_single`, index on | 5.130 → 4.406 | 0.102 → 0.087 | 15.57 → 15.27 | 0.450 → 0.402 | |
| `insert_batch` (100 rows), off | 6.258 → 6.267 | 0.552 → 0.562 | 17.58 → 16.13 | 0.915 → 0.912 | 24.71 |
| `insert_batch` (100 rows), on | 16.45 → 12.22 | 7.945 → 5.050 | 26.07 → 21.75 | 9.306 → 5.240 | |
| `update_single`, off | 4.364 → 4.308 | 0.059 → 0.061 | 15.08 → 15.45 | 0.348 → 0.350 | 20.65 |
| `update_single`, on | 5.167 → 4.605 | 0.129 → 0.094 | 16.06 → 15.17 | 0.585 → 0.456 | |
| `enable_existing` (per call), off | 8.99 → 9.17 | 3.74 → 3.81 | 18.85 → 18.88 | 4.25 → 4.22 | 31.75 |
| `enable_existing` (per call), on | 56.00 → 30.12 | 44.95 → 17.95 | 84.39 → 56.31 | 49.73 → 20.31 | |

Index-off engines are unchanged within noise (the code path is not taken).

Backfill throughput (`enable_existing`, rows/s, index on):

| | WAL durable | WAL no-fullfsync | DELETE durable | DELETE no-fullfsync |
| --- | ---: | ---: | ---: | ---: |
| Phase 4 | 16,483 | 21,799 | 11,678 | 19,939 |
| Phase 4b | **30,170** | **56,049** | 17,897 | 47,563 |
| immudb-embedded | 28,252 | | | |

Durable 100-row batches with the index: 5,592 → 7,271 rows/s (WAL),
immudb 4,090. Update p99 with the index, WAL durable: 18.1 → 13.6 ms.

### Per changed row

| Measure | Phase 4 | Phase 4b | Target |
| --- | ---: | ---: | ---: |
| `build/test_index <dir> bench 10000` (CPU, single-row WAL transactions, index on − off) | 66.9 µs | 38.4 µs | |
| `insert_batch`, WAL no-fullfsync, (on − off) / 100 | 73.9 µs | 44.9 µs | ≤ 15–20 µs |
| `enable_existing`, WAL no-fullfsync, 1/(rows/s on) − 1/(rows/s off) | 42.0 µs | 13.9 µs | ≤ 15–20 µs |
| `insert_single`, WAL no-fullfsync, on − off | 40 µs | 25 µs | |
| `update_single`, WAL no-fullfsync, on − off | 70 µs | 33 µs | |
| `enable_existing` with the index vs immudb's 28k rows/s (WAL durable) | 16.5k | 30.2k | ≥ 28k |

**The backfill target is met; the per-row target for one change per
statement is not** (25–45 µs against 15–20).

### Where the remaining time goes (profiled, not estimated)

Profiles with macOS `sample` (1 ms interval) of `build/bench_sqlite`
built with `-fno-inline`, and of `build/test_index ... bench-on/-off 60000`:

- **Single-row transactions** (60,000 inserts, WAL, fullfsync off,
  inclusive samples of the insert loop): the in-statement tree update
  (`index_flush`: chunk reads 5%, node writes 7%) is 13% of the time with
  the index on. Commit-side cost is the rest of the difference:
  `sqlite3WalCheckpoint` rises from 6% (index off) to 30% (index on) and
  `unixSync` from 39% to 40% of a longer run, because each transaction
  dirties about five more pages (the chunks on the key's path), which the
  WAL writes and the checkpoint copies back.
- **100-row transactions** (one INSERT statement per row): a VFS shim
  counting statement-journal bytes (scratch diagnostic, not in the tree)
  shows the index-off ledger journals about 4 pages per row statement and
  never leaves memory; with the index on, about 10 pages per statement
  (histogram 6–19), and the first statement above 15 pages (64 KiB) moves
  the journal to a temp file for the rest of the transaction; this happened
  in each of the three transactions inspected (at rows 8, 38 and 44). Diagnostic run (one repetition, WAL
  no-fullfsync): `-pragma "PRAGMA temp_store=MEMORY"`, which keeps that
  journal in memory, takes `insert_batch` with the index from 5.77 to
  3.70 ms. The rest is commit-side: about 160–190 distinct pages per
  100-key transaction (each random key has its own leaf chunk; estimate from the chunk
  sizes, not counted) written to
  the WAL and checkpointed.
- Per-statement journaling and the extra pages per commit are inherent to
  keeping the tree in the same statement as the row (the contract: the
  committed file always holds the tree after its last transaction). Getting
  below them would need deferring the tree to finalize (the next
  transaction), which phase3-4 §6 rejected because publication and proofs
  of the last transaction would then have to compute the tree in memory;
  even then the first statement of each transaction would spill its
  journal. Not done.

### Proofs, audit, disk

- `prove_latest` 0.186 → 0.181 ms, `verify_latest` 0.748 → 0.753 ms,
  `prove_absent` 0.036 → 0.037 ms (WAL durable): unchanged.
- `audit` with the index: 137.5 → 139.2 ms (WAL durable), within noise.
- Disk: unchanged, 13,692,928 bytes for the final DELETE-mode file with
  the index (7,356,416 without), 75,895 `_immu_index` rows.

## Phase 5: packaging, adoption API, wrappers

Run of 2026-11-15, 21:58–22:20 CET, on commit `dbad66d`. The tree was
green first: `make test` exited 0 in 3:16 (log `build/p5-make-test.log`;
every suite reports 0 failures, `ship-e2e` passed on this run). Same machine
and SQLite 3.54.1 as before. The build for this run is identical to the
generated `build/dist/immu.c`: the input hashes in its header equal
`shasum -a 256 src/*`.

Load: no other agent was running. The load average was 1.7–2.9 during the
main run, which itself keeps about one core busy. Background processes:
`voxunel` (20–30% all the time), the Claude desktop renderer (up to 115%
for short periods) and WindowServer. Samples are in
`build/bench-p5/load.txt`.

Three measurements, all medians:

1. **Main benchmark**:
   `bench/run.sh build/bench-p5 3 -reads 200000`, 15:44 wall time, exit 0.
   The report is `build/bench-p5/report.md`, the raw data
   `build/bench-p5/results.jsonl`.
2. **Phase 4b vs Phase 5 A/B**: the Phase 4b code (`06b7d22`, built from
   `git archive` with the Makefile's `bench_sqlite` command line) and
   `build/bench_sqlite` at HEAD, interleaved, 5 repetitions. Engines
   `immu-sqlite-wal`, `-idx-wal`; fullfsync off, so CPU cost is not hidden
   behind F_FULLFSYNC. The script is `build/p5-ab/run_ab.sh`, the output
   `build/p5-ab/compare.md` (`bench/p5/compare_phases.py`). `bench.c` is
   unchanged since `06b7d22`.
3. **Phase 5's own measurements**: `bench/p5/run.sh build/bench-p5x 5`
   (driver `bench/p5/p5bench.c`), 3:08, exit 0. The report is
   `build/bench-p5x/report.md`.

Phase 4b ran only a subset of workloads (`build/bench-p4b/after.jsonl`). The
Phase 4b baseline below therefore comes from that subset where it exists.
For `read_point`, `state`, `prove_row` and `verify_row` it comes from the
full Phase 4 run (`build/bench-p4`); 4b changed only `src/immu_index.c`.

### Against SQLite and immudb (WAL, durable: fullfsync on; p50 ms / ops/s)

| Workload | sqlite-wal | immu-sqlite-wal | immu-sqlite-idx-wal | immudb-embedded | immudb-server | immu-sqlite p50, Phase 4b → 5 (index off / on) |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| `insert_single` | 4.253 / 222 | 4.370 / 209 | 4.416 / 205 | 19.80 / 50 | 21.00 / 47 | 4.380 → 4.370 / 4.406 → 4.416 |
| `insert_batch` (100 rows) | 4.293 / 21,704 | 6.199 / 15,608 | 12.27 / 7,188 | 23.56 / 4,284 | 23.89 / 4,169 | 6.267 → 6.199 / 12.22 → 12.27 |
| `update_single` | 4.253 / 224 | 4.308 / 212 | 5.048 / 201 | 19.81 / 50 | 20.95 / 47 | 4.308 → 4.308 / 4.605 → 5.048 ¹ |
| `read_point` | 0.001 / 1,245,299 | 0.001 / 1,256,408 | 0.001 / 1,333,787 | 0.008 / 117,944 | 0.075 / 12,959 | unchanged |
| `state` (signed) | – | 0.008 / 118,308 | 0.009 / 102,417 | 0.015 / 65,434 | 0.079 / 12,277 | 0.007 → 0.008 / 0.008 → 0.009 ² |
| `prove_row` (signed) | – | 0.138 / 7,424 | 0.140 / 7,313 | 0.050 / 20,110 | 0.152 / 6,513 | 0.137 → 0.138 / 0.139 → 0.140 |
| `verify_row` | – | 0.389 / 2,559 | 0.392 / 2,498 | 0.047 / 21,197 | 0.218 ³ | 0.387 → 0.389 / 0.385 → 0.392 |
| `prove_latest` | – | 0.905 / 920 (claim) | 0.182 / 5,610 (proof) | – ⁴ | – ⁴ | 0.898 → 0.905 / 0.181 → 0.182 |
| `enable_existing` (rows/s) | – | 9.249 / 95,293 | 32.00 / 29,421 | 31.84 / 28,150 | 31.76 / 28,575 | 9.169 → 9.249 / 30.12 → 32.00 ¹ |
| `audit` (whole ledger) | – | 114.4 | 146.7 | – | – | 104.7 → 114.4 / 139.2 → 146.7 ⁵ |

¹ Within noise. The per-repetition p50 overlaps. Durable single-row WAL
commits flip between about 4.3 and 5.1 ms in some repetitions, as in
Phases 4 and 4b (4b `update_single`, index on: 4.47–5.20 ms; Phase 5:
4.41–5.13 ms). `enable_existing` with the index: 4b 30.0–30.1, Phase 5
30.0–32.4.
² Real, about +1 µs per call. See the A/B below. The timer resolution is
1 µs, so p50 shows only 7 → 8; ops/s give 136,547 → 118,308 (Phase 4, index
off).
³ immudb-server `prove_verify_row` (client `VerifyRow`, round trip
included). The server has no separate verify step.
⁴ immudb has no current-value or absence proof.
⁵ Across sessions. The interleaved A/B gives +1.5% to +3.4%.

Ratios at Phase 5, WAL durable, index off:

- **Against SQLite**: single-row inserts at 0.94× SQLite's throughput,
  single-row updates at 0.95×, 100-row batches at 0.72×, point reads at
  1.01×.
- **Against immudb-embedded**:
  - writes 4.2× (`insert_single`), 3.6× (`insert_batch`), 4.2×
    (`update_single`) its throughput;
  - point reads 10.7×, signed state 1.8×;
  - `prove_row` 0.37× (immudb is 2.7× faster), `verify_row` 0.12× (the
    C verifier with P-256 takes 0.39 ms; Go's takes 0.047 ms);
  - backfill 3.4× without the index, 1.05× with it.
- **Against immudb-server**: `prove_row` 1.14×, point reads 97×.

### Did P3 or P5 cost anything? (interleaved A/B, fullfsync off, mean µs per op)

| Workload | engine | Phase 4b `06b7d22` | Phase 5 HEAD | Δ | per-repetition spread overlaps? |
| --- | --- | ---: | ---: | ---: | --- |
| `insert_single` | wal / idx-wal | 65.37 / 89.68 | 65.49 / 87.84 | +0.2% / −2.1% | yes / yes: noise |
| `insert_batch` (per row) | wal / idx-wal | 6.15 / 48.30 | 6.07 / 48.03 | −1.3% / −0.6% | yes / yes: noise |
| `update_single` | wal / idx-wal | 64.90 / 120.85 | 63.65 / 119.16 | −1.9% / −1.4% | yes / yes: noise |
| `state` | wal / idx-wal | 7.21 / 8.25 | 8.20 / 9.23 | **+0.99 / +0.98 µs (+14% / +12%)** | no: every repetition |
| `prove_row` | wal / idx-wal | 130.83 / 133.75 | 131.99 / 134.30 | +0.9% / +0.4% | yes / yes: noise |
| `verify_row` | wal / idx-wal | 386.98 / 384.71 | 385.75 / 389.30 | −0.3% / +1.2% | yes / yes: noise |
| `audit` (smaller ledger) | wal / idx-wal | 34,970 / 50,401 | 36,156 / 51,169 | +3.4% / +1.5% | yes / no |

- **Write path: no cost.** P3 (per-connection state as function user data
  instead of `sqlite3_set_clientdata`) and P6 (`synchronous` set at
  registration) are within noise in every write workload, durable and not
  (also against Phase 4b's subset run above).
- **Publication: `state` costs about 1 µs more per call.** This matches
  the P5 design, one cached statement per publication call to compare the
  schema cookie and catalog version (`src/immu.c`, "structure check").
  The A/B cannot tell P5 apart from P3's lookup of the connection state.
  `prove_row` (135 µs) carries the same 1 µs, which is within its noise.
- **Verification: no cost.**
- `audit` +1.5% to +3.4%, small. The cross-session +5% to +9% in the main
  table is mostly session drift: Phase 4 and Phase 4b differ by 4% on the
  same audit code.

### (a) Static vs loadable, (b) amalgamation vs `src/` build

`bench/p5/p5bench.c` built three times against one pinned SQLite 3.54.1
object (`-O2 -DSQLITE_THREADSAFE=0`, extension loading on), all at -O2:

- **p5-src**: `src/immu.c` + `src/immu_verify.c`, `immu_register`;
- **p5-amalg**: `build/dist/immu.c`, `immu_register`;
- **p5-load**: `build/dist/immu.dylib` through `sqlite3_load_extension`.

The runs were interleaved with the order rotated per repetition. Each run
used a fresh file: WAL, durable, 1,000 single inserts, 100 × 100-row
batches, 1,000 updates, 2,000 `immu_state()`, 2,000 chained
`immu_verifiable_sql_get`. **Unsigned**, because the loadable build has no
C signer API, so all three run the same thing. 5 repetitions; p50 ms, with
the mean in µs for the two publication workloads:

| Workload | p5-src | p5-amalg | p5-load |
| --- | ---: | ---: | ---: |
| `insert_single` | 4.321 | 4.303 | 4.296 |
| `insert_batch` | 6.228 | 6.206 | 6.223 |
| `update_single` | 4.289 | 4.290 | 4.270 |
| `state` (mean µs) | 14.5 | 16.0 | 16.4 |
| `prove_row` (mean µs) | 134.0 | 132.9 | 133.6 |

`state` has p50 0.014 ms in all three. The mean differs through a few
outliers (p99 0.022 / 0.046 / 0.047 ms), and the per-repetition p50s
overlap.

- **(a) No cost to the loadable path once loaded.** Calls through
  `sqlite3_api` are not measurable against these workloads. The cost is
  in loading, per connection; see (c).
- **(b) No difference** between the amalgamation and the `src/` build.

### (c) Cost of registration (connection per request)

Ledger file: `build/bench-p5x/data/p5-src.db`, 11,000 rows, 2,101
transactions, as the main bench after `update_single`. 300 iterations × 3
repetitions, plain and immu alternating; p50 ms:

| Step | plain SQLite | immu, static | immu, loadable |
| --- | ---: | ---: | ---: |
| `sqlite3_open_v2` | 0.031 | 0.031 | 0.032 |
| registration (`immu_register` / `load_extension`) | – | 0.207 | 0.326 |
| `SELECT count(*) FROM immu_check` (0 rows) | – | 0.047 | 0.053 |
| first `immu_state()` on the connection | – | 0.054 | 0.058 |
| second `immu_state()` | – | 0.011 | 0.011 |
| point read by key | 0.204 (first statement) | 0.003 | 0.003 |
| `sqlite3_close` | 0.088 | 0.095 | 0.122 |
| **whole cycle** | **0.320** | **0.450** | **0.609** |

The plain connection's first point read (0.204 ms) and `immu_register`
(0.207 ms) are the same work: the first statement on a connection loads
the schema. After registration the point read takes 3 µs. So registration
costs almost nothing beyond what the application's first statement would
pay anyway. A connection per request that runs the checks and a publication
pays +0.13 ms static (+40% on a 0.32 ms cycle): `immu_check` 0.047, the
first publication's one-off 0.043 (structure check and statement
preparation), and 0.007 at close (finalizing the cached statements). The
loadable build adds 0.12 ms to load the library into the connection and
0.03 ms at close. Not measured: the first ledgered write on a fresh
connection (catalog load). Its durable commit (about 4.3 ms) would hide it.

### (d) SQL verify vs C verify

Chained proofs of 2,000 pseudo-random rows, signed with P-256 (an
in-process signer through `immu_set_signer`). The C verifier was given the
expectation as structs. The SQL verifier ran `SELECT
immu_verify_sql_entry(?1, ?2, ?3)` with the expectation as JSON text (built
untimed) and the previous call's returned state. 3 × 3 rounds of 2,000:

| | p50 ms | p99 ms | mean ms |
| --- | ---: | ---: | ---: |
| C `immu_verify_sql_entry` | 0.390 | 0.437 | 0.388 |
| SQL `immu_verify_sql_entry` | 0.416 | 0.478 | 0.414 |

The SQL path costs +26 µs (+7%). That is JSON parsing of the expectation and
the SQL call. Signature verification dominates
both.

### (e) First publication after a schema change (the P5 check rerun)

One connection, 300 iterations × 3 repetitions. Each iteration runs an
untimed `CREATE TABLE p5_schema_<k>(x)`, then times the first and the second
call. Unsigned; p50 ms:

| Call | first after DDL | steady | one-off cost |
| --- | ---: | ---: | ---: |
| `immu_state()` | 0.106 | 0.008 | ≈ 0.10 |
| `immu_verifiable_sql_get('orders', id, 0)` | 0.292 | 0.178 | ≈ 0.11 |
| plain point read (SQLite's own re-prepare) | 0.004 | 0.0005 | ≈ 0.004 |

Each connection pays about 0.1 ms once per schema change, on its first
publication call. That cost is the structure check over the ledgered table,
its triggers and columns, plus re-preparing the extension's cached
statements. Writes do not pay it. SQLite re-prepares a plain statement in
about 4 µs, so almost all of the 0.1 ms is the extension's.

### (f) Adoption cost in steps

The lines a user writes, taken from `README.md` (quick starts) and
`tests/wrappers/` (each environment ran under `make wrappers`). This is a
table of facts, not timing.

| Environment | Load step | Setup SQL (once, idempotent) | Schema and queries |
| --- | --- | --- | --- |
| C/C++ static | 2 lines (`#include "immu.h"`, `immu_register(db)`) + add `immu.c` to the build | 2: `immu_init('app')`, `immu_enable('t')` per table | unchanged |
| Python `sqlite3` | 1 line (`enable_load_extension; load_extension; disable`) | 2 | unchanged |
| Node `node:sqlite` | 1 option (`allowExtension: true`) + 1 line | 2 | unchanged |
| Bun `bun:sqlite` | 2 lines (`setCustomSQLite` on macOS, `loadExtension`) | 2 | unchanged |
| Rust `rusqlite` | 4 lines (`LoadExtensionGuard` block) | 2 | unchanged |
| sqlite3 CLI | 1 line (`.load ./immu`) | 2 | unchanged |
| immudb (any SDK) | run a server (binary or container, port 3322, change the default `immudb`/`immudb` credentials, create the database), add a client SDK, connect (options, `NewClient`, `OpenSession`: 3 statements in `bench/immudb/main.go`), keep a client state directory for verified reads | `CREATE TABLE` rewritten in immudb's dialect, e.g. `orders (id INTEGER, customer VARCHAR[64], total FLOAT, PRIMARY KEY id)` | every query moves from the app's SQLite driver to the SDK (`SQLExec`/`SQLQuery`); existing rows copied in transactions of at most 1,024 entries |

Optional in every environment: `SELECT * FROM immu_check` (1 statement),
and signing, either `immu_set_signer` in C or three SQL statements with the
host's crypto library (README, "Signing without C"). immudb's embedded mode
needs no server but is Go only and still needs the schema rewrite and the
query migration. Conditions on the immu-sqlite side: the table must be in
the supported subset (plan, "Supported SQLite subset"; `immu_enable`
rejects anything else with the reason), and the host SQLite must load
extensions. Apple's `/usr/bin/sqlite3`, `/usr/bin/python3` and Bun's
default SQLite cannot, and there only static linking works
(`docs/phase5-results.md`, N1–N4).

### Verdict

Phase 5 cost nothing on the write path or on verification. Publication pays
about 1 µs per call, consistent with the P5 structure-check guard (the A/B
does not separate it from P3). That is +14% on a
signed `immu_state()` (7 → 8 µs), which is still 1.8× immudb-embedded's throughput and
9.6× its server's, and within noise on `prove_row`. The loadable
build is as fast as the static one once loaded. Loading costs 0.12 ms per
connection, and a connection per request that runs `immu_check` and one
publication adds 0.13 ms (static) to a 0.32 ms plain cycle. The SQL
verifier is 7% slower than the C one. The first publication after a schema
change costs 0.1 ms once per connection. Against plain SQLite the durable
picture is unchanged from Phase 4b: 0.94–0.95× on single-row commits, 0.72×
on 100-row batches. Against immudb it is 3.6–4.2× faster on durable writes,
11× on point reads and 2.7× slower on proof generation in-process.
Adopting it takes one to four load lines and two SQL statements, with no
schema or query change.

## Prove and verify speed-up

Run of 2026-11-15, 23:33–23:46 CET, on commit `1ceb4e4` (working tree
clean except docs). Same machine (Apple M4 Max, macOS arm64), SQLite
3.54.1, immudb at the pinned commit, Go 1.26.5. Goal: proving and verifying
a row at least on par with immudb embedded.

The tree was green first, on this commit: `make test` exit 0 in 119 s,
`make sanitize` exit 0 (ASan + UBSan, now including `test_p256` in both limb
builds), `make test-dist` exit 0, `make wrappers` 14 passed, 0 failed, 0
skipped (logs `build/p6/make-*.log`, summary `build/p6/suites.txt`; a first
`make test` run failed in `dist-symbols` on unused table constants, fixed in
`1ceb4e4`, then all four passed).

Main benchmark: `bench/run.sh build/bench-p6 3 -reads 200000`, 13:32 wall
time, exit 0. Report `build/bench-p6/report.md`, raw data
`build/bench-p6/results.jsonl`, all medians of 3 repetitions. Before =
Phase 5 (`build/bench-p5`, same driver flags).

Load: no other agent was running. Load average 1.9–3.1 (the run itself
keeps about one core busy). Background: `voxunel` 12–27% throughout, short
peaks of Spotlight (`mds_stores`, `fseventsd` up to 16%), a `python3.12`
backend once at 48%, the Claude app up to 24%. Samples every 60 s in
`build/bench-p6/load.txt`.

### Result (WAL, durable; p50 ms / ops/s)

| Workload | Phase 5 | now | immudb embedded | immudb server | now vs embedded |
| --- | ---: | ---: | ---: | ---: | --- |
| `prove_row` (signed) | 0.138 / 7,424 | **0.037** / 27,974 | 0.050 / 20,286 | 0.151 / 6,571 | 1.38× its throughput |
| `verify_row`, plain API | 0.389 / 2,559 | **0.042** / 24,372 | 0.047 / 21,250 | 0.227 ¹ | 1.15× |
| `verify_row_keytable` (cached key table, every signature checked) | – | **0.024** / 42,582 | – | – | 2.0× |
| `verify_row_memo` (key table and signature memo) | – | **0.016** / 66,673 | – | – | 3.1× |
| `state` (signed) | 0.008 / 118,308 | 0.008 / 125,802 | 0.015 / 65,127 | 0.078 / 12,665 | 1.9× |
| `prove_latest`, index on (proof) | 0.182 / 5,610 | 0.049 / 20,847 | – ² | – ² | |
| `prove_latest`, index off (signed claim) | 0.905 / 920 | 0.430 / 1,906 | – ² | – ² | |
| `verify_latest`, index on | 0.755 / 1,316 | 0.069 / 14,494 | – ² | – ² | |
| `verify_latest`, index off | 1.131 / 878 | 0.096 / 10,475 | – ² | – ² | |
| `prove_absent`, index on | 0.037 / 26,097 | 0.012 / 82,389 | – ² | – ² | |

The index-on engine gives the same `prove_row` (0.037) and `verify_row`
(0.042, keytable 0.025, memo 0.016). Per-repetition p50s: `prove_row`
0.037/0.037/0.036, `verify_row` 0.042 in all three, immudb embedded
`prove_row` 0.0503–0.0505, `verify_row` 0.0469–0.0472: no overlap.

¹ Server `prove_verify_row` (client `VerifyRow` end to end, round trip
included); the server has no separate verify step.
² immudb has no current-value or absence proof.

Target met on both: `prove_row` is 1.38× and `verify_row` 1.15× immudb
embedded's throughput with the plain API, and 2–3× with the verification
cache.

### Writes did not change

The code paths changed are publication and verification. Durable WAL
single-row commits read 4.37 → 5.20 ms (`insert_single`) and 4.31 → 5.18 ms
(`update_single`); that is the 4.3/5.1 ms flip noted in Phases 4, 4b and 5
(here repetition 1 of `insert_single` was 4.32). The CPU cost, from the
same run with fullfsync off, is unchanged: mean µs per op `insert_single`
64.3 → 63.6, `update_single` 64.7 → 62.2, `insert_batch` per row 6.1 → 6.0,
`enable_existing` 4.0 → 4.0, index on `insert_single` 90.8 → 92.5,
`update_single` 121.5 → 116.4. `audit` 114.4 → 110.7 ms (durable), 107.2 →
105.7 (fullfsync off).

### Like for like

What each line includes, from `bench/sqlite/bench.c` and
`bench/immudb/main.go`:

- **`prove_row`.** Both chain `since` to the previous proof's target, so
  almost every call proves against the same target state. immudb embedded
  runs `db.VerifiableSQLGet` and then signs the target state on every call,
  as `ImmuServer.VerifiableSQLGet` does: Go's ECDSA P-256 signing takes 14.2
  µs here (`bench/p6/goecdsa`: `BenchmarkSign-14 14156 ns/op`).
  immu-sqlite memoizes signatures by digest (since Phase 1), so calls that
  target the same state re-use one signature. Without its per-call signing,
  immudb embedded would be about 0.036 ms, the same as immu-sqlite's 0.037
  (an estimate: 0.050 − 0.014, not measured). So on proof construction alone
  the two are on par; the 1.38× comes from not re-signing an unchanged state.
- **`verify_row`.** Both check a signature on every call: immudb with
  `ImmutableState.CheckSignature` (Go's assembly P-256, 32.3 µs per
  verification here: `BenchmarkVerify-14 32262 ns/op`), immu-sqlite's plain
  path with `src/immu_p256.c` (26.1 µs). Both verify the inclusion proof
  and the dual proof from the previous state, and compare the row.
  immu-sqlite does more: a strict protobuf decode, and it rebuilds Eh from
  all of the transaction's entries (the verifier contract, step 5); immudb's
  client trusts the Eh in the dual proof's header and checks only the
  inclusion path. Most proofs here are of 100-entry transactions, so that
  rebuild is about 300 SHA-256 blocks per call (22% of the plain path, see
  below). Neither verifier caches anything across calls on these lines.
- **`verify_row_keytable` and `verify_row_memo`** have no immudb
  counterpart. The key table uses the fact that the key is pinned (the
  table is built once, 0.08 ms, untimed). The memo skips signatures already
  verified: 1,996 of the 2,000 messages carry a signature checked before.
  The Go client keeps its trusted state too, but it re-checks the signature
  in `VerifyRow` on every call.

### What changed and why it is faster

Profiles: `sample` on `build/bench_sqlite` (fullfsync off, 40,000–150,000
proofs), `build/prof/sample*.txt`.

**Verification.** Before, 93% of `verify_row` was micro-ecc's P-256 check
(`link_states` → `immu_ecdsa_verify` → `immu_uECC_verify`, 11,678 of 12,498
samples), generic code at about 360 µs per signature. Now:

1. `src/immu_p256.c` (commit `da2c6f4`, tuned in `59440fd`): Montgomery
   field arithmetic with 64-bit limbs and `unsigned __int128` (32-bit limbs
   in plain C99 otherwise), branch-free reductions and carry chains,
   Jacobian points with a = −3 doubling, an 8-tooth comb of G from a
   generated static table, width-5 wNAF for the key (255 doublings), a
   binary-Euclid scalar inversion, and a final check without field
   inversion (`X = r·Z²`, or `(r+n)·Z²`). Per signature (`bench/p6/p256bench.c`,
   `build/p256bench`):

   | | µs |
   | --- | ---: |
   | micro-ecc | 363.3 |
   | immu-p256, plain | 26.1 |
   | immu-p256, key table (comb of the pinned key: 31 doublings) | 8.0 |
   | immu-p256, memo hit | 0.012 |
   | building the key table (once per key) | 88 |
   | Go `crypto/ecdsa.Verify` (assembly), for reference | 32.3 |
   | 32-bit limb build: plain / key table | 217.6 / 67.0 |

2. SHA-256 (`1fb2c31`): messages of at most 119 bytes are hashed from one
   padded buffer without the streaming context, and independent hashes run
   two at a time (two interleaved ARMv8 SHA-256 streams: a lone block
   waits on instruction latency, about 40 ns; two take 29 ns). The Eh
   rebuild hashes entries in chunks of 64. verify_row 0.059 → 0.047 ms in
   the quick runs before the field tuning.
3. `immu_verify_cache` (optional, caller-owned): the key's comb table and
   the memo; also used by the SQL verify functions, one per connection.

Now (`build/prof/sample4.txt`, plain `verify_row`): signature 64% (doublings
most of it), Eh rebuild 22%, decode 5%, inclusion, dual proof and row
check the rest. With the memo the remaining 16 µs are mostly the Eh rebuild.

**Proving.** Before, per call (4,214 samples of `fn_verifiable_sql_get`):
the entry's transaction computed from its entries three times (header for
the VerifiableTx, the dual proof's source, and again for the inclusion
proof), the target twice, the target's predecessor once; stored-tree paths
with repeated subranges (19%); four statements re-prepared on every call
(10%: `sqlite3_step` → `sqlite3Reprepare`); and every inner statement
opening its own WAL read transaction. Changes (`1a18229`):

- the entry's transaction is read once, for its header, the entry's
  position and audit path (`immu_tree_root_path`) and the Tx message's
  entries; headers and stored-tree range hashes are memoized for the call;
  Alh(t−1) is the target's PrevAlh;
- the re-prepared statements got `CAST(?1 AS ...)`: SQLite had marked
  their parameters as used by the planner, so every rebind expired them;
- the call holds one read transaction (a stepped statement on
  `_immu_meta`). That was also a consistency gap: in autocommit mode a
  commit by another connection could land between two reads of one proof
  (`docs/plan-changes.md` item 42).

Proof bytes are unchanged: `bench/p6/proof_identity.sh e13ac3f
build/p6-identity` builds `bench/p6/proofdump.c` against the Phase 5 source
and the new one and compares every `immu_verifiable_sql_get`,
`immu_verifiable_tx` and `immu_verifiable_latest` answer on two ledgers
(unsigned, so deterministic):

```
proof identity (index off): 10633 results (0 error results) identical
proof identity (index): 10633 results (0 error results) identical
```

`test_sql`, `test_proofs` and the immudb-verify checks pass unchanged.

Now (`build/prof/sample4.txt`, 3,573 samples of `fn_verifiable_sql_get`):
the entry's transaction 63% (SQL read of its 100 entries 13%, entry
digests 11%, Eh tree and path 12%, protobuf of the Tx entries 15%), the
dual proof's stored-tree paths 9%, the rest catalog queries, the
publication checks and the signature memo lookup.

### Correctness evidence

- `tests/vectors/ecdsa_p256.tsv` (`tests/ecdsa-vectors`, Go standard
  library only): 4,154 vectors, 2,000 valid, 2,000 corrupted, 154 edge
  cases (high s; r, s = 0, 1, n−1, n, n+r, p, 2^256−1, 2^256; DER
  malformations; digests ≥ n; result at infinity; x(R) ∈ [n, p); invalid
  keys; keys G and −G). `make p256`: the plain, key-table and memo paths
  equal `ecdsa.VerifyASN1` on every vector, in the 64-bit and the 32-bit
  limb build:

  ```
  vectors: 4154 (valid 2000, corrupt 2000, edge 154), 2084 accepted by Go; 57 keys cached; 4 lax-DER cases immudb alone accepts, rejected here as by VerifyASN1; micro-ecc wrongly rejects 30 (keys +-G)
  test_p256 (immu-p256, 64-bit limbs): 173704 checks, 0 failures
  test_p256 (immu-p256, 32-bit limbs): 170328 checks, 0 failures
  p256: table regenerates identically
  ```

  The same run checks the field and scalar arithmetic against micro-ecc
  (edge values and 20,000 random pairs), the point formulas' exceptional
  cases, wNAF reconstruction, the cache semantics, and a differential run
  of random and mutated signatures against micro-ecc (3,000 iterations;
  1,000 for the 32-bit build). No coverage-guided fuzzing: no fuzzing
  engine is available offline here.
- Two findings. micro-ecc, the old verifier, rejected 30 valid signatures
  (keys G and −G: its Shamir step adds equal or opposite points); the new
  code accepts them, as Go does. And immudb's own `signer.Verify` parses
  with `encoding/asn1`, which accepts bytes after the SEQUENCE and extra
  elements inside it (4 vectors); immu-sqlite keeps strict DER and rejects
  them, as before.

### Not measured

The 32-bit limb build inside the benchmark (only `bench/p6/p256bench.c`);
x86-64 (the `unsigned __int128` path and clang's carry builtins compile
there but did not run); a Linux or GCC build; the read-snapshot change
under a concurrent writer (no test interleaves a commit inside one
publication call).

## Not measured

Concurrency (several writers or readers), Linux, verified reads end to end
in immu-sqlite (proof plus verification per read, across a process
boundary), databases larger than about 31,000 rows (11,000 plus the 20,000
`enable_existing` rows), the first ledgered write on a fresh connection
(catalog load), registration on the system SQLites (Apple, Python, Node,
Bun, Rust: only the pinned 3.54.1 was timed), and immudb's replica path
beyond Phase 3's catch-up rate. Publication, proof generation and
verification are measured (Phase 1 onward, and above).

## Phase 6 pilot: concurrent writers, index and fullfsync (2026-11-16)

Measured by the planner on `1b3caa2` with `build/soak/soakd`. Machine: Apple M4 Max with 36 GB, APFS. The only other load was the pharmacy example sitting idle (load average about 2.9). The `oltp` profile ran for 60 s per run with 4 writers and 2 readers, unpaced (`-rate 0`), WAL journal, `synchronous=FULL` and `-seed 1`. Transactions average about 12 rows; 20% are 10–100-row batches. Two passes, with the configurations interleaved. Script: `build/soak/pilot/run.sh`, not committed:

```
build/soak/soakd -dir DIR -profile oltp -duration 60 -seed 1 [-plain] -index 0|1 -fullfsync 0|1
```

| Configuration | Committed tx in 60 s, pass 1 / pass 2 | vs plain SQLite | insert p50 / p99 (median of 10 s windows) | batch p50 |
| --- | ---: | ---: | ---: | ---: |
| plain SQLite, fullfsync on | 13,256 / 13,081 | 1 | 4.3 ms / 7.5–9.7 ms | 5.1 ms |
| immu-sqlite, index off, fullfsync on | 11,012 / 11,029 | **0.83×** | 4.4–5.0 ms / **300–458 ms** | 6.2–6.4 ms |
| immu-sqlite, index on, fullfsync on | 5,904 / 5,613 | **0.44×** | 17.5 ms / **631–880 ms** | 31 ms |
| plain SQLite, fullfsync off | 439,313 / 465,301 | 1 | 31 µs / 63–70 µs | 139–149 µs |
| immu-sqlite, index off, fullfsync off | 248,280 / 265,848 | **0.57×** | 86 µs / 2.1 ms | 559 µs |
| immu-sqlite, index on, fullfsync off | 17,078 / 30,825 | **0.04–0.07×** | 0.38–0.43 ms / 130–255 ms | 11–16 ms |

Interpretation:
- **The current-value index explains the earlier 0.5× gap.** With fullfsync on, index off gives 0.83× plain SQLite and index on 0.44×.
- **Without fullfsync, the CPU cost shows.** SQLite's default on macOS is fullfsync off. Index off gives 0.57× and index on about 0.05×. This matches the Phase 5 per-row cost (6 µs per batch row with index off against 48 µs with index on), multiplied by every row of every writer, plus checkpoint work.
- **Tail latency is the new finding (issue P6-2).** With durable commits, immu-sqlite's p99 is 300–880 ms against plain SQLite's 7.5–9.7 ms, while the p50s are close. Phase 5 measured one writer only, so it did not show this. This is not diagnosed yet. The first hypothesis is WAL auto-checkpoints: immu-sqlite writes about 5× the bytes (the file sizes below), so a committing writer runs a fullfsync checkpoint about 5× as often.
- **Bytes per row** at the end of pass 1 (main file, WAL already checkpointed): plain 43 B per row (228 MB for 5.3 M rows), immu-sqlite index off 265 B per row (793 MB for 3.0 M rows). That is the row stored twice plus the entries' key index, as the plan says.
- **Soak rate.** For S1 the default configuration (index on, fullfsync on) sustains about 95 tx/s in total. 70% of that is 16 tx/s per writer.

## Phase 6: P6-2 diagnosis, the commit tail under 4 writers (2026-11-16)

Measured by the planner. `soakd` gained diagnostic flags for this: `-autockpt`, `-checkpointer` and `-temp-store`. It also now splits each writer transaction slower than 100 ms into lock wait (`BEGIN IMMEDIATE`), body (statements) and commit.

Setup: `oltp` profile, 4 writers and 2 readers, unpaced, 60 s, fullfsync on, WAL. One run per configuration, so the figures are indicative. Script: `build/soak/diag/run.sh` (not committed):

```
build/soak/soakd -dir DIR -profile oltp -duration 60 -seed 1 -fullfsync 1 [-plain] [-index 0|1]
    [-autockpt 10000 | -autockpt 0 -checkpointer 1000] [-temp-store memory]
```

| Configuration | tx in 60 s | vs plain | insert p50 | insert p99 | tx > 100 ms | of which: lock wait / body / commit (avg ms) | max commit |
| --- | ---: | ---: | ---: | ---: | ---: | --- | ---: |
| plain SQLite | 13,323 | 1 | 4.3 ms | 6 ms | 7 | 6,580 / 0.1 / 8.8 | 25 ms |
| plain, autockpt 10,000 | 12,973 | | 4.3 ms | 6 ms | 6 | 4,277 / 0.3 / 5.2 | 36 ms |
| plain, checkpointer 1 s | 12,868 | | 4.3 ms | 6 ms | 4 | 6,492 / 0.1 / 5.4 | 13 ms |
| immu, index off | 10,498 | 0.79× | 5.2 ms | **1,285 ms** | 98 | 1,748 / 0.7 / 10.0 | 33 ms |
| immu, index off, autockpt 10,000 | 11,235 | 0.84× | 5.2 ms | 31 ms | 46 | 2,991 / 1.1 / 6.9 | 43 ms |
| immu, index off, checkpointer 1 s | 10,608 | 0.80× | 5.3 ms | **9 ms** | 20 | 3,863 / 0.7 / 5.0 | 22 ms |
| immu, index off, temp_store memory | 10,050 | 0.75× | 5.2 ms | 130 ms | 113 | 1,484 / 0.7 / 9.4 | 30 ms |
| immu, index off, checkpointer + temp_store memory | 10,838 | 0.81× | 5.2 ms | **7 ms** | 28 | 3,874 / 0.8 / 5.0 | 60 ms |
| immu, index on | 6,240 | 0.47× | 6.2 ms | **527 ms** | 276 | 509 / 2.6 / 12.9 | 35 ms |
| immu, index on, autockpt 10,000 | 8,700 | 0.65× | 5.3 ms | 101 ms | 69 | 2,205 / 1.6 / 9.4 | 54 ms |
| immu, index on, checkpointer 1 s | 9,701 | 0.73× | 5.2 ms | **7 ms** | 12 | 3,875 / 1.5 / 5.0 | 13 ms |
| immu, index on, temp_store memory | 8,057 | 0.60× | 4.4 ms | 680 ms | 277 | 552 / 1.0 / 11.1 | 40 ms |
| immu, index on, checkpointer + temp_store memory | 10,533 | **0.79×** | 4.3 ms | **6 ms** | 12 | 4,729 / 1.2 / 5.2 | 16 ms |

Findings:
1. **The tail is time spent waiting for the write lock, not in commits.** No commit took more than 60 ms in any run, and the statements of a slow transaction took a few ms at most. Every slow transaction spent its time in `BEGIN IMMEDIATE`, polling SQLite's busy handler with back-off sleeps. Waiting writers poll rather than queue, so a writer can lose the race again and again.
2. **Moving checkpoints off the writers removes the tail.** With `wal_autocheckpoint = 0` on the writers and a separate connection running `PASSIVE` checkpoints every second, immu-sqlite's p99 falls to plain SQLite's level: 7–9 ms against 6 ms, from 527–1,285 ms. Throughput with the index on rises from 0.47× to 0.73× plain SQLite. Raising `wal_autocheckpoint` to 10,000 helps only partly. The checkpoint itself is short, but each one stalls the writer that runs it, and the other writers' back-off turns that stall into long waits. With about 6× the bytes per row, immu-sqlite triggers it about 6× as often. This confirms plan-changes 44, step 2.
3. **`temp_store = MEMORY` does not touch the tail.** It adds throughput with the index on (0.47× → 0.60× alone, 0.73× → 0.79× together with the checkpointer), in line with plan-changes 45, step 1.
4. **Even plain SQLite starves some writers.** Its maximum insert latency reached 52–60 s in all three plain runs: `busy_timeout` is 10 s, and the driver retries after `SQLITE_BUSY`. Every immu configuration has the same kind of outlier, 4–30 s. This is SQLite's busy handling under 4 contending writers, not the extension. The cure is in the application: one writer connection, or a queue in front of the writers. The soak's criteria should report p99.9 and max as well, so this stays visible.

## TPC-C-style OLTP benchmark (HammerDB TPROC-C shape) (2026-11-18)

A HammerDB-like order-entry workload. It runs plain SQLite and immu-sqlite on the same schema with the same driver. The driver is `bench/tpcc/tpcc.c`, built by `make build/bench_tpcc`, and the matrix is `bench/tpcc/matrix.sh`.

**Schema:**
- the 9 TPC-C tables, STRICT, with composite primary keys;
- the `customer(c_w_id, c_d_id, c_last, c_first)` and `orders(o_w_id, o_d_id, o_c_id, o_id)` indexes.

**Engines:**
- `sqlite`: plain tables.
- `immu`: `immu_init('tpcc', '{"index": false}')`, then `immu_enable(t, 'versioned')` on all 9 tables.
- `immu-idx`: the same with `"index": true`.

**Load:** the standard initial population for 4 warehouses (100,000 items, 40,000 stock rows and 30,000 customers per warehouse). Each engine is loaded once, and every run starts from a copy of that loaded file.

**Workload:**
- The standard mix: new-order 45 %, payment 43 %, order-status 4 %, delivery 4 %, stock-level 4 %.
- NURand customer and item choice. 60 % of customers are looked up by last name, and 1 % of new-orders roll back.
- No keying or think time, as in HammerDB's default.

**Workers:** forked processes, each with one connection, `BEGIN IMMEDIATE` for writes, and `busy_timeout` 10 s. A transaction that gets `SQLITE_BUSY` rolls back and is retried.

**Checkpoints:** `wal_autocheckpoint = 0` on the workers, with one checkpointer process. It runs PASSIVE every second, and RESTART with a 250 ms busy timeout above 64 MiB of WAL in use (the recommended policy from `docs/operating-notes.md`).

**Runs:**
- 120 s measured after a 15 s warm-up, 2 repetitions, with the engines interleaved.
- `synchronous = FULL`; `fullfsync = 1` unless stated.
- Hardware: macOS on Apple silicon, internal SSD.

**Check at the end of each run:**
- `PRAGMA quick_check` is ok;
- `immu_check` has 0 rows;
- the ledger head grew by exactly the number of committed transactions that changed rows (warm-up included).

All 24 runs passed. The ledger counts matched in all 16 immu runs, for example 25,851 = 25,851 and 197,464 = 197,464.

```
make build/bench_tpcc
bench/tpcc/matrix.sh        # about 75 minutes; results in build/tpcc-<date>/results.jsonl
build/bench_tpcc -db x.db -engine immu -warehouses 4 -workers 4 -seconds 120 -warmup 15   # one run
```

**Caveat:** this is TPC-C-*style*. It is not an audited TPC-C result and is not comparable with published HammerDB numbers, which come from client/server engines on other hardware. Use the ratios between the engines, not the absolute figures. The beads_rust 6-hour soak test ran on the same machine during the whole matrix. Both engines saw the same load because the engines were interleaved, but the absolute numbers are probably a few per cent low.

Throughput (NOPM is new-orders per minute; TPM is all transactions per minute). Each figure is the mean of 2 repetitions; the 2 repetitions differed by under 2 % with fsync and under 8 % without it.

| fullfsync | workers | engine | NOPM | TPM | NOPM vs plain |
| --- | ---: | --- | ---: | ---: | ---: |
| 1 | 1 | plain SQLite | 6,326 | 14,017 | 1.00× |
| 1 | 1 | immu | 5,715 | 12,712 | **0.90×** |
| 1 | 1 | immu, index | 4,088 | 9,072 | **0.65×** |
| 1 | 4 | plain SQLite | 6,325 | 13,957 | 1.00× |
| 1 | 4 | immu | 5,597 | 12,393 | 0.88× |
| 1 | 4 | immu, index | 4,028 | 8,993 | 0.64× |
| 1 | 8 | plain SQLite | 6,274 | 13,880 | 1.00× |
| 1 | 8 | immu | 5,571 | 12,436 | 0.89× |
| 1 | 8 | immu, index | 4,064 | 9,051 | 0.65× |
| 0 | 4 | plain SQLite | 103,228 | 229,209 | 1.00× |
| 0 | 4 | immu | 44,167 | 98,266 | **0.43×** |
| 0 | 4 | immu, index | 12,656 | 28,040 | **0.12×** |

Latency per transaction type, p50 / p99 in ms, fullfsync 1, 4 workers:

| engine | new-order | payment | order-status | delivery | stock-level |
| --- | --- | --- | --- | --- | --- |
| plain SQLite | 4.3 / 9.3 | 4.3 / 8.8 | 0.19 / 0.96 | 5.3 / 9.7 | 0.53 / 6.7 |
| immu | 5.3 / 10.0 | 4.3 / 9.5 | 0.33 / 1.6 | 7.4 / 13.0 | 0.47 / 8.7 |
| immu, index | 7.2 / 13.6 | 5.2 / 9.9 | 0.17 / 1.4 | 19.2 / 37.4 | 0.45 / 9.4 |

Load and size (4 warehouses; database file after load and `wal_checkpoint(TRUNCATE)`):

| engine | load time | file size |
| --- | ---: | ---: |
| plain SQLite | 13.8 s | 307 MiB |
| immu | 34.6 s (2.5×) | 1,203 MiB (3.9×) |
| immu, index | 217.0 s (15.7×) | 1,614 MiB (5.3×) |

Findings:
1. **On a durable disk, the ledger costs about 10 % without the index and about 35 % with it.** With `fullfsync = 1`, all three engines are bound by the commit flush: plain SQLite's new-order p50 is 4.3 ms, almost all of it the flush. immu-sqlite adds about 1 ms per write transaction without the index and about 3 ms with it. Delivery, which updates 10 districts' orders in one transaction, shows the index cost most clearly: p50 19 ms against 5 ms.
2. **Without the flush, the ledger's CPU and write volume show.** With `fullfsync = 0`, plain SQLite runs 16× faster, 103k NOPM. immu-sqlite reaches 0.43× of that, and 0.12× with the index. This is the upper bound of the overhead. A deployment that turns off fullfsync on macOS, or runs on Linux with a fast `fsync`, sits between the two tables.
3. **More workers do not add throughput.** 1, 4 and 8 workers give the same NOPM for every engine, because SQLite has one writer and every write transaction waits for the flush. Read-only transactions (order-status, stock-level) run in parallel, but they are 8 % of the mix.
4. **Several writers starve each other in every engine.** With 4 or 8 workers, the slowest new-order took 24–59 s in plain SQLite and in immu-sqlite alike, against 69–870 ms with one worker. This is SQLite's polling busy handler plus retries after `SQLITE_BUSY`, as found in the Phase 6 diagnosis above and `docs/operating-notes.md` §3. It is not the extension. p99 stays at 9–14 ms.
5. **Under back-to-back OLTP, the 250 ms RESTART rarely succeeds, and the WAL is not bounded.** 75–95 % of RESTART attempts gave up in every engine, because some reader always holds a snapshot. The WAL in use peaked at:
   - 180–500 MiB for plain SQLite;
   - 0.7–2.1 GiB for immu;
   - 2.3–9.4 GiB for immu with the index.

   This matches the checkpoint matrix in `docs/phase6-results.md`: the short timeout bounds the stall, and only the writer pause bounds the WAL. This matrix did not use the pause.
6. **The load is much slower with the index.** Bulk load costs 2.5× without the index and 15.7× with it. The load commits about every 900 rows, which stays under the 1,024-entry limit per transaction. The file grows to 3.9–5.3× the plain size: the ledger's entry and hash pages, plus the index's tree pages when the index is on. This run did not break the load time down further.

Not measured:
- Linux;
- more than 4 warehouses;
- runs longer than 2 minutes;
- the writer pause (`--pause-above`) under this workload;
- immudb itself on the same workload (immudb's SQL layer was not driven here);
- a quiet machine.

## Plan-change 50: `_immu_index` with one row per chunk (2026-11-19)

The TPC-C-style matrix above, with one more engine: the index in the old layout (one row per node; binary and loaded file from the 18 Nov run, commit b56ab45) next to the new layout (one row per chunk of 6 levels). The four variants were interleaved in every configuration, 2 repetitions, 120 s after a 15 s warm-up, 4 warehouses. The script is `build/pc50/tpcc/run.sh` (the loop of `bench/tpcc/matrix.sh` with the extra variant); raw results are in `build/pc50/tpcc/results.jsonl`.

All 32 runs passed the end check (`quick_check` ok, `immu_check` 0 rows, ledger growth equal to the committed write transactions).

**NOPM** (both repetitions):

| fullfsync | workers | plain SQLite | immu | index, old layout | index, new layout | new / old |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| on | 1 | 5,758 / 5,772 | 4,528 / 4,823 | 4,110 / 3,962 | 4,407 / 4,541 | 1.11× |
| on | 4 | 5,792 / 5,975 | 4,804 / 4,636 | 4,030 / 3,916 | 4,335 / 4,314 | 1.09× |
| on | 8 | 5,736 / 5,668 | 4,757 / 4,920 | 3,922 / 4,011 | 4,446 / 4,342 | 1.11× |
| off | 4 | 204,936 / 210,120 | 51,570 / 58,103 | 15,470 / 15,333 | 23,470 / 23,279 | 1.52× |

With fullfsync on, the lowest run of the new layout (4,314) is above the highest run of the old one (4,110).

**Against plain SQLite, index on:** 0.68–0.70× before, 0.73–0.78× now with fullfsync on; 0.07× before, 0.11× now with it off.

**Latency and WAL, index on** (ranges over the repetitions):

| | old layout | new layout |
| --- | ---: | ---: |
| new-order p50, fullfsync on | 7.3–7.4 ms | 6.3–7.1 ms |
| delivery p50, fullfsync on | 21.2–22.9 ms | 15.7–17.4 ms |
| new-order p50, fullfsync off | 1.97 ms | 1.32 ms |
| delivery p50, fullfsync off | 10.8–11.0 ms | 6.45 ms |
| WAL in use, peak, fullfsync on | 2.3–9.1 GiB | 1.6–2.3 GiB |
| WAL in use, peak, fullfsync off | 7.6–7.8 GiB | 6.3–7.5 GiB (52 % more transactions) |

**Load of the 4-warehouse database, index on:**

| | old layout | new layout |
| --- | ---: | ---: |
| Load time | 217.0 s | 125.5 s |
| File size | 1,614 MiB | 1,403 MiB |
| Index share (size minus the 1,203 MiB without the index) | 411 MiB | 200 MiB |

The old load time is from the 18 Nov run, so the two load times were not interleaved. The file sizes are exact.

Findings:
1. **The new layout is faster in every configuration**, by 9–11 % with fullfsync on and by 52 % with it off. The prototype had shown 1.35–1.6× with fullfsync off.
2. **With fullfsync on, the index now costs 4–9 % on top of the ledger** (new layout against immu: 0.91–0.96×), against 14–18 % before.
3. **The index's share of the file halves**, and the bulk load takes 42 % less time.

Not measured:
- Linux;
- chunk sizes other than 6 under this workload (the tests run with 2–7);
- the writer pause; the WAL is still not bounded under this workload;
- a quiet machine: the user's demo was running, and the figures of this matrix (plain SQLite included) are not comparable with the 18 Nov table in absolute terms.

## Plan-change 51, step 1: no `idx` renumbering (2026-11-19)

The TPC-C-style workload, 4 warehouses, 120 s after a 15 s warm-up, 2 repetitions, three builds interleaved:
- **old:** main at 93bda37 (with the plan-change 50 index layout);
- **A:** old without the `idx` renumbering at finalize (dropped; not in the repository);
- **B:** A plus an in-memory entry count, `n_entries` written once at finalize (prototype, not committed).

Script and raw results: `build/pc51/tpcc/run.sh`, `results.jsonl`.

**NOPM** (both repetitions):

| engine | fullfsync | workers | old | A | B | A / old |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| immu | on | 1 | 4,915 / 4,860 | 4,872 / 4,950 | 4,892 / 4,968 | 1.005× |
| immu | on | 4 | 4,816 / 4,798 | 4,815 / 4,860 | 4,830 / 4,830 | 1.006× |
| immu | on | 8 | 4,784 / 4,704 | 4,798 / 4,832 | 4,796 / 4,837 | 1.015× |
| immu | off | 4 | 60,512 / 51,392 | 63,856 / 54,666 | 65,240 / 55,880 | 1.059× |
| immu, index | on | 4 | 4,271 / 4,306 | 4,387 / 4,390 | 4,322 / 4,362 | 1.023× |
| immu, index | off | 4 | 21,716 / 22,034 | 21,723 / 22,848 | 22,570 / 22,692 | 1.019× |

All 24 runs of old and A passed the end check. All 12 runs of B failed it: the head could not be read after the run, because `n_entries` of the last transaction is still 0. B's throughput figures are valid; its ledger is not.

Findings:
1. **With fullfsync on there is no measurable gain**: +0.5–2.3 %, within the spread of the runs. The commit flush sets the pace.
2. **With fullfsync off and the index off, A is 6 % faster within each repetition** (+5.5 % and +6.4 %), but the two repetitions differ by 15 %, so A's slower run is below old's faster run. With the index on, the difference is within the spread.
3. **B adds at most 2 % over A** and breaks reading the head.

The gate set for step 1 ("with fullfsync off, every new run above every old run") is not met. Step 1 is not applied; the owner dropped it on 2026-11-19.

Not measured:
- more than 2 repetitions, or longer runs, which the 15 % drift between repetitions calls for;
- a quiet machine (the user's demo was running);
- Linux.

## Plan-change 52, step 1: flush cost in a Linux container (2026-11-19)

Step 1 of `docs/decisions/group-commit.md`: what a flush costs on Linux and
what sharing it gives. The owner asked for a run in a Linux container on the
development Mac (Apple `container` 1.7.1 from Homebrew).

**This is not Linux hardware.** The container is a virtual machine: Debian
12, kernel 6.18.15, arm64, 10 CPUs, 8 GB, ext4 on a virtual disk
(`/dev/vdb`, write cache "write back"). A flush in the guest does not reach
the Mac's `F_FULLFSYNC`: a flushed commit takes 0.16 ms in the container
against 4.4 ms on the host. So the run stands for "a Linux disk with a cheap
flush", and its commits would not survive a power loss of the Mac. The
beads_rust soak ran on the same disk during the run.

Command, inside the container, with the source tree copied to `/work`:

```
spike/group-commit/measure.sh /work/m
```

Result files: `build/pc52/linux-container/` (`machine.txt`, `probe.out`,
`results.jsonl`, `summary.txt`, `load.jsonl`, `measure.log`).

**Probe** (plain SQLite 3.54.1, one connection, commits per second):

| | macOS host, fullfsync on | Linux container |
| --- | --- | --- |
| `FULL`, every commit flushed by SQLite | 228 | 6,162 |
| `NORMAL`, no flush | 123,295 | 301,851 |
| `NORMAL` + sync on the WAL after every commit | 226 | 4,542 |
| `NORMAL` + sync after every 8 commits | 1,718 | 32,401 |
| `NORMAL` + sync after every 16 commits | 3,162 | 58,987 |
| `NORMAL` commit on connection 1, sync on connection 2 | 227 | 5,192 |

The mechanism of the design works on Linux as on macOS: the sync through
`SQLITE_FCNTL_JOURNAL_POINTER` succeeds, also from a second connection, and
`PRAGMA synchronous` can be set from a function.

**TPC-C-style**, 4 warehouses, 8 workers feeding one writer, 120 s after
15 s warm-up, two repetitions, interleaved. "Batches" skips the sync in the
VFS shim, as in plan-changes 52.

| | flush per commit, NOPM | batches of up to 8, NOPM | gain |
| --- | --- | --- | --- |
| immu | 31,297 / 50,922 | 56,069 / 56,078 | 1.10× to 1.79× |
| immu with the index | 6,992 / 6,157 | 7,634 / 7,515 | 1.07× to 1.24× |

| | flush per commit | batches of up to 8 |
| --- | --- | --- |
| immu, write p50 / p99 (ms) | 5.9 / 21.2 and 3.8 / 8.4 | 3.4 / 11.2 and 3.4 / 12.4 |
| immu with the index, write p50 / p99 (ms) | 26.3 / 166 and 29.7 / 289 | 24.3 / 121 and 24.8 / 145 |
| writer syncs / write commits (rep 1) | 127,231 / 127,231 | 28,962 / 227,859 |

Every run: 0 errors, the ledger grew by exactly the expected number of
transactions, `immu_check` 0 rows, `integrity_check` ok.

Findings:
- With a cheap flush the gain is small: 1.1–1.8× without the index and
  1.1–1.2× with it, against 4.2× and 2.4× on macOS with `fullfsync` on. The
  gain of group commit depends on what a flush costs, as the design said.
- The two "flush per commit" runs without the index differ by 63 %
  (31,297 and 50,922). The soak on the same disk is the likely cause; it
  was not checked. The lower bound of the gain (1.10×) is the safer figure.
- With the index the container is slow in itself: 7,000 NOPM against
  50,000 without, and the load took 383.7 s against 26.0 s. On the host the
  index costs far less (plan-change 50: load 125.5 s). The flush is not
  what limits this run. The cause was not investigated.

Not covered: Linux on real hardware (NVMe with and without power-loss
protection, a network disk); the design's own mechanism inside the
extension (it does not exist yet); a quiet machine.

## Plan-change 52, step 4: group commit with the real mechanism (2026-11-20)

Step 4 of `docs/decisions/group-commit.md`. Machine: Apple M4 Max, 14
cores, macOS (Darwin 27.2.0), internal disk. Old build: `src/` of 21eb376
(before the functions). New build: `src/` of da30000. The overnight harness
had ended before the run started (09:42); other sessions of the owner's
tools were active on the machine, and one of them ran a 3-minute soak job
during the second part.

### Gain, and the normal path next to it

```
spike/group-commit/bench4.sh build/pc52/bench4
```

TPC-C-style driver (`spike/perf-2026-11-18/system/tpcc_sys.c`), 4
warehouses, 8 workers feeding one writer, 120 s after 15 s of warm-up, four
repetitions in rotated order. A: old build, a flush per commit. B: new
build, a flush per commit, switch never on. C: new build with
`immu_group_commit('on')`; the writer runs `immu_defer_flush(1)` and calls
`immu_flush()` before it acknowledges a batch of up to 8 commits (driver
option `-gc 1`). D: batches of up to 8 with the sync skipped in a VFS shim,
the method of step 1. Output (`build/pc52/bench4/summary.txt`):

```
runs: 48, failed or not ok: 0

fullfsync on (new-orders per minute)
  immu      A old build, flush per commit     4872 4882 4883 4792                    mean    4857
  immu      B new build, switch off           4808 4906 4719 4806                    mean    4810   x0.990 of A   per rep: -1.3% +0.5% -3.4% +0.3%
  immu      C new build, group commit (real)  21826 21876 21240 21550                mean   21623   x4.452 of A   write p50 8.5 ms p99 17.1 ms, 8.0 commits per flush
  immu      D new build, shim batches         24000 24241 24378 23966                mean   24146   x4.971 of A   write p50 8.5 ms p99 15.2 ms, 8.0 commits per flush
  immu-idx  A old build, flush per commit     2772 4312 4350 4312                    mean    3936
  immu-idx  B new build, switch off           3588 4334 4309 4353                    mean    4146   x1.053 of A   per rep: +29.4% +0.5% -0.9% +1.0%
  immu-idx  C new build, group commit (real)  12118 11464 12015 12066                mean   11916   x3.027 of A   write p50 13.8 ms p99 366.7 ms, 8.0 commits per flush
  immu-idx  D new build, shim batches         15170 15168 14868 15187                mean   15098   x3.835 of A   write p50 13.7 ms p99 28.1 ms, 8.0 commits per flush

fullfsync off (new-orders per minute)
  immu      A old build, flush per commit     51920 50357 50677 42905                mean   48965
  immu      B new build, switch off           46205 38686 50754 50603                mean   46562   x0.951 of A   per rep: -11.0% -23.2% +0.2% +17.9%
  immu-idx  A old build, flush per commit     21592 18114 23160 24099                mean   21741
  immu-idx  B new build, switch off           22079 22552 23427 22318                mean   22594   x1.039 of A   per rep: +2.3% +24.5% +1.2% -7.4%
```

All 48 runs ended with `"ok": true`: the ledger grew by exactly the number
of committed writing transactions, `immu_check` returned no row,
`quick_check` was ok.

- **Gain with `fullfsync` on: 4.45x without the index, 3.03x with it**
  (21,623 against 4,857 and 11,916 against 3,936 new-orders per minute).
  The proposed gate was 2.5x and 1.8x.
- **C is slower than D, and D is not a fair figure.** In the D runs the
  checkpointer gave up 76 to 89 times per run and the WAL grew to between
  2.6 and 10.3 GiB; in the C runs it restarted the WAL 96 to 111 times,
  gave up at most once, and the WAL stayed at or below 366 MiB. D did not
  pay for its checkpoints inside the measured time. Probable reason, not
  tested: in D the flush happens inside `COMMIT`, with the write lock
  held, so the checkpointer rarely finds the lock free; in C the flush is
  a call of its own, outside the lock.
- **Write latency, C:** p50 8.5 ms and p99 17 ms without the index; p50
  13.8 ms and p99 367 ms with it. The 367 ms is the same in all four
  runs. With the index, a WAL restart took up to 0.5 to 0.8 s and there
  was one about every 1.25 s; this is the likely cause, not shown by a
  separate test. The checkpoint policy (restart above 64 MiB) was tuned
  for about 4,000 new-orders per minute, not 12,000.
- **Normal path, `fullfsync` on (B against A):** -1.0 % without the index;
  +5.3 % with it, where the first run of A was slow (2,772); without that
  repetition +0.2 %.
- **Normal path, `fullfsync` off:** single runs differ by -23 % to +25 %.
  This part cannot show a 2 % difference and is not used.

### Normal path, CPU time

```
spike/group-commit/normal_path.sh build/pc52/normal-path
```

One connection, `synchronous = FULL`, `fullfsync` off, 30,000 transactions
of one insert and one update on a 'versioned' table, old and new build
alternating, nine runs each. Output:

```
index off  old  runs 9  wall median 110.6 us  cpu median 92.56 us (min 91.87, max 92.97)
index off  new  runs 9  wall median 110.6 us  cpu median 92.52 us (min 89.64, max 94.10)
index off  new/old: wall +0.0 %, cpu -0.0 %, cpu by minimum -2.4 %
index on  old  runs 9  wall median 222.0 us  cpu median 179.57 us (min 178.55, max 182.38)
index on  new  runs 9  wall median 222.0 us  cpu median 180.05 us (min 178.43, max 184.68)
index on  new/old: wall +0.0 %, cpu +0.3 %, cpu by minimum -0.1 %
```

The new build costs between 0.0 % and +0.3 % CPU time per transaction on
the normal path, in the median; single runs spread by about 1 % to 3 %.

Not covered: Linux; more than one writing process; batches other than 8;
a file with the switch on and a connection that does not defer; a
checkpoint policy fitted to the higher rate; a quiet machine.

## Plan-change 52: the write tail under group commit (2026-11-20)

Question: why is the 99th percentile of a write 367 ms with the index
(step 4, configuration C), and what removes it. Same machine and same run
as configuration C: 4 warehouses, 8 workers feeding one writer, group
commit on, batches of up to 8, `fullfsync` and `checkpoint_fullfsync` on,
15 s warm-up, 120 s measured, 2 repetitions. `src/` at 87b4286. Only the
checkpointer differs between the variants.

```
spike/group-commit/tail.sh build/pc52/tail                                              (22 runs)
VARIANTS="sync2 sync3 b512sync3 wrsync3" spike/group-commit/tail.sh build/pc52/tail2   (12 runs)
```

The driver has three new options: `-trace` (every process logs slow
writes, `PASSIVE` and `RESTART` with times), `-cksync N` and `-ckpass N`.
`spike/group-commit/tail_trace.py` reads a trace.

| Variant | Checkpointer |
|---|---|
| base | `PASSIVE` every second, `RESTART` above 64 MiB of WAL in use (operating notes §2, as in step 4) |
| sync, sync2, sync3 | before the `RESTART`, the checkpointer syncs the database file itself, without a lock: once, or 2 or 3 times with a `PASSIVE` between two syncs |
| pass | one more `PASSIVE` before the `RESTART`, no sync (control) |
| bound512 | `RESTART` above 512 MiB |
| b512sync, b512sync3 | bound 512 MiB with 1 or 3 syncs |
| writer | the writer runs the `RESTART` between two batches |
| wrsync, wrsync3 | the same, after 1 or 3 syncs by the checkpointer |
| nockfull | `checkpoint_fullfsync` off (control; not safe against power loss) |

Output, first command (values of the two repetitions; NOPM is new-orders
per minute; latency of write transactions as the workers see it):

```
runs: 22, failed or not ok: 0
engine    variant   NOPM          p50 ms        p99 ms        p99.9 ms      max ms      restarts  WAL max MiB
immu-idx  base      11894/12056   13.7/13.7     366.7/366.7   389/382       486/477     96/95     223/480
immu-idx  sync      13443/13364   14.0/14.0     206.5/206.5   272/267       274/522     83/84     229/224
immu-idx  pass      12160/12098   13.7/13.7     366.7/366.7   389/382       576/480     93/94     500/222
immu-idx  bound512  13546/13631   13.7/13.7     29.6/29.6     578/578       671/584     35/35     687/686
immu-idx  b512sync  14363/14504   14.0/14.0     31.5/30.9     374/374       816/965     32/32     695/695
immu-idx  writer    12000/12055   13.7/13.7     289.1/283.5   313/313       327/854     127/126   171/196
immu-idx  wrsync    13414/13492   14.0/14.0     179.8/179.8   215/215       222/231     98/98     198/197
immu-idx  nockfull  11923/12031   13.7/13.7     366.7/366.7   474/382       484/484     97/96     220/223
immu      base      21534/21720   8.5/8.5       16.7/16.7     211/211       262/451     110/110   151/150
immu      sync      23076/23322   9.2/8.9       17.7/18.1     105/105       130/130     103/103   153/154
immu      wrsync    23534/23736   9.0/8.7       17.7/17.4     99/97         103/102     110/110   143/143
```

Second command:

```
runs: 12, failed or not ok: 0
engine    variant   NOPM          p50 ms        p99 ms        p99.9 ms      max ms      restarts  WAL max MiB
immu-idx  sync2     14120/14158   14.2/14.2     38.4/45.0     166/173       222/228     77/78     231/224
immu-idx  sync3     14307/14400   14.5/14.2     36.9/40.7     139/139       149/213     74/74     222/226
immu-idx  b512sync3 15096/15116   14.0/14.0     30.9/31.5     139/139       774/313     30/30     699/833
immu-idx  wrsync3   14546/14466   14.2/14.5     39.1/39.9     116/116       127/136     78/79     206/208
immu      sync3     24102/23894   9.4/9.4       17.7/17.7     55/55         57/73       96/96     151/156
immu      wrsync3   24394/24370   9.4/9.4       17.4/17.7     46/46         54/55       98/98     157/155
```

All 34 runs passed the end checks (ledger grew by the number of committed
transactions, `integrity_check` ok).

Trace of one base run with the index (`immu-idx-base-1`):

```
PASSIVE passes 86, RESTARTs 86 (ok 86)
  PASSIVE duration                             n   86  median     68  p90     74  max     77 ms
  RESTART total                                n   86  median    331  p90    354  max    424 ms
  RESTART waiting for the write lock (at most) n   86  median      4  p90     22  max     88 ms
  RESTART from the last wait to the end        n   86  median    322  p90    341  max    364 ms
  frames the PASSIVE before had left: median 0
write transactions >=  50 ms:   688, overlapping a RESTART   688 (100.0 %), overlapping a PASSIVE     0
write transactions >= 100 ms:   688, overlapping a RESTART   688 (100.0 %), overlapping a PASSIVE     0
write transactions >= 200 ms:   688, overlapping a RESTART   688 (100.0 %), overlapping a PASSIVE     0
```

Trace of one run with three syncs (`immu-idx-sync3-1`):

```
PASSIVE passes 192, RESTARTs 64 (ok 64)
  PASSIVE duration                             n  192  median     36  p90     73  max    182 ms
  RESTART total                                n   64  median     96  p90    110  max    180 ms
  RESTART waiting for the write lock (at most) n   64  median      4  p90     10  max     61 ms
  RESTART from the last wait to the end        n   64  median     91  p90    105  max    119 ms
  frames the PASSIVE before had left: median 0
write transactions >=  50 ms:   504, overlapping a RESTART   504 (100.0 %), overlapping a PASSIVE     0
write transactions >= 100 ms:   480, overlapping a RESTART   480 (100.0 %), overlapping a PASSIVE     0
write transactions >= 200 ms:     0, overlapping a RESTART     0 (0.0 %), overlapping a PASSIVE     0
```

What the figures say:

- **Cause.** Every write slower than 50 ms in the base run (688 of 688)
  overlaps a `RESTART`. A `RESTART` takes a median 331 ms, of which the
  wait for the write lock is 4 ms; the rest it spends holding the lock.
  One `RESTART` a second stalls all 8 workers, which is 1.4 % of the
  write transactions, so the stall is the p99.
- **What the `RESTART` does in that time.** A process sample of the
  checkpointer (`sample`, 12 s, one run): 2,470 samples inside `RESTART`,
  of them 2,040 (83 %) in the sync of the database file, 266 in
  `ftruncate`, 73 waiting for the lock, 43 writing pages. SQLite syncs the
  database file only when a checkpoint reaches the end of the WAL. A
  `PASSIVE` under continuous writes never does, so it writes its pages
  (about 70 ms) and leaves them unsynced; the `RESTART` then syncs a
  second's worth of pages under the write lock.
- **It is the write-out, not the cache flush.** With
  `checkpoint_fullfsync` off the `RESTART` takes the same time (327 ms).
- **A second `PASSIVE` does not help** (pass: 327 ms, p99 367 ms): there
  is little left to copy; the sync is the cost.
- **Syncing first, once, halves it** (p99 207 ms). The sync takes about
  330 ms, and what the writer commits meanwhile is again unsynced work for
  the `RESTART`.
- **Syncing two or three times removes it from the p99:** 38 to 45 ms with
  two rounds, 37 to 41 ms with three (base 367 ms); p99.9 139 ms (base 382
  to 389 ms); the `RESTART` takes a median 96 ms. Throughput rises from
  11,975 to 14,354 new-orders per minute (+20 %), mean of two runs each.
- **A higher bound makes the stall rarer and longer:** at 512 MiB p99 is
  30 ms, p99.9 578 ms, and the WAL reaches 687 MiB. With three syncs p99.9
  is 139 ms.
- **The writer running the `RESTART`** has no lock wait and the shortest
  worst case with three syncs (maximum 127 and 136 ms; p99.9 116 ms).
- **Without the index** the same stall is 163 ms at the median and shows
  at p99.9 (211 ms). With three syncs p99.9 is 55 ms and throughput rises
  from 21,627 to 23,998 (+11 %).

Not covered: Linux and other storage; `fullfsync` off; loads other than 8
workers and 4 warehouses; a long-lived reader during the run; `TRUNCATE`;
more than three rounds; the `sample` figure is from one 12 s sample. The
remaining stall (about 90 ms with the index) was not broken down.


## Plan-change 52: crash test, step 4 benchmark and write tail in a Linux container (2026-11-21)

The three measurements of plan-change 52 again, on Linux. **This is a
container, not Linux hardware:** apple/container on the same Mac, Debian
12, kernel 6.18.15, arm64, 11 CPUs, ext4 on a virtual disk (`/dev/vdb`).
A flush costs about 0.16 ms there (step 1), against several milliseconds
on macOS with `fullfsync`. The figures say how the design behaves on Linux
when the flush is cheap. They do not say what a server with a real disk
gives.

`src/` at 596035b (copied in; the container has no git), old build from
`src/` at 21eb376. One command ran all three; it started at 22:50 UTC on 2026-11-20
(`machine.txt`) and took about 80 minutes:

```
OLDSRC=/w2/oldsrc/src REPS=2 spike/group-commit/linux.sh /w2/lx
== crash test
make group-commit: exit 0
group-commit: no violation in the design, both negative controls caught
== benchmark
bench4: exit 0
== write tail
tail: exit 0
== done
```

`linux.sh` runs `make BUILD=build/pc52/lt group-commit`, loads the two
templates (4 warehouses), then `bench4.sh` (part 1 only, `REPS2=0`) and
`tail.sh` with `VARIANTS="base sync sync3 bound512 wrsync3"`. Copies of
the summaries are in `build/pc52/linux/` (not in git).

### Crash test

`make group-commit` passed: no violation in the design, and both negative
controls showed their violation and nothing else. Last lines:

```
  violations: OPEN 0, FLUSH 0, PUB 686, PREFIX 0, ROWS 0, WRITE 0 (images with any: 686)
PASS: negative control, PUB violations expected and nothing else
group-commit: no violation in the design, both negative controls caught
```

This is the short run of `make group-commit` (50 transactions, 4 seeds per
crash point), not the long run of step 4.

### Step 4 benchmark

8 workers, one writer, batches of up to 8, 15 s warm-up, 120 s measured,
2 repetitions. On Linux `fullfsync` has no effect; the heading is the
script's.

```
runs: 16, failed or not ok: 0

fullfsync on (new-orders per minute)
  immu      A old build, flush per commit     33728 23012                            mean   28370
  immu      B new build, switch off           47464 33618                            mean   40541   x1.429 of A   per rep: +40.7% +46.1%
  immu      C new build, group commit (real)  50994 51750                            mean   51372   x1.811 of A   write p50 2.8 ms p99 6.3 ms, 8.0 commits per flush
  immu      D new build, shim batches         62834 57866                            mean   60350   x2.127 of A   write p50 3.1 ms p99 8.6 ms, 8.0 commits per flush
  immu-idx  A old build, flush per commit     6640 6612                              mean    6626
  immu-idx  B new build, switch off           7254 7466                              mean    7360   x1.111 of A   per rep: +9.2% +12.9%
  immu-idx  C new build, group commit (real)  7040 7106                              mean    7073   x1.067 of A   write p50 22.5 ms p99 342.3 ms, 8.0 commits per flush
  immu-idx  D new build, shim batches         6990 8036                              mean    7513   x1.134 of A   write p50 25.4 ms p99 104.3 ms, 8.0 commits per flush
```

- **Without the index** group commit gives 1.81× of the old build and
  1.27× of the new build with the switch off (51,372 against 40,541).
  Step 1 predicted 1.1 to 1.8× with the shim.
- **With the index there is no gain:** C is 1.07× of A and below B
  (7,073 against 7,360). The flush does not set the pace there; the work
  per commit does. On macOS the same comparison gave 3.03×.
- **A and B without the index are not stable.** The two repetitions differ
  by 32 % (A) and 29 % (B), and B is 43 % above A although the switch is
  off; on macOS B was within 1 % of A. Two repetitions do not say whether
  this is the build or the machine (the Mac was in use). The 1.81× carries
  that doubt; C itself is steady (50,994 and 51,750).
- **The write tail with the index is there too:** p99 342 ms in C.

### Write tail

Same variants as on macOS (section before this one), 2 repetitions of
120 s, all traced.

```
runs: 18, failed or not ok: 0
engine    variant   NOPM          p50 ms        p99 ms        p99.9 ms      max ms      restarts  WAL max MiB
immu-idx  base      7186/7255     22.0/22.0     413.0/325.6   556/556       878/818     80/75     875/547
immu-idx  sync      7409/7426     22.5/22.5     187.0/206.5   295/289       297/299     98/94     294/285
immu-idx  sync3     7554/7380     22.5/22.9     194.6/194.6   295/295       323/306     78/81     452/290
immu-idx  bound512  8084/8093     22.0/21.6     105.3/81.4    763/778       789/777     21/22     1242/784
immu-idx  wrsync3   7466/7275     22.9/23.9     206.5/210.6   301/301       302/305     100/100   176/169
immu      base      52016/52833   2.8/2.8       6.5/6.5       524/524       858/952     91/87     859/1451
immu      sync      55623/55827   2.8/2.8       38.4/37.6     142/134       387/249     89/87     460/995
immu      sync3     56484/56336   2.8/2.8       39.1/36.1     67/64         171/175     89/89     466/465
immu      wrsync3   56260/56540   2.8/2.8       37.6/34.1     72/63         246/104     89/89     466/460
```

`tail_trace.py` now also reads the checkpointer's own sync of the database
file (lines `Y`). Last 60 s of three runs
(`python3 spike/group-commit/tail_trace.py /w2/lx/tail/trace/<run>/t`):

```
=== immu-idx-base-1          (as written by tail.sh, 120 s)
PASSIVE passes 86, RESTARTs 86 (ok 72)
  PASSIVE duration                             n   86  median     16  p90     18  max    290 ms
  RESTART total                                n   72  median    346  p90    559  max    902 ms
  RESTART waiting for the write lock (at most) n   72  median     42  p90    210  max    255 ms
  RESTART from the last wait to the end        n   72  median    292  p90    328  max    719 ms
write transactions >= 100 ms:   624, overlapping a RESTART   600 (96.2 %), overlapping a PASSIVE    48
write transactions >= 200 ms:   560, overlapping a RESTART   544 (97.1 %), overlapping a PASSIVE    24
=== immu-idx-sync3-1
PASSIVE passes 123, RESTARTs 41 (ok 36)
  RESTART total                                n   36  median     66  p90    191  max    377 ms
  RESTART from the last wait to the end        n   36  median     25  p90     72  max    122 ms
  database sync by the checkpointer (no lock)  n  123  median     23  p90    285  max    344 ms
write transactions >= 100 ms:   544, overlapping a RESTART    72 (13.2 %), overlapping a PASSIVE   304, a database sync   472
write transactions >= 200 ms:   128, overlapping a RESTART     0 (0.0 %), overlapping a PASSIVE   104, a database sync   128
=== immu-sync3-1
PASSIVE passes 113, RESTARTs 38 (ok 38)
  RESTART total                                n   38  median     11  p90     64  max    185 ms
  database sync by the checkpointer (no lock)  n  114  median     90  p90    436  max    469 ms
write transactions >=  50 ms:   581, overlapping a RESTART    48 (8.3 %), overlapping a PASSIVE     8, a database sync   533
write transactions >= 100 ms:    16, overlapping a RESTART    16 (100.0 %), overlapping a PASSIVE     0, a database sync     0
write transactions >= 200 ms:     0, overlapping a RESTART     0 (0.0 %), overlapping a PASSIVE     0, a database sync     0
```

The same reader on the macOS trace `build/pc52/tail2/trace/immu-idx-sync3-1`
gives 0 slow writes overlapping a database sync (248 of 248 overlap a
`RESTART`).

- **The cause is the same as on macOS.** In the base run with the index
  97 % of the writes over 200 ms overlap a `RESTART`, which holds the lock
  for a median 292 ms.
- **The sync rounds shorten the `RESTART` here too** (median 346 to 66 ms
  with the index, 438 to 10 ms without).
- **With the index they move the stall instead of removing it.** Every
  write over 200 ms in the sync3 run (128 of 128) overlaps the
  checkpointer's own sync, which holds no SQLite lock. p99 falls from
  326–413 ms to 195 ms and stays there, with one round as with three;
  on macOS three rounds gave 37–41 ms. So on this file system a sync of
  the database file delays commits by itself. Why: next section (the
  guess made here on 2026-11-21, the ext4 journal, was wrong).
- **Without the index the rounds work as on macOS at the far end:** p99.9
  falls from 524 ms to 64–67 ms, the largest WAL from 859–1,451 MiB to
  466 MiB, and throughput rises 7 %. p99 rises from 6.5 ms to 36–39 ms:
  writes of 50 to 100 ms now overlap the sync (533 of 581).
- **A higher bound** (512 MiB, with the index) gives the best throughput
  (8,089, +12 %) and p99 81–105 ms, with a stall of about 770 ms at p99.9
  and a WAL of up to 1.2 GiB.
- **The base policy does not hold the WAL at this write rate:** up to
  875 MiB with the index and 1,451 MiB without, against a 64 MiB bound;
  14 of 86 `RESTART`s gave up after the busy timeout in the traced run.

Not covered: Linux on real hardware and a real disk; other file systems
and ext4 mount options (`data=`, `commit=`); why the database sync delays
commits; more than 2 repetitions; a quiet machine; `sync_file_range` or
smaller, more frequent syncs as a way to spread the write-out; the long
crash run.

## Plan-change 52: why a sync of the database file delays commits in the Linux container (2026-11-21)

Question from the section before: with the sync rounds, writes with the
index wait during the checkpointer's own sync of the database file, which
holds no SQLite lock. Why. Same container (Debian 12, kernel 6.18.15,
ext4 on the virtual disk `/dev/vdb`, write cache on, no FUA). All of this
is about that virtual disk; nothing here was run on real hardware.

### 1. Which call waits

One 60 s run with the index and three sync rounds under `strace`, only
sync calls traced (the run reached 6,944 new-orders per minute, against
about 7,400 untraced):

```
strace -f --seccomp-bpf -y -T -ttt -e trace=fsync,fdatasync,ftruncate,sync_file_range -o s.out \
  lx/tail/tpcc -db lx/st/run/x.db -engine immu-idx -warehouses 4 -reuse -workers 8 -mode queue \
  -fsync full -group 8 -gc 1 -seconds 60 -warmup 10 -cksync 3

pid 1990 fsync     x.db-wal  n  2015 median    0.9 p90    1.6 p99  148.5 max  263.2 ms, >=50ms 60     (the writer)
pid 1980 fsync     x.db      n   211 median   12.7 p90  274.6 p99  314.7 max  323.4 ms, >=50ms 56     (the checkpointer)
pid 1980 fsync     x.db-wal  n   158 median    0.4 p90    0.9 p99    1.4 max    2.4 ms, >=50ms 0
writer WAL fsync overlapping a db fsync n   139 median   36.9 p90  174.0 max  263.2 ms, >=50ms 60, >=100ms 40
writer WAL fsync not overlapping        n  1876 median    0.9 p90    1.4 max    4.4 ms, >=50ms 0, >=100ms 0
db fsync time total 14.2 s of 60.3 s
```

The writer's `fsync` of the WAL is the call that waits: 0.9 ms alone, a
median 37 ms and up to 263 ms while the checkpointer's `fsync` of the
database file runs. The analysis script was ad hoc and is not in the
repository; the figures are from this one run.

### 2. Not the ext4 journal

SQLite built with `-DHAVE_FDATASYNC=1` (it then calls `fdatasync`, which
does not commit the journal for a changed timestamp), against the normal
build, same session, 2 × 60 s:

```
SQOPTS="-DHAVE_FDATASYNC=1" TPL=lx/tpl VARIANTS="base sync3" REPS=2 SECS=60 spike/group-commit/tail.sh lx/fd-fdatasync
(and without SQOPTS into lx/fd-fsync)

== fsync
engine    variant   NOPM          p50 ms        p99 ms        p99.9 ms      max ms      restarts  WAL max MiB
immu-idx  base      7011/7063     22.5/22.5     396.9/332.1   567/556       612/554     41/43     412/318
immu-idx  sync3     7479/7367     22.5/22.9     214.8/214.8   319/289       341/320     43/44     427/444
immu      base      54802/55031   2.8/2.8       6.2/6.5       430/421       519/629     53/51     456/1403
immu      sync3     57362/58077   2.8/2.8       36.9/34.7     63/58         142/76      51/51     467/466
== fdatasync
immu-idx  base      7208/7226     22.9/22.5     332.1/421.2   556/534       628/558     37/35     474/541
immu-idx  sync3     7366/7456     22.9/22.5     198.5/190.8   284/278       284/280     47/45     290/298
immu      base      55549/55296   2.8/2.8       6.2/6.3       503/503       613/520     50/52     1023/900
immu      sync3     57456/58210   2.8/2.8       31.5/31.5     56/52         177/106     50/51     460/469
```

No difference beyond the spread of the runs. With `fdatasync` every write
over 200 ms in the sync3 run still overlaps a database sync (150 of 150).

### 3. Two files, no SQLite

`spike/group-commit/twofile.c` (Linux only): one thread overwrites 32 KiB
in a preallocated log file and syncs it, in a loop; another writes random
4 KiB pages into a 1 GiB data file once a second and syncs it. 20 s each.
Latency of the log sync, in ms:

```
cc -std=c11 -O2 spike/group-commit/twofile.c -o lx/twofile -lpthread; ./twofile tf -seconds 20 [options]
```

| Log sync | Data file per second | Data sync | Log sync alone, median / max | Log sync during a data sync, median / p99 / max |
|---|---|---|---|---|
| `fsync` | nothing | – | 0.07 / 6.1 | – |
| `fsync` | 64 MiB written, never synced | – | 0.07 / 6.4 | – |
| `fsync` | 64 MiB, `fsync` | 283 ms | 0.08 / 5.6 | 10.6 / 47 / 96 |
| `fdatasync` | 64 MiB, `fdatasync` | 279 ms | 0.07 / 7.8 | 8.9 / 41 / 195 |
| `fdatasync` | 16 MiB, `fdatasync` | 85 ms | 0.07 / 3.9 | 7.9 / 35 / 54 |
| `fdatasync` | 256 MiB, `fdatasync` | 517 ms | 0.07 / 3.7 | 7.4 / 31 / 59 |
| `fdatasync` | 64 MiB + 16 MiB appended, `fdatasync` | 288 ms | 0.07 / 6.2 | 9.1 / 64 / 130 |
| `fdatasync` | 64 MiB, `sync_file_range` then `fdatasync` | 274 ms | 0.07 / 4.3 | 8.7 / 48 / 110 |
| `fdatasync` | 64 MiB, synced every 1,024 pages | 22 ms | 0.07 / 5.5 | 5.5 / 19 / 21 |
| `fdatasync` | 64 MiB, synced every 128 pages | 2.8 ms | 0.08 / 8.1 | 0.14 / 3.2 / 9.2 |

With log writes of 2 MiB (about a batch of 8 commits with the index): log
sync alone 0.53 ms; during a 64 MiB data sync median 8.2, max 91 ms;
with the data synced every 128 pages median 3.3, max 17 ms.

- **The delay needs no SQLite, no journal and no file growth.** A
  preallocated log file synced with `fdatasync` is delayed a hundredfold
  (0.07 to about 9 ms at the median, up to 195 ms) while another file on
  the same disk is synced.
- **Unsynced dirty pages do no harm.** Only the sync of the other file
  delays the log.
- **The delay follows the size of the piece being synced**, not the
  amount per second: every 128 pages, the worst log sync is 9 ms.
- So two syncs meet at the device: each ends with a cache flush of the
  virtual disk, and the log's flush waits while the other file's pages are
  on their way. *Which layer makes it wait (the block layer, the virtual
  disk, or the Mac's storage under it) was not examined;* the container
  has no kernel tracing.

### 4. Small pieces in the benchmark

New driver option `-cksyncp 1`: the checkpointer syncs the database file
after every `PASSIVE`. With a short `-ckperiod` the pages then reach the
disk in small pieces. 2 × 60 s, same session:

```
TPL=lx/tpl VARIANTS="base sync3 p25 p100sync p25sync p10sync" REPS=2 SECS=60 spike/group-commit/tail.sh lx/piece

runs: 24, failed or not ok: 0
engine    variant   NOPM          p50 ms        p99 ms        p99.9 ms      max ms      restarts  WAL max MiB
immu-idx  base      7497/7091     22.5/22.0     319.2/338.8   651/534       645/569     34/50     597/281
immu-idx  sync3     7392/7291     22.9/22.9     179.8/190.8   267/278       293/313     40/43     750/449
immu-idx  p25       7081/7108     26.9/26.9     130.9/114.0   198/180       229/264     92/98     146/115
immu-idx  p100sync  6730/6983     25.8/25.3     97.3/97.3     156/110       164/139     86/90     118/120
immu-idx  p25sync   7577/7315     27.4/27.4     86.4/109.6    156/160       177/169     98/102    140/140
immu-idx  p10sync   7475/7519     26.3/26.3     123.4/116.3   173/169       192/168     115/114   138/139
immu      base      54978/55240   2.8/2.8       6.3/6.2       421/421       532/524     54/53     463/458
immu      sync3     57204/57929   2.8/2.8       35.4/34.1     67/59         119/105     51/52     460/465
immu      p25       41052/41613   2.7/2.7       153.4/156.5   242/242       309/418     255/241   192/337
immu      p100sync  41155/40040   2.9/3.0       54.8/49.6     94/78         214/154     163/170   269/101
immu      p25sync   36309/34545   2.9/3.2       45.0/43.2     148/97        240/207     189/179   214/212
immu      p10sync   35668/36780   3.2/3.1       29.6/27.4     150/128       246/211     232/237   202/236
```

(p25: `PASSIVE` every 25 ms without the sync, as a control; pNsync:
`PASSIVE` every N ms, each followed by a sync.)

- **With the index small pieces halve the tail again:** p99 86–110 ms
  (`PASSIVE` and sync every 25 or 100 ms) against 180–191 ms with three
  rounds and 319–339 ms at the base; p99.9 110–160 ms against 267–278 and
  534–651 ms. No write took 200 ms in the traced p25sync run. Throughput
  is unchanged within the spread, the median rises from 22.5 to about
  26 ms, and the WAL stays below 140 MiB.
- **Most of that comes from the short period alone** (p25 without the
  sync: p99 114–131 ms). The remaining writes over 100 ms overlap a
  `RESTART` (96 of 112), which now mostly waits for the lock.
- **Without the index small pieces cost a quarter to a third of the
  throughput** (34,500–41,600 against 55,100) and give a worse tail than
  three rounds. There the checkpointer running all the time takes more
  from the writer than the long sync did. Three rounds stay the better
  choice (57,567, p99.9 59–67 ms).

Not covered: real hardware, where two syncs may not delay each other in
this way at all; which layer of the virtual disk makes the flush wait;
other file systems; periods between 100 ms and 1 s; pacing the sync by
bytes instead of by time; the same test on macOS (not needed there: no
slow write overlapped a database sync).

## Plan-change 52: tuning sweep on macOS (2026-11-22)

Question: what else on this Mac changes throughput and the write tail of
group commit, and what is worth keeping. Mac Studio, Apple M4 Max, 14
cores, macOS 27.2, internal SSD, `fullfsync` on; the machine was in use
(load average about 2.5). `src/` at a0c717d. Every run: TPC-C-style
driver, queue mode (workers feed one writer), group commit on for the
immu engines (`immu_flush()` after a batch), the shim for plain SQLite,
15 s warm-up, 2 repetitions interleaved. 4 warehouses and 4 KiB pages
unless the row says otherwise. Templates are loaded once per engine,
warehouse count and page size (`build/pc52/sweep-tpl/`).

New in the driver: `-longread N` (one more process holds a read
transaction open for N s, ends it, starts the next after 0.2 s) and more
settings in the JSON output. New script `spike/group-commit/sweep.sh LIST
DIR` runs a list of configurations; the lists are `build/pc52/sweep1.txt`
and `sweep2.txt` (not in git; every row's settings are in the last column
below). Names: `idx` = `immu-idx`, `imm` = `immu`, `sql` = plain SQLite;
`sync3` = three sync rounds before the `RESTART`; `wrsync3` = the same
with the writer running the `RESTART`; `bN` = `RESTART` above N MiB;
`gN` = batches of up to N; `wN` = N workers; `cN` = cache of N KiB;
`lrN` = a long reader holding N s; `ckNs` = `RESTART` busy timeout N s.

### First sweep: 49 configurations, 60 s each

```
REPS=2 SECS=60 spike/group-commit/sweep.sh build/pc52/sweep1.txt build/pc52/sweep1
runs: 98, failed or not ok: 0 
name           NOPM            mean     p50 ms      p99 ms        p99.9 ms    max ms      restarts  WAL MiB   settings
idx-base       11805/11839     11822    14.0/13.7   359.5/366.7   374/382     473/494     54/53     219/218   immu-idx 4 4096 
idx-sync3      14299/14125     14212    14.8/14.5   53.7/37.6     134/142     143/215     41/42     408/221   immu-idx 4 4096 -cksync 3
idx-wrsync3    14219/14279     14249    14.8/14.8   43.2/44.1     116/110     131/118     45/45     204/208   immu-idx 4 4096 -ckfair 1 -cksync 3
imm-base       21843/22046     21944    8.5/8.5     17.7/16.7     211/211     211/211     62/62     151/151   immu 4 4096 
imm-sync3      24020/24046     24033    9.4/9.4     17.7/19.2     53/54       56/95       55/55     158/149   immu 4 4096 -cksync 3
sql-base       35357/34870     35114    6.3/6.3     11.2/11.0     94/121      154/199     11/17     1225/561  sqlite 4 4096 
sql-sync3      34898/34758     34828    6.3/6.3     12.2/12.2     42/28       97/125      16/11     1024/1192 sqlite 4 4096 -cksync 3
idx-g2         7015/6997       7006     31.5/31.5   68.1/68.1     86/90       100/99      53/51     119/128   immu-idx 4 4096 -cksync 3 -group 2
idx-g4         10607/10560     10584    20.8/21.2   72.3/65.5     95/92       108/101     47/48     199/163   immu-idx 4 4096 -cksync 3 -group 4
idx-g16        14178/14194     14186    14.5/14.8   40.7/41.5     136/134     142/208     43/40     219/446   immu-idx 4 4096 -cksync 3 -group 16
idx-g32        19767/20071     19919    42.4/42.4   241.9/241.9   405/319     397/360     26/32     1722/1704 immu-idx 4 4096 -cksync 3 -group 32 -workers 32
imm-g2         8836/8816       8826     26.3/26.3   42.4/41.5     55/57       67/65       32/32     109/111   immu 4 4096 -cksync 3 -group 2
imm-g4         15467/15657     15562    14.5/14.0   36.9/33.4     46/47       47/53       58/59     101/99    immu 4 4096 -cksync 3 -group 4
imm-g16        33279/33930     33604    13.2/12.9   29.6/24.3     83/81       170/162     50/50     212/210   immu 4 4096 -cksync 3 -group 16 -workers 16
imm-g32        44179/44654     44416    19.6/19.2   86.4/88.1     142/139     165/168     46/46     294/284   immu 4 4096 -cksync 3 -group 32 -workers 32
idx-w1         4290/4372       4331     6.2/6.2     20.8/20.8     32/32       34/38       33/33     127/133   immu-idx 4 4096 -cksync 3 -workers 1
idx-w2         6705/7051       6878     7.4/7.3     25.8/23.9     49/48       58/56       53/54     126/118   immu-idx 4 4096 -cksync 3 -workers 2
idx-w4         10366/10826     10596    10.4/9.6    26.9/26.3     80/83       94/101      48/47     162/163   immu-idx 4 4096 -cksync 3 -workers 4
idx-w16        14089/14404     14246    30.9/29.6   123.4/128.4   153/187     169/236     42/41     469/255   immu-idx 4 4096 -cksync 3 -workers 16
imm-w1         4755/4876       4816     5.5/5.5     12.4/12.4     19/19       22/31       23/23     87/88     immu 4 4096 -cksync 3 -workers 1
imm-w2         8152/8557       8354     6.3/6.3     15.7/14.8     26/26       97/64       33/33     103/110   immu 4 4096 -cksync 3 -workers 2
imm-w4         15424/15704     15564    7.3/6.6     15.7/14.8     34/32       37/49       59/58     98/139    immu 4 4096 -cksync 3 -workers 4
imm-w16        24162/24741     24452    18.8/18.4   44.1/55.9     63/64       64/68       55/54     152/151   immu 4 4096 -cksync 3 -workers 16
idx-b128       14263/14610     14436    14.8/14.0   40.7/36.1     139/134     166/208     40/40     263/260   immu-idx 4 4096 -cksync 3 -ckbound 128
idx-b256       14622/14780     14701    14.2/14.0   33.4/33.4     139/142     165/160     24/24     459/452   immu-idx 4 4096 -cksync 3 -ckbound 256
idx-sync5      14522/14405     14464    14.8/14.5   40.7/38.4     107/142     160/448     40/39     222/224   immu-idx 4 4096 -cksync 5
idx-p25        10635/10727     10681    14.8/14.8   214.8/214.8   267/228     274/272     177/177   119/111   immu-idx 4 4096 -ckperiod 25
idx-p100sync   12676/12912     12794    14.8/14.5   111.8/133.6   142/163     334/280     98/96     127/120   immu-idx 4 4096 -ckperiod 100 -cksyncp 1
idx-p25sync    12232/12547     12390    15.7/14.8   91.7/109.6    128/160     212/178     127/138   127/112   immu-idx 4 4096 -ckperiod 25 -cksyncp 1
imm-p100sync   23214/23609     23412    9.4/8.7     51.6/52.7     75/77       209/80      105/109   91/94     immu 4 4096 -ckperiod 100 -cksyncp 1
idx-c64        14628/14905     14766    14.2/13.7   36.9/34.1     139/139     218/208     42/41     230/226   immu-idx 4 4096 -cksync 3 -cachekib 65536
idx-c256       14456/14893     14674    14.2/13.7   44.1/35.4     139/163     173/297     40/42     340/230   immu-idx 4 4096 -cksync 3 -cachekib 262144
idx-mmap       14332/14627     14480    14.5/13.7   33.4/33.4     142/145     143/270     40/40     357/220   immu-idx 4 4096 -cksync 3 -mmap 2147483648
imm-c256       24189/25385     24787    9.2/8.5     17.7/16.7     55/55       75/57       54/54     156/155   immu 4 4096 -cksync 3 -cachekib 262144
imm-mmap       24363/24657     24510    9.2/8.9     17.0/16.7     54/54       66/56       54/54     154/151   immu 4 4096 -cksync 3 -mmap 2147483648
idx-ps8k       14021/14160     14090    14.5/14.5   72.3/44.1     112/116     116/137     46/44     378/372   immu-idx 4 8192 -cksync 3
idx-ps16k      12624/12525     12574    16.4/16.4   76.7/81.4     86/119      110/585     49/47     626/608   immu-idx 4 16384 -cksync 3
imm-ps8k       22446/22719     22582    9.8/9.8     18.4/18.4     39/52       477/60      56/56     243/236   immu 4 8192 -cksync 3
imm-ps16k      21267/21263     21265    10.6/10.6   19.2/19.6     39/39       57/74       59/59     418/414   immu 4 16384 -cksync 3
idx-wh16       9795/9736       9766     20.8/20.4   81.4/84.7     219/215     238/225     32/33     500/383   immu-idx 16 4096 -cksync 3
imm-wh16       22801/23029     22915    9.8/9.4     20.8/19.2     55/56       55/78       53/52     149/144   immu 16 4096 -cksync 3
idx-lr5        10870/11080     10975    15.1/15.1   283.5/277.9   405/678     875/973     0/0       9699/10150 immu-idx 4 4096 -cksync 3 -longread 5
idx-lr30       10843/10634     10738    15.1/15.4   366.7/289.1   389/405     405/780     0/0       10055/9922 immu-idx 4 4096 -cksync 3 -longread 30
imm-lr5        17353/17274     17314    9.4/9.4     261.9/256.8   567/465     563/566     0/0       7016/7013 immu 4 4096 -cksync 3 -longread 5
imm-lr30       17126/17331     17228    9.4/9.4     267.1/261.9   374/374     659/764     0/0       6940/7017 immu 4 4096 -cksync 3 -longread 30
idx-nofull     12052/11955     12004    13.7/13.7   366.7/366.7   374/374     378/474     53/55     316/213   immu-idx 4 4096 -fullfsync 0
idx-nofull-s3  14376/14875     14626    14.5/13.7   41.5/35.4     110/110     173/140     44/44     221/223   immu-idx 4 4096 -fullfsync 0 -cksync 3
imm-nofull     22477/22229     22353    8.5/8.5     16.7/18.1     206/206     207/602     63/63     151/151   immu 4 4096 -fullfsync 0
imm-nofull-s3  24468/24899     24684    9.2/8.5     18.1/17.4     33/33       95/46       57/56     151/152   immu 4 4096 -fullfsync 0 -cksync 3
```

### Second sweep: 15 configurations, 120 s each

```
REPS=2 SECS=120 spike/group-commit/sweep.sh build/pc52/sweep2.txt build/pc52/sweep2
runs: 30, failed or not ok: 0 
name           NOPM            mean     p50 ms      p99 ms        p99.9 ms    max ms      restarts  WAL MiB   settings
idx-sync3      14666/14378     14522    14.0/14.2   36.9/36.9     142/139     252/215     73/74     225/224   immu-idx 4 4096 -cksync 3
idx-wrsync3    14746/14340     14543    14.0/14.5   36.1/39.9     126/114     129/191     78/79     212/209   immu-idx 4 4096 -ckfair 1 -cksync 3
imm-sync3      24542/24221     24382    8.7/9.4     16.7/17.0     55/54       73/56       95/96     347/152   immu 4 4096 -cksync 3
imm-wrsync3    24343/24248     24296    9.0/9.2     18.1/17.4     42/42       432/43      98/98     151/149   immu 4 4096 -ckfair 1 -cksync 3
idx-best8      15531/15428     15480    13.7/14.0   29.6/30.9     145/128     319/332     43/44     454/448   immu-idx 4 4096 -ckfair 1 -cksync 3 -ckbound 256 -cachekib 65536
imm-best8      25656/25262     25459    8.3/8.5     16.1/15.7     52/44       505/190     51/52     408/367   immu 4 4096 -ckfair 1 -cksync 3 -ckbound 256 -cachekib 262144
idx-g16w16     18784/18900     18842    22.9/22.5   49.6/49.6     202/187     801/262     41/42     554/559   immu-idx 4 4096 -ckfair 1 -cksync 3 -ckbound 256 -group 16 -workers 16
idx-g32w32     20591/20501     20546    41.5/41.5   219.1/210.6   267/247     276/251     57/62     603/610   immu-idx 4 4096 -ckfair 1 -cksync 3 -ckbound 256 -group 32 -workers 32
imm-g16w16     35136/35150     35143    12.7/12.7   22.0/22.0     77/75       304/422     50/50     428/436   immu 4 4096 -ckfair 1 -cksync 3 -ckbound 256 -group 16 -workers 16
imm-g32w32     45419/45600     45510    19.2/19.2   84.7/86.4     114/112     121/120     75/80     565/529   immu 4 4096 -ckfair 1 -cksync 3 -ckbound 256 -group 32 -workers 32
sql-wrsync3    35279/35052     35166    6.3/6.3     12.2/12.4     17/18       75/27       103/103   135/135   sqlite 4 4096 -ckfair 1 -cksync 3
idx-lr1        11182/11223     11202    15.7/16.1   272.5/277.9   578/474     579/670     3/4       18696/18626 immu-idx 4 4096 -cksync 3 -longread 1
idx-lr5-ck6s   1734/1811       1772     17.7/17.0   6102.9/6102.9 6103/6225   6081/6111   7/5       550/958   immu-idx 4 4096 -cksync 3 -longread 5 -ckms 6000
imm-lr1        20016/19851     19934    8.5/8.5     21.6/21.2     367/367     370/462     76/66     2240/3124 immu 4 4096 -cksync 3 -longread 1
imm-lr5-ck6s   3982/4316       4149     9.4/9.4     677.5/664.2   6103/6103   6071/6064   13/12     404/419   immu 4 4096 -cksync 3 -longread 5 -ckms 6000
```

All 128 runs passed the end checks (ledger grew by the committed
transactions, `immu_check` empty, `quick_check` ok).

### Writer profile with the index

One 40 s run (`immu-idx`, 8 workers, `-cksync 3`, 13,468 new orders per
minute), `sample` of the writer process for 15 s, 10,756 samples;
inclusive time, outermost frame only (script ad hoc, not in git):

```
sample <writer pid> 15 -file build/pc52/prof/writer.txt
  3880 unixSync                    36 %  the batch flush (F_FULLFSYNC)
  2430 index_update                23 %  index work, per row (it applies each change at once)
  2422   index_flush               23 %    inside index_update, not in addition
  1855     idx_chunk_read          17 %    of which 1026 recompute the chunk's internal hashes,
                                           628 run the SQL read, 139 decode
   329     idx_chunk_write          3 %
  1910 sqlite3PagerCommitPhaseOne  18 %  writing the WAL
  1064 unixRead                    10 %  page reads
   628 __semwait_signal             6 %  sleeping in the busy handler
```

### What the figures say

- **Long-lived readers are the largest risk found.** A reader that holds
  a snapshot stops every `RESTART`, and the WAL never restarts. With 5 s
  or 30 s reads (0.2 s between them) the WAL reached 7–10 GB in 75 s,
  throughput fell 23–28 % and write p99 rose to 257–367 ms. Even 1 s
  reads let the WAL reach 18.7 GB with the index (2.2–3.1 GB without)
  in 135 s, with p99 273–278 ms. Letting the `RESTART` wait 6 s for the
  reader is far worse: it holds the write lock while it waits, and
  throughput falls to 1,772 and 4,149, p99 up to 6.1 s.
- **Plain SQLite with the same checkpointer has no 367 ms tail, but its
  WAL is not bounded.** Its `RESTART` mostly gives up (45 times in one 60 s run) and
  the WAL reaches 1.0–1.2 GB. With the writer running the `RESTART`
  (`sql-wrsync3`) the WAL stays at 135 MiB and p99.9 is 17–18 ms. The
  earlier statement that plain SQLite "would behave the same" was
  reasoning, and it was wrong in this detail: the same checkpointer gives
  plain SQLite an unbounded WAL instead of a tail.
- **Batches as large as the number of waiting writers pay most.** With 16
  workers and batches of 16: 18,842 with the index (+30 % on `sync3` at
  8 workers, p99 50 ms) and 35,143 without (+44 %, p99 22 ms). With 32
  and 32: 20,546 (p99 215 ms) and 45,510 (p99 85 ms). More workers with
  the batch held at 8 give little (`idx-w16` 14,246, `imm-w16` 24,452).
  Below 8 workers the gain shrinks with the batch: 1 worker 4,331 / 4,816.
- **Best 8-worker setting:** the writer runs the `RESTART`, three sync
  rounds, bound 256 MiB, cache 64 MiB with the index (256 MiB without):
  15,480 with the index (+6.6 % on `sync3`, p99 30–31 ms, p99.9 128–145
  ms) and 25,459 without (+4.4 %, p99 16 ms).
- **Not worth changing:** five sync rounds (= three), `mmap` and a larger
  cache alone (+2–4 %, within the spread), 8 and 16 KiB pages (−1 to
  −12 %), the small pieces that helped in the Linux container (on macOS
  12,390–12,794 and p99 92–134 ms, worse than three rounds).
- **More data costs only with the index:** 16 warehouses give 9,766
  (−31 %, p99.9 215–219 ms) against 22,915 without the index (−5 %).
- **The "`fullfsync` off" rows do not measure what their name says.**
  `immu_flush()` syncs the WAL with `SQLITE_SYNC_FULL` itself
  (`src/immu.c`, `gc_wal_sync`), which on macOS is `F_FULLFSYNC` whatever
  `PRAGMA fullfsync` says. Those rows turned off `fullfsync` only for the
  checkpoint and the checkpointer's own sync, and they match the rows
  with it on. The batch flush stays safe; a comparison with a cheap flush
  on this Mac was not made.
- **Where the writer's time goes with the index:** the flush 36 %, index
  work 23 %, writing the WAL 18 %. Within the index work, reading a chunk
  (17 %) is the largest part, and most of that is recomputing the chunk's
  internal hashes on every read (about 10 % of the writer's time).
  *Corrected the same day:* a first version of this paragraph and of
  plan-change 55 said 46 %, counting `index_flush` twice although it runs
  inside `index_update`.

### Test suites at the same commit

Run after the sweeps, with the driver changes in place (`src/`
unchanged, a0c717d), separate build directory:

```
make BUILD=build/pc52/t4 test
  test_verify: 119238 checks, 0 failures
  test-dist: the generated build/dist files pass the suites above
  make test: exit 0
make BUILD=build/pc52/t4 sanitize
  sanitize: ASan+UBSan clean
  make sanitize: exit 0
PROGS=build/pc52/t4 TXNS=150 SEEDS=6 RUNS=2 spike/group-commit/crashtest.sh build/pc52/crash-t4
  crashtest: ALL PASSED
```

The long crash run, both runs added up (output `build/pc52/crash-t4.out`,
not in git):

| Runs | Crash points | Images | Images that lost an unflushed transaction | Violations |
| --- | --- | --- | --- | --- |
| Design, index off | 11,664 | 69,984 | 22,753 | 0 |
| Design, index on | 14,366 | 86,196 | 26,777 | 0 |
| Control without deferral | 6,344 | 38,064 | 0 | 0 |
| Negative control: acknowledged before the flush | 6,084 | 36,504 | 10,662 | FLUSH 60, nothing else |
| Negative control: publication without the sync | 5,977 | 35,862 | 16,637 | PUB 9,522, nothing else |

The figures equal those of the run against da30000 (decision record,
step 4): the recorded workloads are seeded, and `src/` did not change in
the paths they reach. `make wrappers` was not run.

Not covered: real Linux hardware; more than 2 repetitions; a quiet
machine; long runs (all runs are 60 or 120 s); the shipper or a verifier
as the long reader (`-longread` holds an idle snapshot); reads between
0.2 s and 1 s; batch sizes with the index between 16 and 32; the
remaining 110–145 ms at p99.9 with the index.

## Plan-change 53: `immu_checkpoint()` (2026-11-22)

The measured checkpoint policy as an SQL function (`src/immu.c`,
`fn_checkpoint`). Same Mac and driver as the tuning sweep, 120 s per run,
2 repetitions. New driver option `-ckfn`: 1 = the writer calls
`SELECT immu_checkpoint(ckbound, cksync, ckms)` every `ckperiod` ms between
two batches; 2 = the checkpointer process calls it instead of its own
policy. `best8` is the best hand-made setting of the sweep (the
checkpointer syncs, the writer runs the `RESTART`).

### Called by the writer

```
REPS=2 SECS=120 spike/group-commit/sweep.sh build/pc52/sweep3.txt build/pc52/sweep3
runs: 16, failed or not ok: 0 
name           NOPM            mean     p50 ms      p99 ms        p99.9 ms    max ms      restarts  WAL MiB   settings
idx-best8      15084/15230     15157    14.0/14.0   31.5/30.2     136/134     152/416     43/43     448/450   immu-idx 4 4096 -ckfair 1 -cksync 3 -ckbound 256 -cachekib 65536
idx-ckfn       11713/11834     11774    12.9/12.9   325.6/325.6   346/339     357/345     0/0       190/187   immu-idx 4 4096 -ckfn 1 -cksync 3 -ckbound 256 -cachekib 65536
idx-ckfn250    10076/9954      10015    13.4/13.7   130.9/130.9   142/145     147/149     0/0       49/49     immu-idx 4 4096 -ckfn 1 -cksync 3 -ckbound 256 -cachekib 65536 -ckperiod 250
imm-best8      25538/25330     25434    8.5/8.5     15.4/16.1     43/42       53/201      52/52     375/373   immu 4 4096 -ckfair 1 -cksync 3 -ckbound 256 -cachekib 262144
imm-ckfn       22082/22055     22068    8.3/8.3     162.8/166.1   211/215     217/232     0/0       184/183   immu 4 4096 -ckfn 1 -cksync 3 -ckbound 256 -cachekib 262144
idx-ckfn-g16   14288/13624     13956    21.6/22.0   374.0/381.5   397/421     409/701     0/0       246/222   immu-idx 4 4096 -ckfn 1 -cksync 3 -ckbound 256 -group 16 -workers 16
imm-ckfn-g16   29648/29356     29502    12.7/12.7   219.1/228.0   252/262     269/273     0/0       250/228   immu 4 4096 -ckfn 1 -cksync 3 -ckbound 256 -group 16 -workers 16
idx-ckfn-lr1   7708/7800       7754     15.7/14.8   544.9/534.2   602/602     847/948     5/3       9384/11925 immu-idx 4 4096 -ckfn 1 -cksync 3 -ckbound 256 -longread 1
```

On the writer the function is worse than the base policy: write p99 326 ms
with the index, throughput −22 %. No `RESTART` ran (the WAL stayed below
the bound). The cause is the `PASSIVE` itself: on the writer it reaches
the end of the WAL, because nothing is written while it runs, so SQLite
syncs the database file inside it, about 300 ms once a second, and every
worker waits. Calling it every 250 ms shortens the stall (p99 131 ms) and
costs more throughput (10,015).

### Called on a connection of its own

```
REPS=2 SECS=120 spike/group-commit/sweep.sh build/pc52/sweep4.txt build/pc52/sweep4
runs: 14, failed or not ok: 0 
name           NOPM            mean     p50 ms      p99 ms        p99.9 ms    max ms      restarts  WAL MiB   settings
idx-best8      16326/15880     16103    12.9/12.9   28.5/31.5     166/160     180/320     42/42     477/463   immu-idx 4 4096 -ckfair 1 -cksync 3 -ckbound 256 -cachekib 65536
idx-sync3b256  16130/15656     15893    12.9/12.9   27.4/32.7     215/206     449/266     41/41     491/494   immu-idx 4 4096 -cksync 3 -ckbound 256 -cachekib 65536
idx-ckfn2      16320/16222     16271    12.9/12.9   26.9/28.5     195/206     218/212     40/40     503/493   immu-idx 4 4096 -ckfn 2 -cksync 3 -ckbound 256 -cachekib 65536
imm-best8      26161/25988     26074    8.3/8.3     15.1/16.1     46/50       185/430     52/51     377/393   immu 4 4096 -ckfair 1 -cksync 3 -ckbound 256 -cachekib 262144
imm-ckfn2      26338/25335     25836    8.3/8.5     15.7/17.4     55/75       73/263      51/50     380/404   immu 4 4096 -ckfn 2 -cksync 3 -ckbound 256 -cachekib 262144
idx-ckfn2-g16  18000/18232     18116    22.9/22.9   69.5/210.6    289/272     375/450     48/54     1083/911  immu-idx 4 4096 -ckfn 2 -cksync 3 -ckbound 256 -group 16 -workers 16
imm-ckfn2-g16  32880/35222     34051    13.4/12.7   28.5/22.0     126/107     536/225     47/48     473/444   immu 4 4096 -ckfn 2 -cksync 3 -ckbound 256 -group 16 -workers 16
```

- **On its own connection it matches the best hand-made setting:** 16,271
  new orders per minute with the index (best8 16,103), p99 27–29 ms;
  25,836 without the index (26,074), p99 16–17 ms. No `RESTART` gave up
  with 8 workers.
- **The writer running the `RESTART` is not needed** once the rounds run
  first: the checkpointer's own `RESTART` (`sync3b256`, `ckfn2`) gives the
  same throughput and p99.
- With 16 workers and batches of 16: 18,116 with the index (p99 70 and
  211 ms in the two runs, 5 `RESTART`s gave up) and 34,051 without.
- The run with a 1 s reader (`idx-ckfn-lr1`, writer calling the function):
  the WAL still reaches 9.4–11.9 GB and 238 `RESTART`s report `busy`. The
  function reports the reader; it cannot remove it (plan-change 54).

Tests: `make group-commit` (114 checks of the functions and refusals,
among them the new ones; the crash test's writer now also calls
`immu_checkpoint()`, with unflushed commits) passes with no violation in
the design and both negative controls caught.

## Plan-change 55: decoded index chunks kept between flushes (2026-11-22)

`src/immu_index.c`: the chunks of levels 0 and 1 (the root chunk and the 64
below it) keep their row data and decoded nodes on the connection. A read
uses them only when the row it read is byte for byte the kept data;
otherwise it decodes as before. Storage format unchanged. Memory: about
1.2 MB per connection that writes the index (65 × 18 KB).

Correctness: `make index-cachecheck` builds the index suite with
`-DIMMU_IDX_CACHE_CHECK`, which decodes on every hit as well and fails
with `SQLITE_CORRUPT` if the kept nodes differ. The suite compares roots
and node counts after every commit with an independent recomputation and
covers rollbacks and savepoints.

```
make BUILD=build/pc53 index index-cachecheck
  test_index: 12419 checks, 0 failures
  decoded-chunk cache: 10087 hits, each checked against a fresh decode
  test_index: 12420 checks, 0 failures
```

Speed: an A/B with the same driver, built from `src/` at HEAD (old) and
from the working tree (new), interleaved old/new, 3 repetitions of 120 s,
8 workers, batches of 8, three sync rounds, bound 256 MiB, the writer
running the `RESTART` (`build/pc55/ab.sh`, not in git):

```
old  idx-s3b256   NOPM 15290/15254/15272    mean  15272  p99 30.2/32.7/30.2  ok True
old  imm-s3b256   NOPM 25767/23098/26148    mean  25004  p99 16.4/22.0/15.7  ok True
old  idx16-s3b256 NOPM 10560/7443/10692     mean   9565  p99 53.7/150.4/57.0  ok True
new  idx-s3b256   NOPM 16262/16080/16236    mean  16193  p99 28.5/28.5/27.9  ok True
new  imm-s3b256   NOPM 25234/26214/25486    mean  25645  p99 26.3/15.7/17.0  ok True
new  idx16-s3b256 NOPM 11106/11302/9818     mean  10742  p99 52.7/49.6/136.2  ok True
```

- **With the index at 4 warehouses: +6.0 %** (15,272 → 16,193), each of
  the three new runs above each old one, p99 28–29 ms against 30–33 ms.
- **Without the index: no change expected**, and the difference (+2.6 %)
  is within the spread (old 23,098–26,148).
- **With the index at 16 warehouses: +12 % on the means, +5 % on the
  medians** (10,560 → 11,106); one old run (7,443) and one new run (9,818)
  are outliers, so the gain there is not pinned down.
- The gain is the share of the writer's time spent re-deriving the two
  top levels (about 5 % of it by the profile). Deeper levels are read
  from different chunks by almost every commit and are not kept.

## Plan-change 54: how long read transactions stay open (2026-11-22)

**1. On the two test ledgers** (copies of the sweep templates, read only,
nothing else running; `spike/group-commit/readtx.c`): `immu-ship`'s step
as one read transaction (`immu_head()`, then `immu_tx_alh` and
`immu_export_tx` for 256 transactions), and the two full checks. The
template transactions are those of the load, about 860 entries each, so a
batch of them is far larger than a batch of OLTP transactions.

```
cc -std=c11 -O2 -D_DARWIN_C_SOURCE -DSQLITE_CORE -Isrc -Ibuild/sqlite-amalgamation-3540100 src/immu.c src/immu_verify.c \
  spike/group-commit/readtx.c build/pc52/bin/sqlite3.o -o build/pc54/readtx
build/pc54/readtx build/pc54/x.db           (a copy of each template)
== immu-idx-4-4096
ledger: 2421 transactions, 2096133 entries, batch 256
shipper batch at the start  (tx 1..): read transaction 312.4 ms, 72950099 bytes exported (cold)
shipper batch at the middle (tx 1210..): read transaction 322.5 ms, 83707374 bytes exported (cold)
shipper batch at the end    (tx 2166..): read transaction 254.3 ms, 57662385 bytes exported (cold)
shipper batch at the start  (tx 1..): read transaction 98.8 ms, 72950099 bytes exported
shipper batch at the middle (tx 1210..): read transaction 104.5 ms, 83707374 bytes exported
shipper batch at the end    (tx 2166..): read transaction 94.7 ms, 57662385 bytes exported
SELECT count(*) FROM immu_audit: 15.3 s, 0 rows
SELECT count(*) FROM immu_check: 0.0 s, 0 rows
== immu-idx-16-4096
ledger: 9323 transactions, 8084637 entries, batch 256
shipper batch at the start  (tx 1..): read transaction 324.3 ms, 72958377 bytes exported (cold)
shipper batch at the middle (tx 4661..): read transaction 352.3 ms, 83715190 bytes exported (cold)
shipper batch at the end    (tx 9068..): read transaction 286.0 ms, 57766067 bytes exported (cold)
shipper batch at the start  (tx 1..): read transaction 98.9 ms, 72958377 bytes exported
shipper batch at the middle (tx 4661..): read transaction 104.7 ms, 83715190 bytes exported
shipper batch at the end    (tx 9068..): read transaction 96.8 ms, 57766067 bytes exported
SELECT count(*) FROM immu_audit: 69.7 s, 0 rows
SELECT count(*) FROM immu_check: 0.0 s, 0 rows
```

`immu_check` returned at once because `count(*)` needs none of its
columns; this does not say how long a full `SELECT * FROM immu_check`
takes. `immu_audit` reads the whole ledger in one statement: 15 s for 2.1
million entries, 70 s for 8.1 million.

**2. Does a shipper-like reader stop the checkpoint?** The driver's long
reader with `-readms N -readgapms M` (hold N ms, wait M ms), against the
setting with `immu_checkpoint()` on its own connection, 2 × 120 s:

```
REPS=2 SECS=120 spike/group-commit/sweep.sh build/pc54/list.txt build/pc54/sweep
runs: 8, failed or not ok: 0 
name           NOPM            mean     p50 ms      p99 ms        p99.9 ms    max ms      restarts  WAL MiB   settings
idx-ref        16020/15943     15982    12.9/12.9   27.4/28.5     211/169     437/563     40/40     498/493   immu-idx 4 4096 -ckfn 2 -cksync 3 -ckbound 256 -cachekib 65536
idx-r300g50    13936/14246     14091    13.4/12.9   29.6/29.6     494/494     503/494     15/15     1972/961  immu-idx 4 4096 -ckfn 2 -cksync 3 -ckbound 256 -cachekib 65536 -readms 300 -readgapms 50
idx-r30g50     15800/15448     15624    12.9/13.2   27.9/29.6     215/252     1275/369    39/40     987/489   immu-idx 4 4096 -ckfn 2 -cksync 3 -ckbound 256 -cachekib 65536 -readms 30 -readgapms 50
idx-r100g1000  15799/15469     15634    12.9/13.2   28.5/30.9     215/211     383/1160    40/40     488/490   immu-idx 4 4096 -ckfn 2 -cksync 3 -ckbound 256 -cachekib 65536 -readms 100 -readgapms 1000
```

- **Reads of 300 ms with 50 ms between them** (a shipper catching up with
  large transactions) made 31 of 46 `RESTART`s give up: the WAL file grew
  to 1.1–2.1 GB, throughput fell 12 %, p99.9 rose from 169–211 ms to
  494 ms.
- **Reads of 30 ms** with 50 ms gaps, and reads of 100 ms once a second,
  changed nothing beyond the spread (2 `RESTART`s gave up in one run).

**What was changed:** `immu-ship` ends the read transaction of a batch
after `--batch-time` (default 25 ms; at least one transaction per batch),
besides the `--batch` count. Test: `TestRunBatchTimeCapsBatch` (1 ns: one
transaction per batch, the replica ends equal to the file, in order).
`immu_audit` is not split: its answer is about one snapshot. The
operating notes say it holds the WAL for its whole run.

### Test suites for plan-changes 53–55

```
make BUILD=build/pc53 test
  decoded-chunk cache: 10087 hits, each checked against a fresh decode
  group-commit: no violation in the design, both negative controls caught
  test-dist: the generated build/dist files pass the suites above
  make test: exit 0
make BUILD=build/pc53 sanitize
  sanitize: ASan+UBSan clean
  make sanitize: exit 0
```

The shipper's unit tests (`make ship-unit`, part of `make test`) include
`TestRunBatchTimeCapsBatch`. Not run: `make wrappers`, the long crash run
(`crashtest.sh` with `RUNS=2`) with the checkpoint calls in it.

## Plan-changes 53–55 in the Linux container (2026-11-23)

The container of the earlier Linux sections (Debian 12, kernel 6.18.15,
arm64, ext4 on a virtual disk with a cheap flush; not real hardware).
Tree of the three commits for 53–55, copied in; templates of 2026-11-21
(4 warehouses). Script `/w3/run53.sh` in the container (tests, then the
same driver settings as on macOS, 2 × 120 s; then the cache A/B, 3 × 120 s
interleaved).

Tests (rerun after copying `wasm/`, which the Makefile now includes):

```
make BUILD=build/l53 group-commit       group-commit: no violation in the design, both negative controls caught
make BUILD=build/l53 index              test_index: 12419 checks, 0 failures
make BUILD=build/l53 index-cachecheck   decoded-chunk cache: 10087 hits, each checked against a fresh decode
                                        test_index: 12420 checks, 0 failures
make BUILD=build/l53 ledger             test_ledger: 3051 checks, 0 failures
make BUILD=build/l53 sql                test_sql: 232 checks, 0 failures
```

Checkpointers:

```
runs: 12, failed or not ok: 0 
name           NOPM            mean     p50 ms      p99 ms        p99.9 ms    max ms      restarts  WAL MiB   settings
idx-base       10826/10934     10880    12.7/12.7   513.5/493.5   556/556     632/739     89/88     489/474   immu-idx 4 4096 
idx-best8      12550/12662     12606    13.2/13.2   136.2/130.9   272/247     335/655     49/49     442/442   immu-idx 4 4096 -ckfair 1 -cksync 3 -ckbound 256 -cachekib 65536
idx-ckfn2      12434/12726     12580    12.9/12.9   136.2/133.6   242/242     324/304     47/44     723/744   immu-idx 4 4096 -ckfn 2 -cksync 3 -ckbound 256 -cachekib 65536
imm-best8      56848/56677     56762    2.7/2.7     39.1/39.1     63/70       110/269     87/87     500/524   immu 4 4096 -ckfair 1 -cksync 3 -ckbound 256 -cachekib 262144
imm-ckfn2      55940/56840     56390    2.7/2.7     39.1/38.4     75/71       303/287     82/85     1036/578  immu 4 4096 -ckfn 2 -cksync 3 -ckbound 256 -cachekib 262144
idx-ckfn2-r300 9882/9794       9838     13.4/13.4   261.9/261.9   456/465     539/556     18/13     1738/3549 immu-idx 4 4096 -ckfn 2 -cksync 3 -ckbound 256 -cachekib 65536 -readms 300 -readgapms 50
```

Cache A/B (`idx-s3b256`: index, writer runs the `RESTART`, three rounds,
bound 256 MiB; old = `src/` before plan-change 55, new = with it):

```
old 8024/8114/7982 mean 8040 p99 183.4/190.8/187.0 ok True
new 12723/12647/12575 mean 12648 p99 133.6/130.9/139.0 ok True
```

- **`immu_checkpoint()` on its own connection matches the hand-made
  setting here too:** 12,580 against 12,606 with the index, 56,390
  against 56,762 without. Both beat the base policy with the index
  (10,880, p99 494–514 ms); p99 stays at 131–136 ms, the delay of a
  WAL sync during the database sync that this virtual disk shows
  (section "why a sync of the database file delays commits").
- **The shipper-like reader (300 ms every 350 ms)** made 43 and 51
  `RESTART`s give up, the WAL file reached 1.8–3.6 GB and throughput fell
  22 %, as on macOS.
- **The index cache gives +57 % here** (8,040 → 12,648, p99 −28 %),
  against +6 % on macOS. *Cause, checked:* Debian's `cc` does not define
  `__ARM_FEATURE_SHA2` by default (no `-march=armv8-a+crypto`), so this
  build uses the portable SHA-256 (`src/immu_verify.c`), although the
  CPU reports `sha2`. Hashing then costs several times more, and the
  hashes the cache saves are a larger share. On macOS the compiler
  enables the SHA instructions. So the Linux figures of all earlier
  sections with the index are from a build with the slow SHA-256.
- Not measured: the same with `-march=armv8-a+crypto`.

## Plan-change 59: SHA-256 instructions chosen at run time on Linux arm64 (2026-11-23)

**What changed.** On Linux arm64, a build whose compiler does not target
the SHA-256 instructions (Debian 12's default GCC 12.2) now compiles them in
through a target attribute and uses them when `getauxval(AT_HWCAP)` reports
`HWCAP_SHA2`, else the portable C (`src/immu_verify.c`).

**Setup.** apple/container VM `pc52` (Debian 12, arm64, 10 CPUs, 8 GB,
virtual disk), M4 Max host. Three builds of the TPC-C driver from the same
source: `portable` (`-DIMMU_PORTABLE_SHA256`, what a default Linux build
was before), `runtime` (the default build now) and `static`
(`-march=armv8-a+crypto`). Script: `spike/group-commit/run59.sh`, run in the
container as `/w3/run59.sh`. TPC-C as in "Plan-changes 53–55 in the Linux
container": 4 warehouses, page size 4096, `immu_checkpoint()` policy on its
own connection (`-ckfn 2 -cksync 3 -ckbound 256`), 120 s per run, builds
interleaved per repetition.

**Tests in the container** (`make BUILD=build/p59 <target>`): `unit` (both
SHA-256 builds), `p256`, `ledger`, `sql`, `index`, `index-cachecheck` and
`group-commit` exit 0; the default build reports itself as `armv8-sha2`:

```
test_hash (sha256 armv8-sha2): 667 checks, 0 failures
test_hash (sha256 portable): 667 checks, 0 failures
```

`proofs`, `verify` and `test-dist` pass their C parts (`0 local
failures`, and in `test-dist` the generated `build/dist` files pass
`test_hash` in both builds, `test_ledger`, `test_sql`, `test_enable`,
`test_inspect`, `test_transport` and `test_adopt`), then stop at the
cross-check with immudb's Go code: Go is not installed in the container
(`go: not found`). On macOS `make test` exits 0 with the change
(`build/pc59-test.log`, 48 suites with "0 failures"; the macOS build
targets the instructions, so its code path is unchanged).

**Hash speed** (one thread, `immu_sha256`):

```
portable build, portable: 65-byte messages 589 ns each; 1 MiB 228 MB/s
runtime build, armv8-sha2: 65-byte messages 56 ns each; 1 MiB 2677 MB/s
static build, armv8-sha2: 65-byte messages 56 ns each; 1 MiB 2663 MB/s
```

**TPC-C, new orders per minute** (`ab` with the index, 3 runs; `ab2`
without the index, 2 runs; p99 of write transactions in ms):

```
ab portable 12560/12700/12716 mean 12659 p99 133.6/130.9/128.4 ok True
ab runtime 22960/22621/22929 mean 22837 p99 79.8/84.7/83.0 ok True
ab static 23437/23154/22674 mean 23088 p99 81.4/79.8/83.0 ok True
ab2 portable 57384/57730 mean 57557 p99 36.9/34.7 ok True
ab2 runtime 64306/65374 mean 64840 p99 34.7/32.1 ok True
ab2 static 65062/64263 mean 64662 p99 35.4/35.4 ok True
```

- **With the index: +80 %** (12,659 → 22,837) and p99 −37 % (about 131 →
  83 ms). Without the index: +13 % (57,557 → 64,840).
- **The run-time choice costs nothing measurable:** `runtime` is within
  1 % of `static` in both cases, inside the spread of the runs.
- The `portable` figures match the earlier Linux runs (12,648 with the
  index in "Plan-changes 53–55 in the Linux container"), so those were all
  measured with the slow hash, as suspected there.
- Not tested: a CPU without the SHA-256 instructions (the fallback branch
  runs the same portable C that `-DIMMU_PORTABLE_SHA256` tests); clang on
  Linux (not installed in the container; the clang branch needs clang 16
  or later); x86-64 SHA-NI (Rosetta reports no SHA-NI, so no x86 path was
  written or measured); real Linux hardware.

## The long crash run with `immu_checkpoint()` calls (2026-11-23)

The long crash run had not been run since plan-change 53 added
`immu_checkpoint()` calls to the recorded workload
(`tests/test_crash_gc.c`: the writer calls `immu_checkpoint(0)` or
`immu_checkpoint(0, 1, 0)` with 5 % probability). It runs here against the
programs built from `src/` at ea3706a (plan-changes 53–55 and 59 in; built
by `make BUILD=build/pc59 test`), on macOS:

```
PROGS=build/pc59 TXNS=150 SEEDS=6 RUNS=2 spike/group-commit/crashtest.sh build/pc59/crash-ck
  basic: 114 checks, 0 failures
  ...
  crashtest: ALL PASSED
```

Both runs added up (output `build/pc59/crash-ck.out`, not in git; 37
minutes):

| Runs | Crash points | Images | Images that lost an unflushed transaction | Violations |
| --- | --- | --- | --- | --- |
| Design, index off | 12,017 | 72,102 | 22,345 | 0 |
| Design, index on | 14,663 | 87,978 | 25,771 | 0 |
| Control without deferral | 6,617 | 39,702 | 0 | 0 |
| Negative control: acknowledged before the flush | 6,267 | 37,602 | 10,312 | FLUSH 100, nothing else |
| Negative control: publication without the sync | 6,162 | 36,972 | 15,460 | PUB 8,004, nothing else |

The figures differ from the run before plan-change 53 (11,664 crash points
with the index off there) because the checkpoint calls change the recorded
operations; the seeds are the same. No configuration of the design shows a
violation, and both negative controls still show theirs, so the test still
detects the faults it is meant to find with the new calls in the workload.

Not covered: Linux (the crash test simulates power loss in its own VFS, so
the file system does not enter it); more than 2 repetitions; `make
wrappers`.
