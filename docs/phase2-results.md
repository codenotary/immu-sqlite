<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Phase 2 results: the SQL layer

Phase 2 (plan, "Build phases"): supported-subset checks, row keys and
values, catalog entries, `versioned` mode, `immu_enable`, `immu_alter`,
`immu_history`, `immu_audit`. Exit test: immudb's client row verification
passes on immu-sqlite output. Open decisions were settled by agents under
the owner's delegation (`docs/decisions/phase2.md`, `phase5.md` §4) and are
recorded as plan-changes 17–25, all applied to `docs/plan.md`.

## Exit test: byte-identical to immudb

`make sql` (`tests/test_sql.c`) replays immudb's two vector scripts through
the SQL layer, each immudb statement as one SQLite transaction:
`CREATE TABLE` becomes `CREATE TABLE ... STRICT` plus `immu_enable`,
`ALTER TABLE` becomes `immu_alter`, `DROP TABLE` becomes `immu_disable`
plus `DROP TABLE`, DML stays DML. It compares every transaction with
immudb's own, committed by immudb's store with the same entries in key order
(`tests/vectors/keyorder.json`, `sql2_keyorder.json`): every entry's key,
metadata and value, and every transaction's Alh, so timestamps, Eh,
BlRoot and the PrevAlh chain match too.

```
$ make sql
script 1 (transactions.json, 14 txs): identical to immudb
script 2 (sql2.json, 21 txs): identical to immudb
test_sql: 195 checks, 0 failures
```

Covered by the two scripts: single and two-column keys (INTEGER/VARCHAR in
both orders), NOT NULL and maximum lengths in the catalog, BLOB, FLOAT,
NULLs and an empty BLOB, updates, deletes, ALTER ADD/RENAME/DROP COLUMN,
DROP TABLE and re-create under the same name (new table id), and DDL with
DML in one transaction. Rows of the composite-key tables are then proved
with `immu_verifiable_sql_get(table, pk..., since)` and accepted by the C
verifier with exact expected rows, including a value that still carries a
dropped column. immudb's client verification of single-key rows was
already checked against the real `VerifyRow` logic in Phase 1
(`make proofs`).

## Behaviour tests

- `make enable` (`tests/test_enable.c`, 106 checks): every rejection reason
  reported at once (no key, REAL/BLOB keys, ANY, generated columns, TEXT
  keys without `max_len`, key over 1,024 bytes, bad options, NOCASE key,
  names, reserved names, views, internal tables), foreign-key rules,
  non-STRICT tables with type checks at write time, idempotent enable,
  inline backfill, chunked backfill of 2,500 rows with an update and a
  delete during the window, append-only, disable and re-enable (new table
  id, backfill of all rows), rejected ALTERs rolled back, every call atomic
  inside the caller's transaction, writes after a completed backfill, and
  a column renamed behind the ledger failing the next write.
- `make inspect` (`tests/test_inspect.c`, 267 checks): `immu_history` for
  rows across insert, update, ADD/RENAME/DROP COLUMN and delete, composite
  keys, backfilled rows; `immu_audit` empty on a clean ledger and, for
  every tamper case of the plan's threat model, exactly the expected named
  checks (`hvalue`, `eh`, `alh`, `chain`, `tree`, `state`, `catalog`,
  `schema`, `trigger`, `row_mismatch`, `row_missing_entry`,
  `entry_without_row`, `backfill_pending`, ...). Cutting off only the last
  unfinalized transaction together with its rows is not detectable locally,
  as the threat model says; a test asserts that.
- `make ledger` and `make ledger-smallcache` (3,049 / 3,031 checks): the
  Phase 1 write-path tests with key-only triggers, plus attached ledgered
  databases (F1).

`make test` runs all of it plus Phase 0 and Phase 1: exit 0 in 62 s.

## Bugs found and fixed in Phase 2

| Bug | Found by | Effect | Fix |
| --- | --- | --- | --- |
| Writes to a ledgered table in an attached database landed in the main file's ledger (F1) | Phase 5 decision agent | Silent wrong ledger | `main.`-qualified SQL; `immu_record` reads the row from `main` |
| `stmt_put` finalized uncached statements by calling itself | Hang in the exit test | Infinite loop once the statement cache filled | `sqlite3_finalize`; cache size `IMMU_STMT_CACHE`; tests with a 2-entry cache |
| Dynamic SQL went through the address-keyed statement cache | Collation test | A reused address returned an unrelated statement; a NOCASE key was accepted | `query_int_dyn`; literal-only rule documented |
| The last `immu_backfill` committed an empty immudb transaction | Phase 2 benchmark agent | Every later write failed | Chunk size read without starting a transaction |
| A column renamed behind the ledger was recorded as a string literal | Inspection agent | False data recorded instead of an error | Alias-qualified column references |

Each fix has a regression test, and each was verified to fail on the old code.

## Benchmark

See `docs/bench-results.md`, section "Phase 2".

## Not covered

Types beyond the four (out of v1), BLOB keys, a live immudb replica
following an immu-sqlite file (Phase 3), immudb's real client against
composite-key proofs from immu-sqlite (the C verifier and byte-identical
transactions cover it indirectly), concurrency.
