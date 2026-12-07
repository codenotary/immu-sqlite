<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Decisions

These records were written during private development, when immu-sqlite was
Apache-2.0. It was first published under AGPL-3.0-only (3 Dec 2026); where a
record or a results file names Apache-2.0 for immu-sqlite itself, that is the
state at the time.

On 2026-11-15 the owner asked that open design decisions be settled by
agents arguing for the best answer (simplicity of integration into existing
SQLite deployments first), recorded here with evidence, and implemented
phase by phase. Each file has, per decision: options, arguments (integration
simplicity, correctness and the contract, immudb compatibility), decision,
spec, evidence.

| File | Covers |
| --- | --- |
| `phase2.md` | `immu_enable` options, table ids, catalog entries, backfill beyond 1,024 rows, non-STRICT tables, `immu_alter`, `immu_disable` (drop on the server side), FK actions (allowed with two exceptions), extra types (out of v1), `immu_history` / `immu_audit`, proposals 5, 6, 9, multi-column keys |
| `phase3-4.md` | Shipper as a separate Go sidecar without immudb imports, replication protocol, divergence and freeze, `_immu_states`, index root in `extra` as an `immu.idx` metadata entry, sparse Merkle tree, latest claims vs index |
| `phase5.md` | Single-file amalgamation generated from `src/`, loading paths, what apps must change, wide tables (P1: `immu_record` reads the row itself), WASM deferred, adoption API, packaging; two bugs found (F1 wrong ledger under ATTACH, F2 OMIT_VIRTUALTABLE build) |
| `group-commit.md` | Plan-change 52 (accepted 2026-11-19; steps 1 to 5 done, step 4 on macOS only; write tail examined; see the file): deferred flush per connection, `immu_flush()`, publication that syncs before it reads, refusals, crash test with negative controls; alternatives including merged transactions |

## Needs the owner (agents cannot decide these)

1. **Relicensing / BUSL-1.1.** Publishing packages or binaries, and an
   Apache-2.0 shipper feeding immudb replicas, depend on Codenotary's answer.
   `schema.proto` carries an Apache-2.0 header inside a BUSL-1.1 repository;
   the shipper design avoids depending on the answer (own `.proto`, no
   immudb imports).
2. **Downloads** for the wider wrapper matrix (better-sqlite3, go-sqlite3,
   JDK + sqlite-jdbc, .NET, Android, emsdk/wasi-sdk) and the Xcode licence
   for iOS simulator runs.
3. **CI provider** for Linux and Windows builds.
4. The deliverable list in CLAUDE.md (four `src/` files) versus a generated
   amalgamation and a Go shipper tool. Proceeding as decided here; the
   exception is recorded in CLAUDE.md when the code lands.
