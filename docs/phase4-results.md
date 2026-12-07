<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Phase 4 results: the current-value index

Phase 4 (plan, "Build phases"): opt-in current-value index, root in each
transaction, membership and non-membership proofs, audit rebuild. Exit
test: latest and absence proofs verify; write overhead measured with the
index on and off. Decisions: `docs/decisions/phase3-4.md` §5–7 (agents,
owner's delegation); plan-change 30, applied to `docs/plan.md`.

## What exists

- `src/immu_index.c`: a compact sparse Merkle tree over `SHA-256(key)` of
  every key ever written (rows and catalog), updated in the write path so
  rollback undoes it; each transaction's header carries the root as the
  `immu.idx` request-metadata entry in immudb's `extra`.
- **Superseded on 2026-11-19 (plan-changes 50):** storage is now one row
  per chunk of 6 levels; see `docs/phase6-results.md`. The next item
  describes Phase 4b as it was measured then.
- Storage (Phase 4b, plan-changes 33): one `_immu_index` row per non-empty
  node, `(depth, path, hash, key_hash, leaf_value)` with `PRIMARY KEY
  (path)`, where `path` is a chunked key (chunk g, the first 4·g bits of K,
  the node's heap position within its four levels), so four levels of a
  subtree sit together and a node shares a chunk with its sibling. Changes
  are queued and applied in one sorted depth-first pass: per row change in
  the same statement, per call for backfill and `immu_index_enable`. Node
  writes are `INSERT OR IGNORE` / `UPDATE OR IGNORE` with checked change
  counts (no nested statement journal). `immu_audit` checks that `path`
  decodes to the stored `depth`.
- Opt-in: `immu_init(name, '{"index": true}')` or `immu_index_enable()` on
  an existing ledger.
- `immu_verifiable_latest(table, pk..., trusted_tx)` and
  `immu_verify_latest(...)`: present / deleted / absent as of a state,
  proven by the index or claimed by a signature; `IMMU_REQUIRE_PROOF`.
- `immu_audit` rebuilds the tree and compares every root (check `index`).

## Evidence

The tree format is ours, not immudb's, so it is pinned by independent
implementations agreeing, and immudb pins everything around it:

| Check | Command | Result |
| --- | --- | --- |
| Go reference: recursive definition vs the update algorithm in three insertion orders; vectors deterministic | `make vectors-check` | pass |
| C tree vs `tests/vectors/smt.json`: roots, stored node counts, every proof byte for byte, 20 invalid proofs rejected at the stated stage, 39,446 byte flips rejected | `make index` | pass |
| immudb's vector script replayed with the index on vs `tests/vectors/index_extra.json` (committed by immudb with the `immu.idx` extra): entries, index roots, metadata, header bytes, inner hash, Alh, export | `make index` | identical |
| Root and node count after every commit vs an independent recomputation; rollback and savepoints restore the tree; enabling on an existing ledger | `make index` | pass |
| Latest-value answers: present / deleted / absent, proven and claimed, `IMMU_REQUIRE_PROOF`, wrong expectations, withheld entry, forked trust, stale answer, spliced entry, spliced claim, byte flips | `make index` | pass |
| A real immudb replica accepts the transactions with the extra, verifies them (`VerifyRow`, `VerifiedTxByID`), returns the root via `_tx_metadata`, and coexists with the server's own request metadata | `make gate-idx` | pass |
| Index off: every header unchanged | `make sql`, `make ledger`, `make proofs` | identical |

`make index`: 12,119 checks, 0 failures at Phase 4 (also clean under
ASan/UBSan and with a 2-statement cache); 12,374 after Phase 4b, which adds
batched-flush, backfill and depth/path tamper cases (also clean under
ASan/UBSan).

## Benchmark

`docs/bench-results.md`, sections "Phase 4" and "Phase 4b" (3 repetitions,
medians; Phase 4b ran the Phase 4 and 4b code interleaved).

- Durable single-row commits with the index: +0.03 ms (WAL), +0.5 ms
  (DELETE) after Phase 4b (Phase 4: +0.8 / +0.5). immu-sqlite with the
  index stays about 4 times faster than immudb per durable commit.
- Per changed row (`build/test_index <dir> bench 10000`): 66.9 µs in
  Phase 4, 38.4 µs after Phase 4b. 100-row transactions with the index,
  WAL no-fullfsync: 7.95 → 5.05 ms (index off: 0.56); WAL durable
  16.4 → 12.2 ms (immudb: 24.7).
- Backfill with the index: 16.5k → **30.2k rows/s** (WAL durable), above
  immudb's 28.3k; 21.8k → 56.0k rows/s without full flushes.
- Not reached: the brief's ≤ 15–20 µs per changed row holds for backfill
  (14 µs) but not for one change per statement (25–45 µs). Profiles put the
  rest in commit-side work (about five more pages per transaction to write
  to the WAL and checkpoint) and in SQLite's statement journal, which
  spills to a temp file once a statement copies more than 64 KiB.
- Proofs unchanged: current value proven in 0.18 ms, verified in 0.75 ms;
  absence proven in 0.04 ms. immudb has neither.
- Disk +86% (unchanged by Phase 4b).

## Not covered

Disabling the index (not offered in v1), index proofs served from the
replica's headers by a third-party client (the design allows it; no client
implementation), very large trees beyond the benchmark sizes.
