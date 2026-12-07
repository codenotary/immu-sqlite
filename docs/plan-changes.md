<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Proposed changes to `docs/plan.md`

Proposals; each item needs the owner's decision. Items marked applied are
in `docs/plan.md`. Evidence is in `docs/phase0-results.md` and `tests/vectors/`.

## From Gates F and A (2026-11-15)

### 1. Deletes must record the full last row (affects the write path and triggers)

**Status: applied to `docs/plan.md` on 2026-11-15.**

**Plan:** delete = "an entry under the same key whose metadata carries
immudb's deleted attribute"; trigger `immu_record(1, 3, 1, OLD.id)`.

**immudb:** md `00` and the value is the row's full last encoded value
(vectors tx 7 and tx 14). A delete entry built from the key alone cannot
match what immudb writes.

**Proposal:** the delete trigger passes every `OLD` column, like the update
trigger: `immu_record(1, 3, 1, OLD.id, OLD.id, OLD.customer, OLD.total)`, and
the row-encoding table states "Delete: same key, md = deleted attribute,
value = the row's last encoded value". This also affects the "wide tables"
argument limit for deletes.

### 2. Genesis `PrevAlh` is `sha256("")`

**Status: applied to `docs/plan.md` on 2026-11-15.**

**Plan:** silent; `_immu_tx.prev_alh` would naturally be zero for tx 1.

**immudb:** `PrevAlh` of tx 1 is SHA-256 of the empty string; `BlRoot` of tx 1
is 32 zero bytes. A replica rejects anything else.

**Proposal:** add a row to the hashing table: "`PrevAlh` of transaction 1:
SHA-256 of the empty input; `BlRoot` of transaction 1: 32 zero bytes".

### 3. `immu_enable()` also writes the primary-key `CTL.INDEX`, in immudb's order

**Status: applied to `docs/plan.md` on 2026-11-15.**

**Immudb:** `CREATE TABLE` writes `CTL.INDEX` (index 0, unique, pk column
ids), then one `CTL.COLUMN` per column, then `CTL.TABLE`. Column flag bit 0
means NOT NULL; the pk column is not flagged; `maxLen` is 8 for INTEGER and
FLOAT. This set and order is proven to work with a replica (Gate A).

**Proposal:** state the three catalog entry kinds and their order in
"Generated triggers and write path", and point at `tests/vectors/README.md`
for byte layouts.

### 4. `VerifiableSQLEntry.sqlEntry.key` carries the `M.` key

**Status: applied to `docs/plan.md` on 2026-11-15.**

**immudb:** the `key` field holds the mapped primary-index key
(`02 'M.' tableID 0 pk pk`), not the hashed `R.` key; clients rebuild the `R.`
key. To look like immudb, `immu_verifiable_sql_get` must emit the `M.` key
there. The plan's verifier step 4 already rebuilds the key; it should say
"rebuild the `R.` key and hash that; ignore `sqlEntry.key`".

### 5. Transport for level 3 is a chunked gRPC stream with a session

**immudb:** `ReplicateTx` is a client-streaming gRPC call carrying the export
bytes in `pkg/stream` framing (8-byte length prefix in the first chunk), with
options in gRPC metadata, inside an authenticated session on a database
created with `replica=true`.

**Proposal:** the Transport section and Phase 3 name this explicitly. The
shipper needs gRPC, HTTP/2 and protobuf; that does not fit the "no external
libraries" rule for `src/`, so the shipper should be a separate component
(for example a small Go program that reads `immu_export_tx()` output) rather
than part of the C extension. Owner's call.

### 6. Minor wording

- Row key: "each key value in immudb's sortable key encoding" → add the `0x80`
  non-NULL marker, INTEGER as `uint64(v XOR 2^63)`, VARCHAR[n] as bytes padded
  to n then length (4).
- Signatures: ECDSA P-256, ASN.1 DER `(r, s)`; public key as the 65-byte
  uncompressed point. immudb's are randomised (not RFC 6979).
- `BlTxID = tx_id - 1` is a valid special case; immudb in general uses the
  linked tree size, which can lag. No change needed.

## From Gate B (2026-11-15)

### 7. The `extra` field is not free: immudb uses it for request metadata

**Plan:** "immudb verifiers ignore the `extra` field and keep working"; the
root goes in behind a one-byte format tag.

**immudb:** replication, ordinary SQL, restart, promotion and client
verification all work with a raw 33-byte `extra` (Gate B pass). But immudb
treats `extra` as `schema.Metadata` (request metadata, key/value list), and
any SQL query selecting `_tx_metadata` fails with "invalid transaction
metadata: corrupted metadata" on those transactions.

**Proposal (owner's choice):**

- (a) Write the root as one `schema.Metadata` entry, e.g. key `immu.idx`,
  value the tagged root, preferably hex-encoded (about 76 bytes, under the
  256-byte limit). Exploratory run `-gate bmeta` (raw value, 43 bytes) passes
  all seven steps and `_tx_metadata` returns `{"immu.idx": ...}`. Not yet
  pinned by an immudb-generated vector.
- (b) Keep the raw root and document that `_tx_metadata` is unusable on the
  replica.
- (c) Use the plan's fallback (reserved-key entry). Untested.

Also open: how the root coexists with an immudb server configured to write
its own request metadata into `extra` after promotion.

## From Gate C (2026-11-15)

### 8. Check `synchronous` on the writing connection too

**Status: applied to `docs/plan.md` on 2026-11-15.**

**Plan:** publication functions fail unless `PRAGMA synchronous` is `FULL` or
`EXTRA`.

**Observed:** the check runs on the publishing connection. A commit made by
another connection with `synchronous = OFF` (no fsync) is published by a
`FULL` connection (Gate C probe, both journal modes). After a power loss that
commit can disappear although it was published, which the rule was meant to
prevent.

**Proposal:** `immu_record()` also refuses ledgered writes unless the writing
connection's `synchronous` is `FULL` or `EXTRA` (the extension already sets
`recursive_triggers` on load and checks it on every call; `synchronous` can be
handled the same way). Connections that write to ledgered tables without the
extension already fail closed.

### 9. Wording: failed statements also remove the transaction row

`ROLLBACK TO` is not the only way the current `_immu_tx` row disappears
without a rollback hook: a statement that fails inside `BEGIN` is undone by
its statement journal, including a row it created (Gate C, C4). The plan's
per-call existence check already covers it; the table "Rollback, savepoints
and crashes" should list it.

## From Gate D (2026-11-15)

### 10. Hook re-registration silently disables host hooks

**Status: superseded by item 11 (owner's choice, 2026-11-15).**

**Plan:** `immu_record()` re-registers its hooks on every call and poisons
the connection if another hook was installed; hosts use
`immu_chain_commit_hook()`.

**Observed (Gate D, D3):** detection works, but re-registration puts our hook
back, so a host that called `sqlite3_commit_hook` directly loses its hook
after the next ledgered write, with no error, and one transaction's ledgered
writes fail each time. Libraries that install hooks themselves cannot be
told to use `immu_chain_commit_hook()`.

**Proposal:** if the hook mechanism stays, the plan states both effects and
`immu_enable()` documents that the connection's commit and rollback hooks
belong to the extension. Only the commit hook needs checking: a displaced
rollback hook is caught by the per-call row-existence check (Gate C, Gate D
D9).

### 11. Alternative: detect boundaries with the data version, without hooks

**Status: applied to `docs/plan.md` on 2026-11-15 (owner's choice). Attached databases are rejected by `immu_enable()` in the first version.**

**Observed (Gate D):** a variant that stores the main database's
`SQLITE_FCNTL_DATA_VERSION` with the transaction row, and starts a new
transaction when the value differs, passes every Gate D case (83 checks,
0 failures), including `SQLITE_BUSY` on `COMMIT`, 14 commit-time fault points (12 reached),
cache spill with `ROLLBACK TO`, and interleaved writers. It installs no
hooks, so host hooks keep working and nothing is poisoned. The value changes
only when a commit becomes final (`sqlite3PagerCommitPhaseTwo`) or the page
cache is reset, never inside one open write transaction.

**Proposal (owner's choice):** replace the hook mechanism with the data
version check, keeping the per-call row-existence check, and drop
`immu_chain_commit_hook()`. Open points: the counter is per pager and 32
bits, and ledgered tables in attached databases would need their own
schema's counter.

## From Gate E (2026-11-15)

### 12. Foreign-key actions fire child triggers: cascades look recordable

**Plan:** `CASCADE`, `SET NULL` and `SET DEFAULT` actions that change a
ledgered table are rejected; whether cascades can be recorded is an open
question.

**Observed (Gate E, E2):** all six actions fire the child's triggers, with
`recursive_triggers` off and on, inside the parent's statement and so inside
the same SQLite transaction. An `append_only` child aborts the parent's
statement.

**Proposal (owner's choice):** keep rejecting them for the first version, but
record the evidence under the open question; or allow them when the FK column
is not part of the child's primary key, `PRAGMA foreign_keys` is on, and the
child is `versioned`, after a Phase 1 test with the real `immu_record()`.

### 13. List SQLite's own DROP COLUMN restrictions

**Plan:** `DROP COLUMN`: "Not a key column, and whatever else SQLite requires".

**Observed (Gate E, E3):** SQLite 3.54.1 refuses to drop the primary key,
`UNIQUE` columns, and indexed columns (also columns used in foreign keys,
CHECK constraints, generated columns, partial indexes, views and triggers,
per SQLite's documentation; triggers confirmed here). Proposal: list these in
the plan's migration table, and note that `immu_alter()` must drop the
generated triggers first (confirmed).

## From the Phase 1 benchmark (2026-11-15)

### 14. Key `_immu_entries` by `(tx_id, key)`, not `(tx_id, idx)`

**Status: implemented in `src/immu.c`; applied to `docs/plan.md` on
2026-11-15.**

**Plan:** `PRIMARY KEY (tx_id, idx), UNIQUE (tx_id, key)`; finalizing
renumbers entries into key order.

**Observed (benchmark, `docs/bench-results.md`):** renumbering a primary-key
column of a `WITHOUT ROWID` table deletes and reinserts every entry, twice
(once to negative values to avoid collisions). About a quarter of the CPU
time on 100-row transactions, and it pushed the statement journal into a
temp file.

**Proposal:** `PRIMARY KEY (tx_id, key)` with `idx` a plain column: the
insertion position until the transaction is finalized, then the position in
key order, set by one `UPDATE ... FROM (... row_number() OVER (ORDER BY key))`
that touches only entries whose position changes. Uniqueness of `idx` within
a transaction is no longer enforced by the schema; `immu_audit` should check
it. Entries of one transaction are now stored in key order, which is the
order hashing, proofs and export read them in.

### 15. Implementation notes the plan should state

**Status: applied to `docs/plan.md` on 2026-11-15 ("Implementation
constraints").**

- `immu_record()` caches its prepared statements per connection. They are
  owned by an internal eponymous virtual table, `_immu_stmt_cache`, because
  SQLite disconnects virtual tables before `sqlite3_close()` checks for
  unfinalized statements; this is how FTS5 and R*Tree keep statements. Tested:
  `sqlite3_close()` returns `SQLITE_OK` in every test, including inside an
  open write transaction. Builds with `SQLITE_OMIT_VIRTUALTABLE` fall back
  to preparing on every call.
- With `prepare_v2`/`v3`, a query that filters on a bound parameter and has
  an `ORDER BY` was re-prepared on every bind on SQLite 3.54.1, and cached
  `PRAGMA` statements always are. The extension writes such filters as
  `CAST(?1 AS INTEGER)` and reads pragmas through `pragma_synchronous('main')`
  and `pragma_recursive_triggers`. A test fails if any cached statement is
  re-prepared more than once in 50 writes.
- Needs SQLite 3.44 or later (`sqlite3_set_clientdata`); `UPDATE ... FROM`
  and window functions are older.

### 16. Catalog version and hardware SHA-256

**Status: implemented in `src/immu.c` and `src/immu_verify.c`; applied to
`docs/plan.md` on 2026-11-15.**

**Catalog version.** `immu_record()` caches table and column definitions and
the limits per connection. `_immu_meta` gains a `catalog_version` row, and
triggers set it to a new `random()` value on every insert or update of
`_immu_tables`, `_immu_columns` and the limit rows. Each call reads it in the
same statement as the pragma and frozen checks and reloads the cache when it
differs. The protection trigger on `_immu_meta` therefore also permits
updating `catalog_version` (a change to the plan's exception list).

Why random and not a counter: a connection can fill its cache inside a
transaction that is rolled back, after which another connection commits a
different change. A counter would then reach the same value again and the
stale cache would look current. A test reproduces exactly that: with a
counter, the connection encodes a committed `INTEGER` column with the
rolled-back `VARCHAR` definition and fails; with `random()` it passes.

Proposed plan text: add `catalog_version` to the `_immu_meta` comment, add it
to the exception list ("Setting and clearing the frozen flag; replacing
`catalog_version`"), and describe the cache under "Implementation
constraints".

**SHA-256 instructions.** When the compiler targets ARMv8 with SHA-256
(`__ARM_FEATURE_SHA2`, all Apple M-series), the hash uses those
instructions; everything else uses the portable C, which can also be forced
with `-DIMMU_PORTABLE_SHA256`. `make unit` runs the known-answer and vector
tests against both. x86 SHA-NI is not implemented (no x86 machine to test
on). The dependency policy is unchanged: no library, the compiler's
`arm_neon.h` intrinsics only.

Effect (CPU per 100-row transaction, WAL, no-fullfsync, p50): 0.68 ms before
items 16, 0.63 ms with the catalog cache, 0.54 ms with SHA-256 instructions.

## Phase 2 (2026-11-15): decided by agents under the owner's delegation, implemented and tested

The owner asked on 2026-11-15 that open decisions be settled by agents
(`docs/decisions/`) and implemented. Each item below is implemented in
`src/immu.c` and covered by tests. **Status: all applied to `docs/plan.md`
on 2026-11-15** (Phase 2 completion).

### 17. `immu_record(table_id, op, pk...)` reads the row itself (P1, phase5.md §4)

Triggers pass only the primary key. `immu_record` reads the row from
`main.<table>` with a cached per-table statement, so a call can only record
the table's true current state; it is `SQLITE_INNOCUOUS` (works with
`trusted_schema = OFF`, so decision phase2.md 8.6 is no longer needed) and
the function-argument limit no longer bounds table width (no chunked
variant). Deletes use a `BEFORE DELETE` trigger so the row is read while it
exists; the deletion entry's value is the row's last state, as immudb
writes it. Evidence: `make ledger`, `make sql` (byte-identical to immudb).

### 18. Internal SQL qualified with `main.` (P2); ledgered tables live in `main`

Fixes F1 (phase5.md): a write to a ledgered table in an attached database
landed in the main file's ledger. Now it fails loudly ("row not found in the
main database", or "must run inside a write transaction"); regression test
in `make ledger`.

### 19. `immu_enable` details (phase2.md §1, §8)

JSON options (`max_len`, `backfill`, `column_types`), table ids
`max + 1` and never reused, catalog entries exactly as immudb's `CREATE
TABLE` (no NOT NULL flag on key columns, no AUTO_INCREMENT, no default
flag, lower-cased names), immudb identifier rules, key collation BINARY,
key length `11 + 2·Σenc ≤ max_key_len`, at most 8 key columns, all
rejection reasons in one message, idempotent with the same settings.
Non-STRICT tables are accepted when every column maps by SQLite's affinity
rules or `column_types`; values are type-checked on every ledgered write.

### 20. Backfill beyond one transaction (phase2.md §1.4)

Inline backfill by default; if the rows do not fit in one immudb
transaction the call fails with the fix in the message. With
`{"backfill":"chunked"}` the table is enabled without rows and
`immu_backfill(table)` records one transaction's worth per call (each call
its own SQLite transaction, so the contract holds), skipping rows a trigger
already recorded. `_immu_tables.backfill_after` holds the cursor (encoded
key; may only move forward or end).

### 21. `immu_disable` drops the table on the immudb side (phase2.md §3)

It deletes the table's catalog entries exactly like immudb's `DROP TABLE`
and stops recording; entries stay; re-enabling the same name gets a new
table id. `_immu_tables` gains `disabled_tx`; the name is unique among
active tables only. Resolves the open question "Disabling a table".

### 22. `immu_alter` by schema diff (phase2.md §2, proposal 13)

Takes the full `ALTER TABLE` text, runs it in a savepoint and decides from
the schema before and after; ADD COLUMN (nullable, no default, mapped
type), RENAME COLUMN, DROP COLUMN (not a key column); anything else is
rolled back. Triggers name only key columns (item 17), so they need no
rebuild. Catalog entries as immudb writes them (vectors sql2.json txs
12–14).

### 23. Foreign-key actions allowed (phase2.md §4, proposal 12)

Allowed, except an action on an append-only child and an `ON UPDATE`
action on a key column of the child, which `immu_enable` rejects. Resolves
the open question "Foreign-key actions".

### 24. Multi-column primary keys in v1 (phase2.md §8.1)

Pinned by immudb vectors (`tests/vectors/sql2.json`); also in
`immu_verifiable_sql_get(table, pk..., prove_since_tx)` and
`immu_latest_claim(table, pk...)`. BLOB keys stay rejected.

### 25. `immu_history` long format, full `immu_audit` (phase2.md §6)

Fixed-shape table-valued functions (history: `tx_id, ts, deleted, col_id,
col_name, value`); audit always recomputes everything.

## Phases 3 and 4 (2026-11-15): decided by agents, implemented and tested

Decisions: `docs/decisions/phase3-4.md`. **Status: all applied to
`docs/plan.md` on 2026-11-15.**

### 26. The shipper is `immu-ship`, a Go sidecar without immudb code

Hand-encoded immudb wire messages over a raw gRPC codec (no codegen, no
`github.com/codenotary` import, checked by a test); reads the file through
the extension via cgo; sequential `replicateTx` with integrity checks, then
an in-flight window once the Phase 3 benchmark showed lag (the decision's
own rule). Conformance: messages byte-equal to immudb's marshal both ways.

### 27. Transport functions in the extension

`immu_export_tx` (byte-identical to immudb's export), `immu_head` (also
while frozen), `immu_tx_alh`, `immu_record_state`, `immu_freeze`,
`immu_unfreeze` (exact head only). `_immu_meta` gains `frozen_reason`,
`frozen_at` (protection exceptions extended).

### 28. Freeze also stops publication

After a fork or a rolled-back file, the file's states would spread a
conflicting history; reads, `immu_history` and `immu_audit` keep working.
Freeze decisions come only from comparing heads, never from error texts.

### 29. Recovery after divergence in v1 is operator-driven

Restore a newer copy, or set the replica aside and replay from tx 1;
re-import stays an open question.

### 30. Current-value index as specified in phase3-4.md §5–7

Compact SMT maintained in the write path (not at finalizing), root as the
`immu.idx` request-metadata entry in `extra`, opt-in via `immu_init` option
or `immu_index_enable()`, no disable in v1, one `immu_verifiable_latest` /
`immu_verify_latest` API with proven vs claimed answers; the separate
`immu_index_proof` is dropped. Pinned by two implementations
(`src/immu_index.c`, `spike/vectors/smt`) and immudb-committed headers
(`tests/vectors/index_extra.json`); gate idx shows a real replica accepts
and serves it.

## Phase 5 packaging (2026-11-15)

Decisions: `docs/decisions/phase5.md` (P1, P2 and the 8-column key limit of
P7 are already applied as items 17–19). Evidence: `docs/phase5-results.md`.
**Status: items 31 and 32 applied to `docs/plan.md` on 2026-11-16 (owner).**

### 31. The deliverables are the generated amalgamation and verifier (P8)

**Plan / CLAUDE.md:** "Final deliverables are `src/immu.c`, `src/immu.h`,
`src/immu_verify.c`, `src/immu_verify.h`"; the plan's decision table promises
"one `immu.c` + `immu.h`".

**Now:** `src/` is five C files plus `vendor/micro-ecc` (`immu.c` includes
`immu_index.c` and `immu_inspect.c`, and `immu_verify.c` includes
`vendor/micro-ecc/uECC.c`). `make amalgamation` generates `build/dist/immu.c`
and `immu.h` (extension, verifier, micro-ecc; 508,561 bytes) and the
standalone `build/dist/immu_verify.c` and `immu_verify.h` (230,853 bytes).
`make test-dist` runs the extension and verifier suites and immudb's verifier
against the generated files, and they pass. `make wrappers` runs W1–W7 from
them, and all pass.

**Proposal:** the release deliverables are the four generated files (plus
the loadable library built from them). `src/` is the development form, and
the generated files are never edited by hand. Update CLAUDE.md's
"Final deliverables" line accordingly (owner's file).

### 32. Phase 5 exit test made concrete

**Plan:** "exit test: runs unchanged under the main SQLite wrappers".

**Proposal:** the exit test is `make wrappers`:
- the same SQL files run unchanged in W1–W7 (C static on the pinned and on
  Apple's system SQLite, Python `sqlite3`, `node:sqlite`, Bun, rusqlite, and
  the sqlite3 CLI);
- in each, the state and three proofs verify with the C verifier,
  `immu_audit` is empty, and the entries are identical across wrappers;
- the four negative cases N1–N4 fail clearly.

It passes offline today (13 pass, 1 expected failure, 0 skips). Still to
add when downloads are approved: better-sqlite3, mattn/go-sqlite3, xerial
sqlite-jdbc and Microsoft.Data.Sqlite. Apple deployment targets below 26 stay
an expected failure until P3 (W2b).

## Phase 4b (2026-11-15): index storage

### 33. `_immu_index` keyed by a chunked path; tree updates batched per call

**Plan / phase3-4.md §6:** `_immu_index (depth, path, hash, key_hash,
leaf_value)`, `PRIMARY KEY (depth, path)`, `path` = the first `depth` bits of
K; each change walks one row per level and writes one row per level.

**Now (`src/immu_index.c`, commit `06b7d22`):** same columns, `PRIMARY KEY
(path)`, and `path` = chunk g (1 byte) ‖ first 4·g bits of K (zero-padded
bytes) ‖ heap position of the node within its four levels (1 byte), with
g = 0 for depth 0, else (depth − 1) / 4. `depth` is kept and `immu_audit`
checks it against the decoded path (non-canonical or mismatched rows are
`index` findings). Changes are queued and applied in one depth-first pass
over the sorted keys: at once for a row change (same statement and
transaction as before), once per call for backfill and
`immu_index_enable`. Node writes are `INSERT OR IGNORE` / `UPDATE OR
IGNORE` with checked change counts, so they open no nested statement
journal. The tree itself (roots, hashes, proofs, `immu.idx`) is unchanged;
no migration (no released files).

**Evidence:** `make test` passes, with `tests/vectors/smt.json` and
`index_extra.json` unchanged; `make index` 12,374 checks (new: batched
flushes against the vectors, a dropped batch, chunked backfill with the
index on, depth/path tamper cases). `docs/bench-results.md`, "Phase 4b":
backfill with the index 16.5k → 30.2k rows/s (WAL durable; immudb 28.3k),
100-row batches 7.95 → 5.05 ms (WAL no-fullfsync), per changed row 67 →
38 µs (`test_index` bench). The §6 fallback (both child hashes per row) was
not needed. The per-row target of the brief (≤ 15–20 µs) is met for backfill
(14 µs), not for one change per statement (25–45 µs); the profile there
points at commit-side pages and SQLite's statement journal, not the tree
code. **Status: applied to `docs/plan.md` on 2026-11-16 (owner).**

## Phase 5, extension side (2026-11-15)

Evidence for all items: `docs/phase5-results.md`, "Extension changes";
decisions: `docs/decisions/phase5.md`, "Implementation notes", "Extension
side". **Status: items 34–39 applied to `docs/plan.md` on 2026-11-16
(owner); item 40 needs no change.**

### 34. SQLite floor 3.37, no `sqlite3_set_clientdata` (P3)

**Plan, "Implementation constraints":** "SQLite version. 3.44 or later:
per-connection state is kept with `sqlite3_set_clientdata`."

**Now:** the state is the user data of the extension's SQL functions and
modules (reference-counted); `immu_set_signer` and `immu_set_clock` reach it
through an internal `DIRECTONLY` function and `sqlite3_bind_pointer`.
Registration refuses SQLite older than 3.37.0, or one without the JSON
functions, with a message.

**Proposal:** "SQLite 3.37.0 or later (`STRICT`), with the JSON functions
(built in from 3.38). Per-connection state is the user data of the
extension's functions; no client data, so Apple's system SQLite works below
macOS/iOS 26." Evidence: W2b (macOS 15 deployment target) builds and passes
`make wrappers`; strict compile against SQLite 3.43.2 headers; API and SQL
feature scan against 3.38 additions. Not run on a real 3.37.

### 35. Registration sets `synchronous` (P6)

**Plan, "Publication", "Durable only":** the writing connection must use
`FULL` or `EXTRA`; nothing sets it.

**Proposal:** add "Registering the extension sets `PRAGMA main.synchronous =
FULL` on the connection unless it is `EXTRA` (explicitly, so a later switch
to WAL keeps it; not inside an open transaction or while the file is locked,
where the per-call check still applies)." `temp_store` is not changed
(measured; README notes the option).

### 36. Function flags (§3)

**Plan, "SQL API":** no flags except that `immu_record` is
`SQLITE_INNOCUOUS`.

**Proposal:** add "Admin and publication functions and `immu_check` are
`SQLITE_DIRECTONLY`: a trigger or view (of a possibly hostile file) cannot
call them. Pure functions are `SQLITE_INNOCUOUS | SQLITE_DETERMINISTIC`."
SQLite does not apply `DIRECTONLY` to TEMP triggers and views (they are the
connection's own).

### 37. `immu_init` is idempotent

**Plan, "SQL API":** `immu_init(db_name [, options])` returns 1.

**Proposal:** returns 1 when it creates the ledger, 0 when the file already
has one with the same name; another name, or an `index` option that differs
from the file, fails with the fix. (`immu_enable` was already idempotent.)

### 38. New SQL functions

**Plan, "SQL API":** has none of these.

**Proposal:** add to the table:

| Function | Kind | Returns | Purpose |
| --- | --- | --- | --- |
| `immu_check` (table-valued) | Read | `check, status, table_name, detail, fix` | Problems that keep the connection or file from working (settings, structure, frozen, backfill, signer, attached ledgers, risky host triggers), each with a fix; no rows = ready |
| `immu_version()` | Pure | JSON | `{"version", "format", "sqlite", "sha256", "form"}`; `IMMU_VERSION` (semver) in `immu.h` |
| `immu_state('unsigned')` | Publication | `ImmutableState` | The state without a signature, also with a pinned key, as input for the next two |
| `immu_state_digest(state [, 'payload'])` | Pure | BLOB | The 32 bytes immudb signs, or the bytes before hashing |
| `immu_attach_signature(state, signature, public_key)` | Publication | `ImmutableState` | Attach a signature made by the host's own library, after checking it (this file's state, valid signature, pinned key) |
| `immu_verify_error()` | Pure | text | Reason of the last failed verification in the process |

and for the three `immu_verify_*` rows: "`expect` is a JSON object
(`db`, `public_key`, `db_id`, `table_id`, `key`, `row`, `deleted`, `tx`); the
trusted and new states are `ImmutableState` blobs; `immu_verify_tx` takes the
transaction id from `expect.tx`; `immu_verify_latest` returns JSON
(`status`, `strength`, `entry_tx`, `state`)." They now exist.

Also the sentence "Signing is configured from C, not SQL, so key material
never passes through statements or logs" becomes: "Signing is configured
from C (`immu_set_signer`), or done by the host with its own library through
`immu_state_digest` and `immu_attach_signature`; in both cases only the
digest, the signature and the public key pass through SQL."

### 39. Publication checks the structure (P5)

**Plan, "REPLACE conflicts" and "Schema changes":** `DROP TABLE`, dropped
or edited triggers and an `ALTER TABLE` that bypasses `immu_alter()` are
"left to `immu_audit`".

**Proposal:** add "Publication functions (except `immu_head`) refuse while
a ledgered table is missing, lacks one of its generated triggers, or has
columns other than its current `_immu_columns`; the message names the fix
(`immu_alter`, or `immu_disable` and `immu_enable` again). The check runs
when the schema cookie or catalog version changed." Edited trigger bodies
remain the audit's job.

### 40. Key-column limit and the 127-argument limit (P7)

**Plan, "Supported SQLite subset":** already says "Up to 8 columns".
Confirmed at the pinned commit: `MaxNumberOfColumnsInIndex = 8`
(`embedded/sql/engine.go:136`), enforced by `CreateIndexStmt`
(`stmt.go:856`), which `CREATE TABLE` uses for the primary index; the
extension enforces it. No change proposed. The 127-argument portable limit
from phase5.md §4 is obsolete since plan-changes 17 (triggers pass only the
key, at most 10 arguments).

## Prove and verify speed-up (2026-11-15)

Evidence: `docs/bench-results.md`, "Prove and verify speed-up"; tests
`make p256` (`tests/test_p256.c`, `tests/vectors/ecdsa_p256.tsv`).
**Status: items 41 and 42 applied to `docs/plan.md` on 2026-11-16 (owner),
including the trailing `cache` field of `immu_expect`.**

### 41. ECDSA P-256 verification is the project's own code; micro-ecc signs only

**Plan, "Proof formats and verifier API", dependency policy:** "ECDSA P-256
verification is vendored from micro-ecc (BSD-2-Clause), amalgamated into
the verifier with its licence notice kept; only verification is used, on
public data, so constant-time behaviour is not required." And "Open
questions and build phases": "Also decided: ... micro-ecc for P-256
verification".

**Now:** verification is `src/immu_p256.c` (Apache-2.0, written for this
project, included by `src/immu_verify.c`, so the amalgamation inlines it):
Montgomery arithmetic (64-bit limbs with `unsigned __int128`, 32-bit limbs
in plain C99 otherwise), a generated comb table of G
(`src/immu_p256_table.h`, `tools/gen_p256_table.py`), wNAF for the key.
It is about 14× faster than micro-ecc (25.7 vs 360 µs per verification on
the M4 Max). micro-ecc stays vendored, unmodified, for `immu_ecdsa_make_key`
/ `immu_ecdsa_sign` (the test and in-process signer) and as the reference
the tests compare against; its notice stays in the amalgamation and in
`NOTICE`.

Acceptance is pinned against Go, not against micro-ecc:
`tests/vectors/ecdsa_p256.tsv` (4,154 vectors from Go's `crypto/ecdsa`)
must match `ecdsa.VerifyASN1` exactly. That found that micro-ecc rejected 30
valid signatures (keys G and −G, where its Shamir step adds equal or
opposite points); the new code accepts them, as Go does. Unchanged and
deliberate: strict DER. immudb's `signer.Verify` parses with
`encoding/asn1`, which ignores bytes after the SEQUENCE and extra elements
inside it (4 vectors); immu-sqlite rejects those, as it did before.

**New API (verifier):** `immu_verify_cache` (caller-owned, about 17 KB, no
allocation), `immu_verify_cache_init`, `immu_ecdsa_verify_cached`,
`immu_ecdsa_impl`, `immu_tree_root_path`, and a trailing `cache` pointer in
`immu_expect` (NULL = none; every caller in the repository zero-fills the
struct). The cache holds the pinned key's comb table and a memo of the last
8 (digest, signature) pairs that verified under it. The verifier contract
is unchanged: the cache only changes how fast a signature is checked, never
the answer. The SQL verify functions keep one cache per connection.

**Proposal:** replace the dependency-policy sentence with: "ECDSA P-256
verification is the project's own code (`src/immu_p256.c`); only
verification runs on public data, so constant-time behaviour is not
required. Acceptance equals Go's `crypto/ecdsa.VerifyASN1`, pinned by
`tests/vectors/ecdsa_p256.tsv`; DER is strict (immudb's own parser also
accepts trailing bytes, which immu-sqlite rejects). micro-ecc (BSD-2-Clause,
vendored, notice kept) remains for the in-process test signer and as the
tests' reference." And in "Open questions": "micro-ecc for P-256
verification" becomes "own P-256 verification (micro-ecc for the test
signer)".

### 42. Publication reads one snapshot

**Plan, "Data model":** publication covers committed transactions only. It
does not say that one proof is built from one snapshot.

**Now:** `immu_verifiable_sql_get`, `immu_verifiable_tx` and
`immu_verifiable_latest` hold one read transaction for the whole call.
Before, in autocommit mode, every inner statement opened its own (the
calling `SELECT` reads no table), so a commit by another connection could
fall between two reads of one proof and produce an inconsistent answer
(found while profiling; not observed in a test).

**Proposal:** add to "Publication": "Each publication call reads one
snapshot of the file."

## Phase 6 proposal (2026-11-16)

**Status: proposed, awaiting the owner. Nothing has run.**

### 43. Phase 6: release readiness and sustained-load proof

**Plan, "Open questions and build phases":** the phase table ends at
Phase 5. No phase asks for evidence that v1 holds up under sustained load
or in real applications. Several items are listed as "Not covered" in
`docs/phase5-results.md` and have no phase that closes them: Linux and
Windows, the downloaded wrappers, pools, signing from wrappers, leaks, real
SQLite 3.37–3.42, and `make test` on a clean checkout.

**Proposal:** add a row to the phase table:

| Phase | Content | Exit test |
| --- | --- | --- |
| 6. Release | Release checklist R1–R7 (`docs/phase6-release.md`): platforms, SQLite versions and wrappers, fuzzing, crash and power-loss consistency, tamper suite over the threat model, immudb compatibility at scale, security review, release hygiene. Sustained load and real projects S1–S4 (`docs/phase6-soak.md`): 24-hour and 7-day soak with an independent oracle, crashes and a live replica; three real applications ported | Every R- and S-item passes, or the owner accepts it by name as a known limitation; then 1.0.0-rc1 |

Owner decisions this needs, before it can start: the CI provider (R1.2,
R1.3), downloads (R2.1–R2.3, the S3 applications), which three
applications to port, a dedicated host for the 7-day run or approval to use
the development Mac, and the pass thresholds in `docs/phase6-soak.md` §5.

## Write performance under concurrent writers (2026-11-16)

**Status: partly applied on 2026-11-16 (44 step 2, 45 steps 1 and 3; see
each item). The other steps await the owner.**

Both items come from the Phase 6 pilot (`docs/bench-results.md`, "Phase 6
pilot", 4 writers, `oltp` profile, durable commits) and from the profiles of
Phase 4b (`docs/bench-results.md`, "Where the remaining time goes"). Neither
changes what can be verified, the byte formats, or the contract.

### 44. P6-2: find and remove the p99 commit tail under concurrent writers

**Plan, "Write overhead" (end of "Open questions"):** measured for one
client only; "Publication, proofs and concurrency are not measured yet".
`docs/phase6-soak.md` §5 bounds p99 only relative to hour 2 (drift), not
absolutely.

**Measured (Phase 6 pilot, issue P6-2 in `docs/phase6-results.md`):**

| Configuration, fullfsync on | Committed tx in 60 s | Insert p50 | Insert p99 |
| --- | ---: | ---: | ---: |
| Plain SQLite | 13,256 / 13,081 | 4.3 ms | 7.5–9.7 ms |
| immu-sqlite, index off | 11,012 / 11,029 | 4.4–5.0 ms | 300–458 ms |
| immu-sqlite, index on | 5,904 / 5,613 | 17.5 ms | 631–880 ms |

The medians are close to plain SQLite's; the tail is about 50–100× worse.

**What is known, and what is not:**
- The cause is **not diagnosed**.
- Hypothesis: WAL auto-checkpoints. SQLite runs the auto-checkpoint inside
  the commit that crosses `wal_autocheckpoint` (default 1,000 pages). With
  `checkpoint_fullfsync` that commit waits for the checkpoint's full
  flushes, and the other writers wait for its lock.
  - immu-sqlite writes about 6× the bytes per row (265 B against 43 B, pilot
    pass 1), so this happens about 6× as often.
  - The index-on profile of Phase 4b supports it: `sqlite3WalCheckpoint`
    rose from 6% to 30% of the run, because each transaction dirties about
    five more pages.
- Nothing has yet ruled out other causes, such as busy-handler back-off
  between writers, or statement journals spilling to temp files (see 45).

**Proposal:**
1. **Diagnose first, with the pilot as it stands.** Run each of these for
   both immu-sqlite and plain SQLite, so the difference is attributed, not
   guessed:
   - `wal_autocheckpoint` raised to 10,000 pages;
   - auto-checkpoint off, with a separate connection that runs
     `PRAGMA wal_checkpoint(PASSIVE)` on a timer;
   - the slowest 1% of commits sampled with `sample` or dtrace, to see where
     they wait (checkpoint, busy handler, journal spill, fsync).
2. **If checkpoints are the cause, take them off the commit path.** Add to
   the plan's operating notes: "Under concurrent writers, run checkpoints
   from a separate connection (`wal_autocheckpoint = 0` on the writers,
   periodic `PASSIVE` checkpoints, a `TRUNCATE` when idle), and bound the
   WAL size."
   - The extension starts no threads and changes no pragmas beyond 35, so
     this stays the application's choice. The bindings could offer a helper.
   - Durability is unchanged: every commit still syncs the WAL with
     `synchronous = FULL`. Checkpointing only copies committed pages into the
     main file, so publication and proofs are unaffected.
   - Risk: long-lived readers can stop a passive checkpoint and let the WAL
     grow. The note needs a size bound and a fallback (`RESTART` above the
     bound).
3. **Shrink what each commit writes.** Fewer bytes per row means fewer
   checkpoints whatever the cause; item 45 removes the largest share.
4. **Add an absolute p99 bound to `docs/phase6-soak.md` §5** for single-row
   inserts at the S1 rate, for example "p99 ≤ 10× plain SQLite's p99 under
   the same profile". The value is the owner's decision. Without it, the
   7-day soak passes with the tail as it is now.

**Diagnosis result (2026-11-16, step 1 done; evidence in
`docs/bench-results.md`, "Phase 6: P6-2 diagnosis"):**
- The tail is lock wait, not commit time: no commit took more than 60 ms,
  and every slow transaction waited in `BEGIN IMMEDIATE`.
- With `wal_autocheckpoint = 0` on the writers and a separate passive
  checkpointer every second, immu-sqlite's p99 is 7 ms (index on) and
  9 ms (index off), against 6 ms for plain SQLite. Before, it was 527 ms
  and 1,285 ms.
- Throughput with the index on rises from 0.47× to 0.73× plain SQLite,
  and to 0.79× with `temp_store = MEMORY` as well.

Step 2 is therefore supported by measurement. Steps 3 and 4 stand as
proposed.

**Owner, 2026-11-16: step 2 accepted as the operating note for the Phase 6
soak** (`docs/phase6-soak.md` §11). The plan text, a bindings helper and
steps 3 and 4 are not decided yet.

**Status: step 2 applied to `docs/plan.md` ("Operating notes") and the
README on 2026-11-16; owner accepted `docs/operating-notes.md` with a WAL
bound of 64 MiB.** Steps 3 and 4 and a bindings helper remain open.

**Not affected:** formats, test vectors, the transaction contract, the
verifier.

### 45. Lower the current-value index's write cost

**Plan, "Current-value index" and plan-changes 30, 33:** the tree is
updated in the write path, in the same statement as the row, so the
committed file always holds the tree after its last transaction.
phase3-4 §6 budgeted a cost comparable to the ledger's own (~7 µs per
row); 33 set the target at 15–20 µs per changed row.

**Measured:**

| Measure | Index off | Index on |
| --- | ---: | ---: |
| 4 writers, durable, tx in 60 s (pilot) | 11,012 / 11,029 (0.83× plain) | 5,904 / 5,613 (0.44× plain) |
| 4 writers, durable, insert p50 (pilot) | 4.4–5.0 ms | 17.5 ms |
| 4 writers, no fullfsync, tx in 60 s (pilot) | 0.57× plain | 0.04–0.07× plain |
| CPU per changed row, one change per statement (Phase 4b) | – | +25–45 µs (target 15–20) |

**Where the time goes (profiled in Phase 4b, not estimated):**
- **Single-row transactions.** The tree update itself is about 13% of the
  time. The rest is on the commit side: each transaction dirties about five
  more pages (the chunks on the key's path), which the WAL writes and the
  checkpoint copies back. That is why this item also feeds 44.
- **Multi-row transactions.** With the index, a row statement journals
  about 10 pages (6–19) against 4 without it. The first statement above
  64 KiB moves the statement journal to a temp file for the rest of the
  transaction. A diagnostic run with `PRAGMA temp_store = MEMORY` took a
  100-row batch from 5.77 to 3.70 ms (one repetition, WAL, no fullfsync).

**Proposal**, cheapest first; each step is measured with the pilot and the
Phase 4b benchmarks before the next:
1. **Statement journals in memory with the index on.** Revisit 35
   ("`temp_store` is not changed"): either recommend `temp_store = MEMORY`
   in the plan for ledgers with the index, or have `immu_index_enable` and
   `immu_init(..., {"index": true})` report it in `immu_check` as a
   performance note.
   - It is a performance setting only, with no effect on what is written to
     the file. Owner's call, because 35 decided not to touch it.
2. **Fewer pages per change.** `_immu_index` is internal storage, not a wire
   format: the roots, proofs and `immu.idx` do not depend on how nodes are
   stored. The goal is fewer distinct pages per key path. Candidates:
   - Chunks of more than four levels, so a key path touches fewer chunk
     rows.
   - Only the nodes that changed in a statement written per chunk, instead
     of the whole chunk row.

   The test vectors (`smt.json`, `index_extra.json`) stay as they are and
   would show any change to the tree. `immu_audit`'s index checks need
   updating for the new layout. No migration is needed while nothing is
   released.
3. **State the trade-off in the plan.** Add to "Current-value index": "The
   index is needed only for `immu_verifiable_latest`, which immudb does not
   offer. Without it, a ledger proves inclusion and consistency as immudb
   does, at about 0.83× plain SQLite under 4 writers, against 0.44× with
   it." Applications can then choose with the numbers.
   - The pharmacy example uses the index for "Prove current".
4. **Not proposed: deferring the tree to finalize.** Updating the tree at
   the start of the next transaction instead of in each statement would
   remove most of the per-statement cost. phase3-4 §6 rejected it, because
   publication and proofs of the last transaction would have to compute the
   tree in memory. Even then, the first statement of each transaction
   would still spill its journal. It stays rejected unless 1–2 fall short.

**Not affected:** roots, proofs, `immu.idx` metadata and the verifier.
Steps 1 and 3 change no code in `src/`.

**Status: steps 1 and 3 applied to `docs/plan.md` ("Operating notes",
"Proving the current value") and the README on 2026-11-16, as
`docs/operating-notes.md` §4–5.** Step 1 is a recommendation to the
application; the extension still does not set `temp_store` (35 stands for
the extension). Step 2 remains open.

**Owner decisions:** whether 35 is revisited for `temp_store` (step 1);
whether the internal index layout may change again (step 2); the wording
of step 3.

## Monitoring (2026-11-16)

### 46. A read-only `immu_stats()` for the monitor's page-cache view

**Status: proposed, awaiting the owner. Nothing in `src/` has changed.**

**Context:** `monitor/` (immu-monitor and the in-app probe,
`bindings/node/monitor.mjs`) shows a live flow map of a database. The
probe sees statements, transactions and lock wait through the
connection's API, and the monitor reads the file. Neither can see the
connection's page cache: `node:sqlite` and Python's `sqlite3` do not
expose `sqlite3_db_status`.

**Proposal:** a pure, read-only SQL function `immu_stats()` returning one
JSON object with the calling connection's `sqlite3_db_status` counters
(`CACHE_HIT`, `CACHE_MISS`, `CACHE_WRITE`, `CACHE_SPILL`, `CACHE_USED`,
`LOOKASIDE_USED`, `STMT_USED`, `DEFERRED_FKS`), never reset (the probe takes
differences), and `sqlite3_status64` memory figures (`MEMORY_USED`,
`PAGECACHE_OVERFLOW`). The probe calls it once a second when present.
- `SQLITE_DIRECTONLY`, like the other admin functions; no write, no
  setting changed, no thread.
- Not part of the immudb formats, the contract or the verifier.

**Owner decision:** whether the extension may grow a function that serves
monitoring only.

## Overnight stress run (2026-11-17)

### 47. The WAL bound in the operating notes holds only under paced load

**Status: accepted by the owner on 2026-11-17 and applied to
`docs/operating-notes.md` (§2, §3), `docs/plan.md` ("Operating notes") and
the README ("Running under load"). Items 2 and 3 are applied as "not
measured". Nothing in `src/` has changed.**

**Evidence:** `docs/overnight-2026-11-16.md`: 57 stress jobs and 8 soak
jobs, all checks of the extension clean.

- **Paced writers:** the checkpointer of `docs/operating-notes.md` §2
  (PASSIVE every second, RESTART above 64 MiB) keeps the WAL in use at
  66–92 MiB, with checkpoint p99 at most 1.2 s. This held with 16 writers
  at 20 tx/s each.
- **Unpaced writers:**
  - The WAL in use reaches 0.45–1.3 GiB with 1–4 writers, and 5.7–8.7 GiB
    with 50-row transactions.
  - The C soak driver with 16 workers reaches 269 MiB.
  - Each RESTART waits out the checkpointer's 10 s busy timeout (checkpoint
    p99 10.7 s), and the WAL grows meanwhile.
- **Several writers:** they reach lock waits of 10.6 s (the busy timeout) and
  41–207 SQLITE_BUSY per 8 minutes, for 6 % more throughput than one writer
  (175 vs 165 tx/s). Plain SQLite shows the same waits.

**Proposal** (changes to `docs/operating-notes.md`):

1. §2: replace "its effect is not measured yet" with the measured result.
   The bound holds while writes leave the checkpointer time, and the
   saturated numbers show what happens when they do not.
2. §2: the checkpointer runs RESTART with a short busy timeout (100–250 ms)
   and retries on the next tick instead of waiting 10 s. *Not measured.*
3. §3: when the WAL in use exceeds 4× the bound, the single writer pauses
   its queue until a RESTART succeeds (back-pressure). *Not measured.*
4. §3: quote the one-writer numbers. Applications that keep several
   writers must retry SQLITE_BUSY.

Items 2 and 3 were measured on 2026-11-17 with the same `monitor/stress.mjs`
scenarios (w1-note, w4-note, w8-note-batch, long-reader). The table and
caveats are in `docs/phase6-results.md`.
- **Item 2 (RESTART at 250 ms):** the longest RESTART fell from 10.4–11.0 s
  to 0.3–0.7 s, at the same throughput or better. It does not bound the WAL
  on its own, and it leaves the 10.5 s multi-writer lock waits as they
  were, so those waits are writer contention, not checkpoints.
- **Item 3 (pause above 256 MiB):**
  - It holds the WAL in use at 280–300 MiB, and at 643 MiB with 50-row
    batches.
  - Cost: none with one writer and 3 % with 8. With a 20 s reader, 14 %:
    the writers wait for the reader.
- **Not applied:** the soak driver does not implement either policy.

## Vector memory on immu-sqlite (2026-11-17)

### 48. `immu_init` option to raise `max_value_len`

**Status: deferred by the owner on 2026-11-17. Vector memory uses float16
embeddings for now (up to 2,000 dims fit). Until this lands, the proposed
`immu_mem` extension refuses larger collections (3,072-dim models, float32 from
1,024 dims) at `mem_create`, without truncating. Take this up later. Nothing in
`src/` has changed.**

**Evidence:** `spike/lawliet/run-output.txt`.

- A STRICT table holding one float32 embedding per row is accepted up to
  1,000 dimensions.
- At 1,024 dimensions the write fails: "encoded row is 4189 bytes, over the
  limit of 4096". At 1,536 dimensions the row is 6,237 bytes.
- 1,024 dimensions and more covers bge-large, e5-large and OpenAI's 1,536 and
  3,072, which are the common embedding sizes.
- The limit is `IMMU_DEFAULT_MAX_VALUE_LEN`. `immu_init` writes it to
  `_immu_meta`, and the shadow-table rules do not allow changing it.
  `docs/decisions/phase2.md` §8.7 already recommended letting `immu_init`
  options raise it once a replica test at a larger value passes. An immudb
  server creates databases with 32 MiB by default
  (`pkg/server/db_options.go`).

**Proposal:**

1. `immu_init(name, '{"max_value_len": n}')`, allowed only when the ledger
   is created. Re-initialising with a different value fails with the fix,
   in the same way the `index` option does.
2. `n` is bounded above by an immudb server's default, 32 MiB.
3. The shipper keeps checking the replica's `maxValueLen >= max_value_len`
   (`docs/decisions/phase3-4.md`).
4. The plan's sentence "an encoded row is at most 4,096 bytes unless the
   server's maximum value length is raised" gains "and `immu_init` sets
   `max_value_len` to match".

**Gate before applying:**

- A replica test that replicates and verifies rows of 6 KB and 64 KB through
  `replicateTx`.
- A benchmark of the write path at those row sizes.

Neither has been run.

**Alternatives that need no change:** float16 or int8 embeddings, or
ledgering only `SHA-256(embedding)`. Both are described in the proposal,
§4.

## Performance research after the TPC-C-style benchmark (2026-11-18)

Evidence for all three items: `docs/proposals/performance-2026-11-18.md`.
Prototypes, drivers and raw results: `spike/perf-2026-11-18/`. The
benchmark itself: `docs/bench-results.md`, "TPC-C-style OLTP benchmark".
macOS only, on a shared machine; trust the counts and the interleaved
ratios, not the absolute times. Rechecked on 2026-11-19 against the raw
results and the prototype code; the proposal's "Recheck" section lists
what changed.

### 49. Operating notes: fair write admission, a fair checkpointer, fullfsync on macOS

**Status: accepted by the owner on 2026-11-19 and applied to
`docs/operating-notes.md` (§1–4), `docs/plan.md` ("Operating notes") and
the README ("Running under load"). Nothing in `src/` has changed. Still
open: whether the extension refuses ledgered writes on macOS when
`fullfsync` is off.**

**Plan, "Operating notes", and `docs/operating-notes.md` §1–3.** These say:
- retry `SQLITE_BUSY`, or use one writer;
- a checkpointer runs PASSIVE every second, plus RESTART with a short timeout;
- the writer pause bounds the WAL;
- group commit means merging writes into one transaction.

**Measured** (TPC-C, 4 warehouses, 4–16 workers, fullfsync on, two
interleaved repetitions):
- Retry on BUSY gives a maximum latency of 23–46 s in every engine.
  - A FIFO ticket lock gives 0.2–0.7 s at the same NOPM.
  - A single writer with a queue gives 0.6–1.1 s.
  - macOS `flock` is not fair: 3.7–4.2 s.
- RESTART gives up because it loses the write lock to writers: 33,810 of 33,844 polls found a writer. Readers are not the cause.
  - If the checkpointer takes the same ticket as the writers, every RESTART succeeds. The WAL in use stays at 95–135 MiB, against 0.8–2.7 GiB.
  - Cost: 3 % against the ticket lock alone.
- Fair admission moves the wait: in this closed loop the write p50 rises from 5 to 20 ms and p99 from 11 to 31 ms, while the maximum falls from 28–30 s to 0.5 s.
- `mmap_size`: +15 % with the index under fullfsync, +29–36 % with a cheaper flush.
- The extension checks `synchronous` but not `fullfsync`. Under macOS defaults, a FULL commit is `fsync()` only, which is not durable against power loss. The README warns about this; operating notes §1 does not.

**Proposal** (text only, no `src/` change):
1. §3: recommend fair admission, either one writer with a queue or a FIFO
   ticket lock. Retry on BUSY stays acceptable only for one writer. Name
   macOS `flock` as unfair.
2. §2: the checkpointer takes the same admission as writers. With that,
   RESTART (or TRUNCATE) above the bound succeeds. This replaces the writer
   pause as the WAL bound; the pause stays as the fallback for
   applications that cannot share admission.
3. §3: say that the lock must survive a crashed holder; the benchmark's
   spin lock does not.
4. §1: "On macOS, also set `PRAGMA fullfsync = ON` and
   `checkpoint_fullfsync = ON`; without them a FULL commit does not survive
   power loss."
5. §4: recommend `mmap_size` (for example 1–4 GiB) with the index.

**Not proposed:** `synchronous = NORMAL` (the extension refuses it) or barrier
fsync. Barrier fsync gives about 3× alone, but it loses the last acknowledged
commits on power loss, and that would fork a published history.

**Owner decisions:**
- the wording of these notes;
- whether the extension should also refuse ledgered writes on macOS when
  `fullfsync` is off (a `src/` change, like the `synchronous` check).

### 50. `_immu_index`: one row per chunk (plan-change 45, step 2)

**Plan, "Current-value index"; plan-change 45 step 2, still open.**

**Measured.** The index's cost is pages, not hashing:
- 5.3 `_immu_index` leaf pages are dirtied per changed key.
- Hashing is 0.3 % of the time; reading chunks is 30 % and the checkpoint 32 %.

The prototype (`spike/perf-2026-11-18/index/`, `-DIDX_CROW -DIDX_DERIVE`)
stores each chunk as one rowid row. It keeps only the leaves and the
chunk's bottom internal level, and recomputes the other hashes when the
chunk is read:

| | today | one row per chunk |
| --- | --- | --- |
| node statements per new-order | 542 | 95 |
| index WAL (6 levels per chunk) | | −44 % (−28 % with 4 levels) |
| NOPM (fullfsync off, 4 workers) | | 1.35–1.6× |
| delivery p50 | 16–17 ms | 10–12 ms |
| backfill | 62 s | 26 s |

Roots match after backfill and after 800 fixed-clock transactions.
`test_index`, rerun on 2026-11-19 for 4 and 6 levels: root and proof
checks fail only in the 100- and 255-bit deep-prefix vectors, because the
prototype keys chunks by a 52-bit rowid. The other failures (184 of 12,374
in all) are checks of the old layout: row counts and `immu_audit`.

Wider chunks with today's one-row-per-node layout made things worse: 4–21 %
more WAL. That candidate in 45 step 2 is withdrawn.

**Proposal:**
- Change the internal `_immu_index` layout to one row per chunk of 6
  levels, keyed by a blob, or by a rowid with a fallback for deep prefixes.
- Rewrite `immu_audit`'s node checks for the new layout.
- No migration is needed while nothing is released.
- Roots, proofs, `immu.idx`, the verifier and the vectors are unchanged.
  `smt.json` and `index_extra.json` are the gate.

**Gate:**
- `make test`, with all index vectors passing;
- `immu_audit` clean;
- the TPC-C matrix (`bench/tpcc/matrix.sh`) with the index, fullfsync on and off.

**Also measured, not proposed now:**
- Batching tree updates to just before COMMIT: −8–27 % CPU, with WAL bytes unchanged.
- It would need a new `SELECT immu_flush()` call before COMMIT, with commits vetoed while updates are queued, because SQLite gives an extension no point where it may still write just before commit. That is an API change; revisit only if 50 falls short.

**Owner decision:** whether the internal index layout may change again (as in
45, step 2).

**Status: accepted by the owner on 2026-11-19, with one condition added to
the gate: the matrix must show a gain with fullfsync on as well. Applied on
2026-11-19** to `src/` and to `docs/plan.md` ("Current-value index"). The
gate passed: +9–11 % NOPM with fullfsync on, +52 % with it off; evidence in
`docs/phase6-results.md` and `docs/bench-results.md` ("Plan-change 50").
Chunks are keyed by a rowid, with `_immu_index_deep` for prefixes longer
than 56 bits. A file with the old layout is refused when the index is on.

### 51. Ledger write path: less work per row and per commit

**Measured** (`spike/perf-2026-11-18/ledger/`, TPC-C, fullfsync off):

| Per transaction | plain | immu |
| --- | --- | --- |
| statements run | 25 | 177 |
| WAL frames | 12.9 | 37.5 |

- `_immu_entries_key` is 54 % of the extra WAL frames.
- The `idx` renumbering at finalize rewrites almost every entry and fires the
  guard trigger per entry.
- The settings check re-prepares PRAGMA reads on every row.
- SHA-256 is 0.2 %.

All prototypes give the same final Alh:

| Variant | ledger user CPU | WAL frames per transaction |
| --- | --- | --- |
| v2 (no renumbering; `n_entries` written once at finalize) | −16 % | 37.5 → 36.8 |
| v5 (v2 + node layout + pragma check once per data version) | −30 % | 35.1 |
| without `_immu_entries_key` | −43 % | 22.0 |

**Proposal**, cheapest first, each one measured before the next:
1. Assign `idx` in order as entries are written, or drop the renumbering
   and derive the order at finalize. Count entries in memory, recount
   exactly near the 1,024 limit, and write `n_entries` once at finalize.
   - Internal only.
   - `immu_audit`'s `idx` check and publication of an unfinalized
     transaction are adjusted.
2. Check the pragma settings once per transaction instead of on every row.
   - SQLite refuses to change `synchronous` inside a transaction, so one
     check per transaction loses nothing for `synchronous`.
   - The prototype's cache key (the data version) is not enough: it does
     not change on ROLLBACK, so write, `ROLLBACK`, `PRAGMA synchronous =
     NORMAL`, write is accepted. The cache must be dropped in the commit
     and rollback hooks.
   - `recursive_triggers` can be changed mid-transaction; it keeps its
     per-row check, or gets its own answer.
3. Study, not build yet: take `_immu_entries_key` off the per-commit path,
   either batched every K commits or optional.
   - Gain: up to −36 % WAL frames.
   - History, proofs by key and the audit would have to merge in the
     unindexed tail.
4. Study, not build yet: a more compact lossless storage form for values.
   - Estimate: about 18 % of the file.
   - It must round-trip exactly, because every proof hashes the immudb
     encoding.

**Not affected:** the wire format, the proofs, the verifier and the contract.

**Throughput:** not shown. The prototypes cut user CPU, but the real
driver gave no clear gain in three rounds on the shared machine. Measure
item 1 on a quiet machine before building the rest.

**Owner decisions:** whether items 3–4 are worth a design.

**Status: step 1 accepted by the owner on 2026-11-19 behind a gate, built
on a branch, and not applied: the gate's throughput condition failed. The
owner dropped it on 2026-11-19; the branch is deleted.** Steps 2 and 4 stay closed; step 3 (a design study) is
open.
- Built: no `idx` renumbering at finalize; `immu_audit` checks that a
  transaction's `idx` values are 0..n-1, each once. `make test` exit 0 and
  `make sanitize` clean on the branch. The patch is kept in
  `build/pc51/step1-variant-a.patch` (not in git).
- Not built as proposed: the in-memory entry count with `n_entries`
  written at finalize. It leaves `n_entries` at 0 for the head transaction
  until the next write; publication of the head then fails (the benchmark's
  end check failed in all 12 prototype runs), and the monitor, the pharmacy
  example and the soak oracle read the column. Measured as a prototype
  only: at most 2 % over the built variant.
- Gate condition "with fullfsync off, every new run above every old run":
  not met. Index off: 63,856 / 54,666 against 60,512 / 51,392 NOPM
  (+6 % within each repetition, but the repetitions differ by 15 %).
  Index on: 21,723 / 22,848 against 21,716 / 22,034.
- With fullfsync on: +0.5–2.3 %, no regression.
- Evidence: `docs/bench-results.md`, "Plan-change 51, step 1".

### 52. Group commit: several commits behind one flush

**Plan, "Data model" (the contract) and operating notes §1 and §3.**

**Measured** (`spike/perf-2026-11-18/system/`, 8 workers feeding one
writer, fullfsync on): the writer commits each queued request as its own
SQLite transaction. While more requests wait, it commits without the
flush and holds the acknowledgement; the next flushed commit covers them
all.

| | single writer | batches of up to 8 |
| --- | --- | --- |
| immu, NOPM | 5,391 / 5,557 | 23,061 / 23,585 (4.2×) |
| immu with the index, NOPM | 3,369 / 3,261 | 7,988 / 8,169 (2.4×) |

The ledger counts matched in every run: each request is still one SQLite
transaction and one immudb transaction.

**Why this is not an operating note.**
- The measurement skipped the sync of the deferred commits in a VFS shim.
  That is `synchronous = NORMAL` for those commits, done below the
  extension, which refuses `NORMAL` so that a commit a power loss could
  drop is never published.
- Toggling `PRAGMA fullfsync` per commit gives 3.0× without a shim, but
  only on macOS; elsewhere the pragma does nothing.
- Other connections can read a commit before its flush. A publisher on
  another connection could publish a transaction that a power loss then
  drops; its id would be reused and the published history would fork.

**Proposal:** a design, not code yet. It has to answer:
1. How a writer asks for a commit without the flush in a way the extension
   knows about, for example a per-connection mode set by a function.
2. How the flush is forced and reported, for example `SELECT
   immu_flush()`, so the application can acknowledge.
3. How publication, `immu_head` for external use and the shipper are kept
   to flushed transactions only, for example by syncing the WAL before
   they read, or by a durable-head marker.
4. What a crash test must show: after power loss, no acknowledged or
   published transaction is missing.

**Gate before any code:** the owner accepts the design, because it changes
what operating notes §1 calls not negotiable.

**Owner decision:** whether to write this design at all.

**Status (2026-11-19):** the owner asked for the design. It is written in
`docs/decisions/group-commit.md` and **awaits the owner's acceptance**; no
code exists. In short: a file switch and a connection switch, both
explicit; `immu_flush()` syncs the WAL and returns the last transaction id
on disk; every publication function syncs before it reads when the file
switch is on, so the shipper needs only a rebuild; refused outside WAL mode
and without power-safe overwrite; a crash test with a power-loss VFS and
negative controls. A probe (`spike/group-commit/probe.c`) shows the sync
mechanism works on SQLite 3.54.1. The design asks for a Linux measurement
of the flush cost before any code, and lists merged transactions with
savepoints as the alternative that needs no extension change.

**Accepted by the owner on 2026-11-19, with the Linux measurement first.**
The measurement script is `spike/group-commit/measure.sh`; it has run on
macOS only and still needs a Linux machine. No code in `src/` until the
owner has seen the Linux figures. Still open in the design: whether merged
transactions go into the operating notes, and the "features required"
check.

**Step 1 measured on 2026-11-19 in a Linux container on the development
Mac** (`docs/bench-results.md`, "Plan-change 52, step 1"). The mechanism
works on Linux. A flush costs 0.16 ms there (it does not reach the Mac's
`F_FULLFSYNC`), and with that cheap flush batches of up to 8 give 1.1–1.8×
without the index and 1.1–1.2× with it, against 4.2× and 2.4× on macOS with
`fullfsync` on. Linux on real hardware is still not measured. **The owner
decides whether to go on to step 2**; no code in `src/` exists.

**Step 2 done on 2026-11-19** (the owner asked for it after the container
figures; `docs/decisions/group-commit.md`, "Step 2"). A prototype of the
three functions in a patched copy of `src/`, a power-loss VFS
(`tests/crash_vfs.c`) and the crash test (`tests/test_crash_gc.c`). Over
26,058 crash points and 156,348 disk images, index off and on, no image
violated a condition; 49,258 of the images had lost an unflushed
transaction, so the model is not too kind. Both negative controls failed
as required (acknowledgement before the flush; publication without the
sync), and the control without deferral lost nothing. One finding outside
the design: a statement that only calls a publication function holds no
read snapshot, so the design has to hold it itself.

**Step 3 done on 2026-11-19** (`docs/decisions/group-commit.md`, "Step 3").
The three functions, the sync before publication, the refusals and the
"features required" check are in `src/immu.c`. A file on which group commit
was never switched on keeps its schema byte for byte. `make group-commit`
is part of `make test`. `make test` and `make sanitize` pass, run in a
separate build directory. **Not done:** the benchmark (step 4), and the
plan text, README, operating notes and shipper admin path (step 5).
`build/dist` in the main build directory is not rebuilt.

**Step 4 done on macOS on 2026-11-20** (`docs/decisions/group-commit.md`,
"Step 4"; figures in `docs/bench-results.md`). With `fullfsync` on and 8
workers the gain is 4.45× without the index and 3.03× with it (proposed
gate 2.5× and 1.8×). The normal path costs 0.0 % to +0.3 % CPU time per
transaction. The long crash run against `src/` found no violation and both
negative controls were caught. With the index, the 99th percentile of a
write is 367 ms; the likely cause is the checkpoint policy at the higher
rate. **Not done:** Linux, step 5.

**Step 5 done on 2026-11-20, applied to the plan** (`docs/decisions/group-commit.md`,
"Step 5"): plan text, operating notes §1 and §3, README, and `immu-ship`'s
head display through `immu_head`. `make test` passes. Open: Linux
measurement on real hardware, the 367 ms write tail with the index, and
the comment in `src/immu.c` about the read transaction of a publication
call.

**The write tail examined on 2026-11-20** (`docs/decisions/group-commit.md`,
"The write tail under group commit"; figures in `docs/bench-results.md`).
The 367 ms is the `RESTART` checkpoint syncing the database file while it
holds the write lock, once a second at this write rate. It is a matter of
the checkpoint policy, not of `src/`. With three rounds of sync and
`PASSIVE` before the `RESTART`, write p99 with the index is 37–41 ms and
throughput is 20 % higher (operating notes §2). Open: Linux measurement on
real hardware, and the comment in `src/immu.c` about the read transaction
of a publication call.

**Linux container, 2026-11-21** (`docs/bench-results.md`, "crash test,
step 4 benchmark and write tail in a Linux container"). The crash test
passes there. With a cheap flush (0.16 ms) group commit gives 1.81× without
the index and 1.07× with it. The write tail has the same cause, but the
sync rounds bring p99 with the index only to 195 ms (macOS: 37–41 ms),
because there the commits wait during the sync of the database file
itself. Examined the same day: the writer's WAL sync is delayed at the
virtual disk while another file is synced; it is not the ext4 journal
(`fdatasync` changes nothing, and two plain files show the same). Syncing
in small pieces (a `PASSIVE` every 25–100 ms, each followed by a sync)
gives p99 86–110 ms with the index, and costs throughput without it.
Still open: Linux on real hardware.

## Tuning sweep on macOS (2026-11-22)

Evidence: `docs/bench-results.md`, "Plan-change 52: tuning sweep on
macOS" (128 runs, a profile of the writer), and the two Linux container
sections before it. What is worth keeping, and four proposals. The
proposals change no code yet; each waits for the owner.

**Keep (already in the operating notes, confirmed):** checkpoints off the
commit path with one checkpointer; three rounds of "sync the database
file, then `PASSIVE`" before a `RESTART` (macOS); `fullfsync` on.

**Change in the operating notes (no code; done in this commit, §1 and
§2):** the batch is all waiting requests, not a fixed 8; the writer runs
the `RESTART`; bound 256 MiB; no read transaction held for more than a
fraction of a second while writes go on.

**Drop:** five sync rounds, `mmap`, larger page sizes, a large
`RESTART` busy timeout (it holds the write lock while it waits: 1,772
new orders per minute), and the small pieces on macOS.

### 53. `immu_checkpoint()`: the measured checkpoint policy in the extension

**Accepted by the owner on 2026-11-22 (chat); implemented and applied the
same day** (plan, SQL API; operating notes §2; README). Measured
(`docs/bench-results.md`, "Plan-change 53"): on a connection of its own
the function matches the best hand-made setting (16,271 new orders per
minute with the index, p99 27–29 ms). **Changed from the proposal below:**
it is called on a checkpointer connection, not by the writer. On the
writer its `PASSIVE` syncs the database file in the writer's path, and
write p99 with the index was 326 ms.

**Plan, operating notes §2.**

**Proposed:** an SQL function, called by the writing connection between
two commits, that does what the measured best setting does: if the WAL in
use is above a bound (default 256 MiB), sync the database file and run
`PASSIVE` three times, then `RESTART`; otherwise one `PASSIVE`. It returns
what it did (frames, whether the `RESTART` ran, the WAL size).

**Why:** the sync rounds need `sqlite3_file_control` and `xSync`, which
Node, Python and most wrappers cannot reach. Today only a C application
can apply operating notes §2. The writer running the `RESTART` is also
what keeps the WAL bounded: 135 MiB for plain SQLite, 209–212 MiB with
the extension, against 1.0–1.2 GB for plain SQLite with a separate
checkpointer.

**Measured (driver, not the extension):** 8 workers with the index,
15,480 new orders per minute with p99 30–31 ms (base policy: 11,822 and
360–367 ms).

**Open:** the same on Linux hardware, where the rounds helped less in the
container; whether the function belongs in the extension or in a helper
next to the bindings; a busy timeout that never holds the write lock
waiting for a reader.

### 54. Long readers: say it, and detect it

**Accepted by the owner on 2026-11-22 (chat); done the same day**
(`docs/bench-results.md`, "Plan-change 54"). 1: operating notes §2. 2:
`immu_checkpoint()` reports `"restart":"busy"` (plan-change 53). 3:
measured: `immu-ship`'s batch held its read transaction 95–350 ms on
large transactions, and reads of 300 ms with 50 ms gaps made most
`RESTART`s give up (WAL to 2 GB); `immu-ship` now ends a batch's read
transaction after `--batch-time` (25 ms). `immu_audit` holds one read
transaction for its whole run (15 s per 2.1 million entries); it is not
split, because its answer is about one snapshot, and the operating notes
say so. Not measured: a full `SELECT * FROM immu_check`.

**Plan, operating notes §2; `immu-ship` and the verifier.**

**Measured:** a read transaction held 1 s at a time, with 0.2 s between
two, lets the WAL grow to 18.7 GB in 135 s with the index and cuts
throughput by 23 %; 5 s and 30 s reads do the same. SQLite cannot restart
the WAL while any reader uses it.

**Proposed:**
1. Operating notes: under sustained writes, no read transaction may stay
   open longer than the checkpoint period. Done in this commit (§2).
2. The function of 53 reports a `RESTART` that gave up because of a
   reader, so that the application can see it.
3. Measure how long `immu-ship`'s read transaction (one batch,
   `shipper/file.go`, `readTx`) and the verifier's whole-table check stay
   open at a large ledger, and split them where needed.

### 55. The index write path

**Accepted by the owner on 2026-11-22 (chat); first step implemented the
same day** (`docs/bench-results.md`, "Plan-change 55"): the decoded chunks
of the two top levels are kept on the connection and used when the stored
row is byte for byte the kept one. +6 % with the index at 4 warehouses;
storage format and roots unchanged; `make index-cachecheck` checks every
hit against a fresh decode. Not done: batching index changes over more
than one row (each row's change is applied at once, inside its statement,
and the transaction has no later point the extension controls before
`COMMIT`); deeper levels.

**Plan, "Index" (plan-change 45 and 50).**

**Measured:** with the index the writer spends 23 % of its time in index
work, against 36 % in the flush (a first version said 46 %, counting the
same samples twice). Reading a chunk is 17 %, and most of it is
recomputing the chunk's internal hashes on every read (about 10 %). The index halves throughput at 4 warehouses (15,480 against
25,459) and costs 31 % more at 16 warehouses; without it 16 warehouses
cost 5 %.

**Proposed:** profile the index work per commit and remove repeated
chunk reads and hashes inside one batch: decoded chunks kept on the
connection between the commits of a batch, nodes hashed once per flush
rather than per commit where the format allows. Byte formats do not
change; the vectors pin them. A gate: same index roots as today on the
replay of a recorded workload, and a measured gain.

### 56. Correct the docs on plain SQLite and on `fullfsync`

**Accepted by the owner on 2026-11-22 (chat); done** (the corrections
below, in the commit of the tuning sweep).

**Done in this commit:** the decision record no longer says that plain
SQLite "would behave the same" (it gets an unbounded WAL instead of the
tail). The benchmark section says that `immu_flush()` always syncs with
`SQLITE_SYNC_FULL`, which on macOS is `F_FULLFSYNC` whatever
`PRAGMA fullfsync` says. That is safe and is kept. Operating notes §1
mention it.

## WebAssembly build for hosts without an operating system (2026-11-22)

Asked for by the owner for an e-signature application on Cloudflare: SQLite with immu-sqlite inside a Durable
Object, which cannot load a native extension. Results:
`docs/wasm-results.md`.

### 57. A WebAssembly build, and what "durable" means on a host VFS

**Plan, "Phases" (5. Reach: "WASM build (deferred out of v1, P9)") and
"Data model" (publication covers committed transactions only).** Resolves
P9 of `docs/decisions/phase5.md` if the owner agrees.

**Built and measured** (macOS arm64, Emscripten 7.0.1, Node 26.13.1):

- `make wasm`: SQLite 3.54.1 and the amalgamation in one module of
  1,287,773 bytes with `SQLITE_OS_OTHER=1`. Every VFS method is an import
  (`wasm/immu_wasm.c`); the module imports nothing else but a clock.
- `make wasm-test`: 220 checks pass. The wrapper scenario gives the same
  transaction count and the same ledger entries as the native C wrapper,
  and the native C verifier accepts the state and the three proofs made in
  WebAssembly. A file written by WebAssembly passes native `immu_check`
  and `immu_audit`, and the reverse. A crash at each of 36 (rollback
  journal) and 19 (WAL) file operations of a commit leaves a clean ledger.
- `make wasm-suites`: the C suites pass unchanged as WebAssembly, among
  them `test_sql` ("identical to immudb") and `test_index`.
- `src/immu_verify.c`: `IMMU_OMIT_KEYGEN` leaves out
  `immu_ecdsa_make_key` and `immu_ecdsa_sign`, as P9 proposed.

**Proposed:**

1. The WebAssembly build becomes a deliverable next to the amalgamation:
   `wasm/`, `make wasm`, `make wasm-test`, `make wasm-suites`. The make
   targets stay outside `make test` (they need Emscripten and Node).
2. The durability rule, replacing P9's open question. The extension cannot
   know what a host VFS does with `xSync`. The plan says so in one
   sentence: on a host-supplied VFS, "committed and on disk" is the host's
   statement, and a host may publish states only if its `sync()` returns
   after the data is durable, or if no reply leaves the host before its
   storage has confirmed the writes. `wasm/memvfs.mjs` is named as not
   durable.
3. No allow-list of VFS names in the extension: a name proves nothing, and
   a host can register any name.

**Open:**

- A Cloudflare Durable Object as the host: whether its write coalescing
  and output gate meet rule 2 is to be shown by a crash test on Cloudflare
  itself, not argued. Not done yet.
- Only Node was tested. Browsers and Workers run the same module, but
  nothing was run there.
- The build is not in CI, and no npm package carries it.
- Stack use is not measured; 1 MiB was chosen after 64 KiB overflowed.

### 58. A pinned signer key and hosts that cannot sign inside SQLite

**Plan, "Signing is configured from C" and `immu_pin_signer`.**

**Found** (the Cloudflare application, Step 5, WebAssembly build in a Durable
Object): after `immu_pin_signer(pub)`, `immu_verifiable_sql_get` fails
with "signer missing … set a signer with immu_set_signer in C, or sign
immu_state_digest(immu_state('unsigned')) yourself and call
immu_attach_signature". A state can be signed by the host that way, a
proof cannot: there is no `immu_attach_signature` for a proof. A host
whose only ECDSA is asynchronous (WebCrypto in a browser or a Worker)
cannot be the C signer either. Such a host has to leave the key unpinned.

**What the application does instead:** it signs `immu_state('unsigned')`
itself, makes the proof with `since` = that state's transaction, and the
verifier checks the proof against the signed state
(`immu_verify_sql_entry(proof, expect, state)`) and the signature with its
own ECDSA. 29 checks pass, among them an older signed state of the same
ledger being refused.

**Proposed, for the owner to choose:**
1. A way to attach a host-made signature to a proof (the proof's state is
   the thing signed), so that a pinned key works without C; or
2. the plan says that pinning needs a signer in C and names the pattern
   above for other hosts; or
3. the WebAssembly build includes signing (`immu_ecdsa_sign` with the
   host's random source) and a signer set from JavaScript, at the cost of
   a private key inside the module's memory.

**Also worth a sentence in the plan:** a proof made with `since` = 0 leads
to the state of the row's own transaction, not the current one; with
`since` = N it verifies only against a trusted state of transaction N.
The application's first attempt compared the wrong states.

### 59. SHA-256 instructions on Linux arm64 builds

**Build (`Makefile`, release notes) and possibly `src/immu_verify.c`.**

**Accepted by the owner on 2026-11-23 (chat); steps 1 and 2 done the same
day, step 3 not measurable here** (`docs/bench-results.md`, "Plan-change
59"). Step 2 took the run-time choice.

**Found on 2026-11-23** (`docs/bench-results.md`, "Plan-changes 53–55 in
the Linux container"): `src/immu_verify.c` uses the ARMv8 SHA-256
instructions only when the compiler defines `__ARM_FEATURE_SHA2`. Apple's
compiler does; Debian's `cc` on arm64 does not by default, so a Linux
arm64 build uses the portable C code although the CPU has the
instructions. With the index the decoded-chunk cache (55), which saves
hashes, gave +57 % there against +6 % on macOS.

**Proposed:**
1. Measure the container with `-march=armv8-a+crypto` (the gain of the
   instructions alone).
2. Either document the flag for Linux arm64 builds, or select the
   instructions at run time (`getauxval(AT_HWCAP) & HWCAP_SHA2`, with the
   function compiled for `+sha2` through a target attribute), so that a
   default build is fast on every arm64 CPU that has them and still runs
   on one that has not. The portable code stays tested
   (`-DIMMU_PORTABLE_SHA256`, as today).
3. x86-64 has no accelerated path at all (SHA-NI); measure whether one is
   worth it.

**Done.** `src/immu_verify.c` compiles the ARM functions with
`__attribute__((target("+crypto")))` (GCC 8+) or `target("sha2")` (clang 16+)
on Linux arm64 when the compiler does not target the instructions, and
chooses per call between them and the portable C by
`getauxval(AT_HWCAP) & HWCAP_SHA2`, asked once. `immu_sha256_impl()` (and
`immu_version()`) report the choice. A build that targets the instructions
is unchanged. Step 3: this Mac's x86-64 emulation (Rosetta) reports no
SHA-NI, so an x86 path could be neither tested nor measured; it stays
open for an x86 machine.

## Signatures and quantum computers (2026-12-03)

### 60. An optional second, post-quantum signature on a state

**Plan, "Signatures" (scope table), "Threat model and anchoring" and the
verifier contract.**

**Status: awaits the owner. Analysis only; nothing was built or measured.**

**Found:** every hash in the ledger is SHA-256 (`Eh`, `Alh`, both trees, the
index), which a quantum computer does not break. The state signature is
ECDSA P-256, which Shor's algorithm breaks. The same holds for the signed
latest claim and for signed proofs. A verifier that already holds a trusted
state is not affected, because the consistency proof uses hashes only. A
verifier without one accepts any state that carries a valid signature, so
for that verifier a forged signature is a forged history.

Changing the hash (SHA-512, BLAKE3) or replacing P-256 was rejected:
immudb's `CheckSignature` and its proof verifiers would refuse every
message, and `immu-ship` could not feed a replica.

**Already possible, documented in the README ("Quantum computers"):** the
host signs `immu_state_digest(S)` with its own post-quantum library and
keeps that signature; states are anchored outside the file.

**Proposed, for the owner to choose:**
1. The plan's threat model gets the paragraph above (what a quantum
   computer breaks, what it does not, and the two measures).
2. immu-sqlite stores a second signature next to the P-256 one, outside
   `ImmutableState`, so immudb verifiers see no difference: a column in
   `_immu_states`, an argument to `immu_attach_signature` and
   `immu_record_state`, and a second pinned key.
3. `immu_verify` checks it and gets a flag that requires it, like
   `IMMU_REQUIRE_PROOF`. Signing stays in the host.
4. The scheme is SLH-DSA-SHA2-128s (FIPS 205), verification only. Its
   security rests on SHA-256, which the verifier already contains, so the
   rule of no external libraries costs little new code. A signature is
   7,856 bytes and a public key 32 bytes. The alternative, ML-DSA-44
   (FIPS 204), has a 2,420-byte signature and a 1,312-byte public key but
   needs SHAKE and the lattice arithmetic written here.

**Not covered:** the size of either verifier in C99 was not measured.
immudb has no such signature, so the test vectors would come from the
NIST ACVP sets, not from immudb. Whether the signed latest claim and
signed proofs get the second signature too is open.
