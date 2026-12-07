<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Phase 2 decisions: the SQL layer

Status: **recommendations for the owner**, written 2026-11-15 before any
Phase 2 code. `docs/plan.md` is unchanged. Where a decision departs from the
plan it says so under "Plan change" and needs the owner's approval; the
rest fills gaps the plan leaves open.

Overriding goal given by the owner: **a very simple integration into
existing SQLite deployments.** Every decision is argued from three angles:

1. **Integration**: what an app developer adding this to an existing SQLite
   app has to do, learn or change.
2. **Correctness**: tamper evidence and the plan's contract, "one committed
   SQLite transaction = one immudb transaction; unsupported input fails
   loudly".
3. **Wire compatibility**: what immudb does at the pinned commit
   `2a8917177ffdc3831e7c7ce99e75874a8b216add`.

Where these conflict, correctness wins, then compatibility, then
convenience. Convenience that costs neither is always taken.

Sources read: `CLAUDE.md`, `docs/plan.md`, `docs/plan-changes.md`,
`docs/phase0-results.md` (Gates A, B, E), `docs/phase1-progress.md`,
`tests/vectors/README.md`, `tests/vectors/transactions.json`, and the
immudb source in `build/immudb-src` (read only; nothing copied). Experiments
are in `build/decisions/` and use the pinned SQLite 3.54.1 (`build/sqlite3-cli`
and `build/sqlite3.o`). immudb paths below are relative to
`build/immudb-src/`.

## Summary

| # | Topic | Decision | Plan change? |
| --- | --- | --- | --- |
| 1 | `immu_enable` | JSON options (`max_len`, `backfill`, `column_types`); table id = next dense id; catalog mirrors immudb's `CREATE TABLE`; no AUTO_INCREMENT; PK columns never flagged NOT NULL; lower-cased names; backfill inline when it fits, otherwise fail loudly and offer opt-in chunked backfill through `immu_backfill()`; non-STRICT tables accepted with type checks at write time | Yes: non-STRICT, chunked backfill, `_immu_tables` columns |
| 2 | `immu_alter` | Full `ALTER TABLE` text, light shape check, then SQLite runs it inside a savepoint and the **schema diff** is the authority; catalog entries exactly as immudb writes them (vectors tx 8, 10, 11); proposal 13 applied, corrected by experiment | Proposal 13 wording, corrected |
| 3 | `immu_disable` | Drop the table on the immudb side, exactly like immudb's `DROP TABLE`; entries stay; re-enable gets a new table id | Yes: resolves the open question; `_immu_tables` columns |
| 4 | FK actions | Allow in v1, with two loud rejections at enable time | Yes: resolves the open question (proposal 12) |
| 5 | Types beyond four | Out of v1. `column_types` only selects one of the four | Resolves the open question (no) |
| 6 | `immu_history`, `immu_audit` | Fixed-shape table-valued functions; history in long format; full audit, no stored checkpoint | Yes: history columns |
| 7 | Proposals 5, 6, 9 | Apply 6 and 9 as written; apply the factual part of 5, defer the shipper's form to Phase 3 | Wording |
| 8 | Other gaps | Multi-column keys in v1 (vectors first); collation via `pragma_index_xinfo`; UNIQUE collation rule relaxed; checks for names, `trusted_schema`, argument limit, key length; idempotent enable | Some, listed in section 8 |

---

## 1. `immu_enable(table, mode [, options])`

### 1.1 Options syntax

**Options.** (a) JSON text, `'{"max_len": {"name": 32}}'`. (b) SQL-like text,
`'name VARCHAR[32]'`. (c) More positional arguments.

**Arguments.**

- Integration: JSON is easy to write from every language binding and has
  no grammar to learn. A SQL-like form looks familiar, but it needs a parser
  of our own and new error messages. Positional arguments do not scale past
  one option.
- Correctness: parsing JSON with SQLite's own `json_each()` /
  `json_type()` (built in since 3.38, so present on the required 3.44+)
  means no hand-written parser in `immu.c`. Unknown keys, wrong types and
  unknown column names can all be rejected by name. A builds with
  `SQLITE_OMIT_JSON` fails loudly, and only when options are passed.
- Compatibility: not affected.

**Decision.** (a) JSON, read with SQLite's JSON functions.

**Spec.**

```
options := JSON object, all keys optional
  "max_len":      { "<column>": <integer 1..>, ... }
                  Maximum length in bytes for TEXT (VARCHAR) and BLOB columns.
                  Required for every TEXT key column. Allowed on non-key
                  TEXT/BLOB columns. Rejected on INTEGER/REAL columns.
  "backfill":     "inline" (default) | "chunked"            (see 1.5)
  "column_types": { "<column>": "INTEGER"|"FLOAT"|"VARCHAR"|"BLOB", ... }
                  Only for columns of non-STRICT tables whose declared type
                  does not map by itself (see 1.6).
```

- Column names in options are matched like SQLite does (ASCII
  case-insensitive).
- Any other key, a wrong value type, a column that does not exist, or a
  value of `max_len` that existing rows already exceed is an error. Each
  error names the key or column.
- `options` that is not a JSON object is an error. A missing argument, SQL
  `NULL` and `'{}'` all mean "no options".
- The options that took effect are stored, so that idempotent calls
  (section 8.9) and the audit can compare them. `max_len` is stored as
  `_immu_columns.max_len`, the other options as a JSON text column
  `_immu_tables.options`.

### 1.2 Table id assignment

immudb gives a new table id `maxTableID + 1`. When it loads the catalog it
increases `maxTableID` for every `CTL.TABLE` key, **including deleted
ones**, and fails with `ErrCorruptedData` if a table's id is not the one it
would have assigned (`embedded/sql/catalog.go:470`, `:540`, `:955-958`,
`:976`). Table ids must therefore be dense from 1 across every table ever
created, dropped ones included, and are never reused.

**Decision.** `table_id = 1 + coalesce(max(table_id), 0)` over
`_immu_tables`. Rows are never deleted, so this counts disabled tables too,
which is exactly immudb's rule. A disabled table and a later re-enable of
the same name are two rows with two ids (section 3). The SQL database id is
always 1, as the vectors use (`02 'CTL.TABLE.' 00000001 ...`).

### 1.3 Type mapping and catalog entries

What immudb writes for `CREATE TABLE` (vectors tx 1 and 2;
`embedded/sql/stmt.go:600-640`, `persistColumn` at `:676-733`):

- Column ids `1..n` in declaration order (`stmt.go`, `colSpecs[uint32(i)+1]`).
- `CTL.INDEX.{db}{table}{0}` with value `01` (unique) and then, per
  primary-key column in key order, `colID(4) ‖ 00`.
- One `CTL.COLUMN.{db}{table}{col}{TYPE}` per column with value
  `flags(1) ‖ maxLen(4) ‖ name`. Flag bit 0 means NOT NULL, bit 1
  AUTO_INCREMENT, bit 2 has-default, which switches to a second value
  layout.
- `CTL.TABLE.{db}{table}` with the table name as its value.
- `maxLen`: 8 for INTEGER and FLOAT, the declared n for `VARCHAR[n]`, 0 for
  unbounded VARCHAR and BLOB (`validMaxLenForType`, `catalog.go:816-831`).

**Spec.**

| SQLite (STRICT) | immudb type | `maxLen` | Notes |
| --- | --- | --- | --- |
| `INTEGER`, `INT` | `INTEGER` | 8 | Includes the rowid alias `INTEGER PRIMARY KEY` |
| `REAL` | `FLOAT` | 8 | STRICT REAL turns integers into REAL, so values are always IEEE-754 |
| `TEXT` | `VARCHAR` | `max_len` or 0 | `max_len` required on key columns |
| `BLOB` | `BLOB` | `max_len` or 0 | Not allowed as a key column (plan); see 8.1 |
| `ANY` | rejected | | Plan |

- **NOT NULL flag (bit 0):** set for a non-key column exactly when
  `pragma_table_xinfo.notnull = 1`. It is **never set on primary-key
  columns**. immudb leaves the key column unflagged for
  `PRIMARY KEY id` (vector tx 1: value `00 00000008 'id'`), and a key can
  never be NULL anyway. SQLite also reports STRICT and `WITHOUT ROWID` key
  columns as `notnull = 1` even when that was not declared
  (`build/decisions/probe1.sql`, tables `b` and `c`). Copying that flag
  would make the catalog bytes depend on SQLite's table kind rather than on
  the data.
- **AUTO_INCREMENT (bit 1): never set.** Neither replication nor
  `VerifyRow` needs it: Gate A replicated, queried, promoted and verified
  tables without it. Its semantics also differ from SQLite's. On an immudb
  `AUTO_INCREMENT` key, an insert with an explicit key at or below the
  current maximum must hit an existing row (`pkMustExist`,
  `stmt.go:1465-1475`), whereas SQLite accepts any free rowid. Setting the
  flag would therefore promise a behaviour that the SQLite side does not
  follow. After promotion, server-side inserts must supply the key. If the
  owner wants that convenience, it can be added later as an option; it
  changes one bit of one catalog value.
- **has-default (bit 2): never set.** SQLite default expressions are not
  immudb SQL and cannot be translated reliably. The row value always holds
  the stored value, which is what the plan already promises ("the stored
  value is recorded").
- **Entry order:** written in immudb's order (index, columns, table). After
  finalizing they sit in key order like every other entry. Gate B showed
  that a replica accepts key order, so the plan's sentence "in this order"
  describes what immudb does, not what is hashed. Wording only.
- **Names:** see 8.4. The catalog holds the ASCII lower-cased name.

### 1.4 Entry limit and existing rows

Facts:

- The limit on entries per transaction is permanent per immudb database.
  It defaults to 1,024 in both the embedded store and the server
  (`embedded/store/options.go:37`, `pkg/server/db_options.go:151`). It can
  only be chosen when the database is created ("can not be changed after
  database creation", `pkg/server/db_options.go:441-443`), and a replicated
  transaction is held to it like any other (`embedded/store/ongoing_tx.go:291`,
  `immustore.go:3330`).
- The store sizes its transaction buffers from `maxTxEntries × maxKeyLen`
  (`immustore.go:535`, `maxTxSize`). Raising the limit far enough for real
  tables (10^5 to 10^7 rows) is not realistic.
- `immu_enable` itself needs `ncols + 2` entries (index, columns, table).

**Options.**

- (a) Reject tables whose backfill does not fit in one transaction.
- (b) Raise the limit.
- (c) Chunked enable: catalog and triggers in one transaction, then the
  existing rows in further transactions, each its own SQLite transaction.
- (d) Split one SQLite transaction into several immudb transactions.

**Arguments.**

- (d) breaks the contract outright and is excluded.
- (b) only moves the wall. The replica must be created with a limit at
  least as high, and memory grows with it. It stays available as an
  `immu_init` option for operators who control the replica, but it does
  not solve backfill.
- (a) alone is safe but blocks the main use case: an existing app with a
  big table.
- (c) keeps the contract, because every chunk is one committed SQLite
  transaction and so one immudb transaction. The price is a window in which
  some existing rows have no entry yet. Those rows are not protected during
  the window, exactly as before `immu_enable`. Changes the app makes in the
  window are recorded by the triggers, with the full row, so nothing is
  lost. A replica sees the table fill up over several transactions, which
  is an honest record of when each row entered the ledger. The window must
  never be silent: the audit reports it until the backfill completes.
- Integration: a small table needs one call. A large table gets an error
  that tells the developer exactly what to do. Nobody gets a partially
  ledgered table without asking for it.

**Decision.** (a) by default with a precise error, and (c) on request,
through `"backfill": "chunked"` and a new function `immu_backfill(table)`.

**Spec.**

- **Inline (default).** Existing rows are recorded in the same transaction,
  in primary-key order, one entry per row (op = insert, full row). If
  `entries already in this transaction + ncols + 2 + rows > max_entries`,
  `immu_enable` fails and changes nothing. Example message:
  `immu: enable orders: 52341 existing rows do not fit in one transaction
  (limit 1024 entries, 1019 left after 5 catalog entries); pass
  '{"backfill":"chunked"}' and then call immu_backfill('orders') until it
  returns 0`.
- **Chunked.** `immu_enable` writes the catalog entries, creates the
  triggers and stores a backfill cursor (`_immu_tables.backfill_after`, the
  encoded row key of the last row done; an empty BLOB means "start"). It
  records no rows.
- **`immu_backfill(table)` → integer.** Records up to
  `max_entries − entries already in the current transaction` rows after the
  cursor, in key order, and advances the cursor. It skips a row whose key
  already has an entry with `tx_id ≥ enabled_tx`, because a trigger already
  recorded its current state. It returns the number of rows examined. When
  it finds no row after the cursor it sets the cursor to `NULL` and returns
  0. The usual loop runs in autocommit, one transaction per call:
  `SELECT immu_backfill('orders')` until it returns 0. A C convenience,
  `immu_backfill_all(db, table)`, runs that loop. Calling it twice in one
  SQLite transaction is safe, because the second call gets only the
  remaining room. Calling it on a table that is not pending is an error.
- Chunked backfill pages with row values (`WHERE (k1, k2) > (?, ?) ORDER BY
  k1, k2 LIMIT ?`). The order is the same as immudb's key order, because
  the INTEGER encoding (sign bit flipped, big-endian) and the zero-padded
  VARCHAR encoding with a length suffix both sort like SQLite's BINARY
  comparison. Each call reads at most one chunk, so a full backfill is
  linear in the table size.
- **Audit while pending.** For each pending table `immu_audit` returns one
  `backfill_pending` row (with the cursor) and suppresses
  `row_missing_entry` only for keys after the cursor. Resetting or clearing
  the cursor behind the extension's back is therefore visible: clearing it
  turns the unrecorded rows into `row_missing_entry`, and moving it back
  only causes redundant entries.
- **Protection-trigger exception (plan change).** `backfill_after` may be
  updated while it is not NULL, and only to a larger value or to NULL.
- The table's `mode` applies from the moment of enable. Append-only inserts
  are recorded; append-only updates and deletes are refused, also during
  the window.

### 1.5 Non-STRICT tables

Most existing SQLite databases predate STRICT (3.37, 2021). SQLite cannot
turn an existing table into a STRICT one. That takes the 12-step rebuild
(new table, copy, drop, rename, recreate indexes, triggers and views, with
`foreign_keys` switched off, which is impossible inside a transaction).

**Options.**

- (a) Reject, as the plan does.
- (b) A migration helper that rebuilds the table as STRICT.
- (c) Accept non-STRICT tables whose column types map unambiguously, and
  enforce each column's mapped type at write time in `immu_record()`.

**Arguments.**

- Integration: (a) makes every pre-2021 table a rebuild project before
  anything else can happen. (b) automates that, but it rewrites the user's
  schema, must recreate dependent objects it does not understand, and
  cannot run atomically with `foreign_keys = ON`. It is the riskiest code
  in the whole extension. (c) works on the table as it is.
- Correctness: `immu_record()` already checks that each value matches its
  column type (`docs/phase1-progress.md`, "each value matches its column
  type"). For a ledgered table that check *is* STRICT enforcement, applied
  to every write that can change the table. Writers without the extension
  fail closed. The experiment `build/decisions/probe2.sql` shows what
  reaches a trigger in a non-STRICT table. Affinity converts what it can
  (`'12'` → 12, `5` → `5.0` in REAL, `123` → `'123'` in TEXT). Everything
  else arrives with its own storage class (`1.5` in INTEGER, `'hello'` in
  DOUBLE, `'abc'` in BLOB, `1e20` in BIGINT), and the type check rejects
  the statement. Rowid tables also accept NULL in non-integer key columns,
  which `immu_record()` already rejects. Existing rows that violate the
  mapping make `immu_enable` (inline) or `immu_backfill` fail, naming the
  first offending key and the column. The ledger therefore only ever holds
  values of the mapped immudb type. The audit re-encodes live rows, so a
  row edited behind the ledger with the wrong storage class is reported.
- The cost to the app: a write that SQLite used to accept loosely now
  fails. That is the plan's "fails loudly", and it applies only to tables
  the developer chose to ledger.
- Compatibility: unchanged, because the catalog and values are the same
  four types.

**Decision.** (c). Plan change: the supported-subset row "Table kind"
becomes "STRICT tables, or ordinary tables whose columns all map (below);
values are type-checked on every ledgered write".

**Spec.** The mapping for non-STRICT columns uses the declared type, with
SQLite's own affinity rules (section 3.1 of SQLite's datatype document).
A `column_types` entry overrides it for that column.

| Declared type | Affinity | Maps to |
| --- | --- | --- |
| contains `INT` (`INT`, `INTEGER`, `BIGINT`, ...) | INTEGER | `INTEGER` |
| contains `CHAR`, `CLOB` or `TEXT` (`VARCHAR(255)`, ...) | TEXT | `VARCHAR` (the `(255)` is not used as `max_len`; SQLite counts characters there and does not enforce it) |
| contains `REAL`, `FLOA` or `DOUB` | REAL | `FLOAT` |
| exactly `BLOB` | BLOB | `BLOB` (values must be blobs; text is rejected) |
| empty | BLOB | rejected unless `column_types` names a type |
| anything else (`NUMERIC`, `DECIMAL`, `BOOLEAN`, `DATE`, `DATETIME`, ...) | NUMERIC | rejected unless `column_types` names a type |

- With an override (`"column_types": {"created_at": "VARCHAR", "active":
  "INTEGER"}`) every value of that column must have the matching storage
  class: integer, real, text or blob. So `DATETIME` columns that hold ISO
  text and `BOOLEAN` columns that hold 0/1 can be ledgered without a schema
  change.
- `column_types` on a STRICT table is an error, because STRICT types are
  already exact.

### 1.6 Atomicity of the call itself

The experiment `build/decisions/nested.c` checks that a SQL function can
run DDL on its own connection (`CREATE TRIGGER`, `DROP TRIGGER`,
`ALTER TABLE ... DROP COLUMN`) while its calling `SELECT` is active. It
does so in autocommit and inside `BEGIN`. Wrapping the work in
`SAVEPOINT` / `ROLLBACK TO` / `RELEASE` makes a failure leave nothing
behind in both cases: in case 3, the app's own earlier row survives and
`COMMIT` succeeds. A success inside `BEGIN` is undone by `ROLLBACK`.

**Spec.** `immu_enable`, `immu_alter`, `immu_disable` and `immu_backfill`
each run inside an internal savepoint and roll it back on any error, so
each call is all-or-nothing whether the caller is in autocommit or in an
open transaction. They write through the same internal path as
`immu_record()`. All of its checks therefore apply (`synchronous`
`FULL`/`EXTRA`, `recursive_triggers`, frozen flag, data-version boundary),
and the catalog entries join the caller's immudb transaction. A caller who
runs `BEGIN; CREATE TABLE ...; SELECT immu_enable(...); INSERT ...; COMMIT`
gets one immudb transaction with catalog and rows. immudb itself allows DDL
and DML in one transaction, and `CTL.` keys sort before `R.` keys.

### 1.7 Full check list for `immu_enable`

The call rejects the table with **every** reason that applies, joined by
`; `, so one round trip shows the developer all the problems:

1. Not in schema `main`; `pragma_table_list.type` is not `table` (rejects
   views, virtual and shadow tables); the name starts with `sqlite_` or
   `_immu_`; already enabled (unless the call is idempotent, see 8.9).
2. No declared primary key. A rowid table without `PRIMARY KEY` is
   rejected. Its implicit rowid could be used, but it is not part of the
   schema immudb would see, and `VACUUM` may renumber it.
3. A column fails the type mapping (1.3, 1.5); `ANY`; a generated column
   (`pragma_table_xinfo.hidden` 2 or 3).
4. A key column is REAL or BLOB, or TEXT without `max_len`; key collation
   not BINARY (8.2).
5. The key does not fit immudb's key limits (8.5).
6. Name rules (8.4).
7. A foreign-key action rule (section 4).
8. `3 + key columns + columns > sqlite3_limit(db, SQLITE_LIMIT_FUNCTION_ARG, -1)`
   (1000 by default in 3.54.1, `SQLITE_MAX_FUNCTION_ARG`); `ncols + 2 >
   max_entries`. Chunked `immu_record()` for wide tables is Phase 5.
9. `PRAGMA trusted_schema` is OFF (8.6).
10. Existing rows that violate a type mapping, a `max_len`, the key or
    value limits, or have a NULL key. Inline mode reports these during
    backfill; chunked mode reports them when `immu_backfill` reaches the
    row.

**Evidence.** `build/decisions/probe1.sql` (run: `cd build/decisions &&
../sqlite3-cli probe.db < probe1.sql`):

- `pragma_table_list` gives `type`, `wr` (WITHOUT ROWID) and `strict`.
- `pragma_table_xinfo` gives `type`, `notnull`, `dflt_value`, `pk`
  (1-based position in the key) and `hidden` (2 = virtual generated,
  3 = stored generated).
- A rowid alias has no `pk` index.
- `INT PRIMARY KEY` and `INTEGER PRIMARY KEY DESC` are not aliases and get
  `sqlite_autoindex_*` with `origin = 'pk'`.

`build/decisions/probe2.sql` covers the non-STRICT values.
`build/decisions/nested.c` and `nested2.c` cover nested DDL and savepoints.
The immudb citations are given inline above.

---

## 2. `immu_alter(table, sql)`

### Options

- (a) A strict parser of our own for exactly
  `ADD/RENAME/DROP [COLUMN]`, including column definitions.
- (b) A light shape check, then let SQLite run the statement inside a
  savepoint and accept it only if the **schema diff** (`pragma_table_xinfo`
  before and after) is exactly one supported change.
- (c) Take the clause only (`'ADD COLUMN note TEXT'`) and build the
  statement ourselves.

### Arguments

- Integration: migration tools and hand-written migrations already hold the
  full `ALTER TABLE orders ADD COLUMN note TEXT` string, so (a) and (b) take
  it unchanged. (c) is one more thing to learn.
- Correctness: (a) has to re-implement SQLite's column-definition grammar
  (constraints, `COLLATE`, `AS (...)`, quoted names), and any gap is a
  silent mismatch. In (b) SQLite parses its own statement, and the
  extension judges only the effect, which is what matters for the ledger.
  A statement that does more than allowed shows up in the diff. That
  covers a renamed table, a generated column, a default or NOT NULL, a
  type change, and a second change. The plan says "rejected before anything
  runs". (b) runs the statement first but undoes it in the savepoint, so
  nothing remains. The only visible cost is time: a rejected `DROP COLUMN`
  on a large table rewrites it once. The shape check rejects most invalid
  statements before they run anyway.
- Compatibility: the catalog entries are derived from the diff, so they are
  the same whichever spelling SQLite accepted.

### Decision

(b).

### Spec

1. **Shape check (before anything runs).**
   - The text is one statement with no trailing text; `sqlite3_prepare_v2`
     consumes all of it.
   - Its tokens are `ALTER TABLE [main.]<table> ADD [COLUMN] ...`,
     `... RENAME [COLUMN] <a> TO <b>` or `... DROP [COLUMN] <a>`.
   - `<table>` names the same table as the first argument, compared like
     SQLite (ASCII case-insensitive, quotes removed).
   - `RENAME TO` (table rename) is rejected in v1. immudb supports it as a
     single `CTL.TABLE` entry with the new name (`stmt.go:1004-1025`), so
     it is a cheap follow-up.
   - The table must be enabled and not pending backfill. Adding a column
     changes `immu_record()`'s argument list while the cursor is in use;
     rejecting keeps it simple.
2. Savepoint. Snapshot `pragma_table_xinfo`, `pragma_index_list`,
   `pragma_foreign_key_list`. Drop the generated triggers.
3. Run the statement. A SQLite error is returned as
   `immu: alter orders: <SQLite message>` after rolling back.
4. **Diff.** It must be exactly one of the following; anything else is
   rolled back and rejected with the difference named.
   - **ADD:** one column appended. The new column has `hidden = 0` and
     `notnull = 0`, `dflt_value` NULL or `'NULL'`, and a type that maps
     (1.3, 1.5). `column_types` is not available here: a non-STRICT added
     column must map by its declared type. A new FK action is checked by
     the section 4 rules. SQLite refuses `UNIQUE` and stored generated
     columns itself (`build/decisions/probe3.sql`, `probe4.sql`).
   - **RENAME:** one column with the same position and type, different
     name. The new name passes 8.4.
   - **DROP:** one non-key column missing, all others unchanged.
5. **Catalog entries (one per alter), as immudb writes them:**
   - ADD → `CTL.COLUMN.{1}{table}{maxColID+1}{TYPE}` with value
     `00 ‖ maxLen(4) ‖ name`, where `maxLen` is 8 for INTEGER and FLOAT
     and 0 for VARCHAR and BLOB. `maxColID` counts dropped ids, as
     immudb's catalog load does (`catalog.go:1010-1030`, `newColumn`
     `:624-660`; immudb also refuses NOT NULL new columns, `:633-635`).
     Vector tx 8: key `...00000004 'VARCHAR'`, value `00 00000000 'note'`.
   - RENAME → the same `CTL.COLUMN` key (same id, same type) with the whole
     column value rewritten under the new name. immudb calls `persistColumn`
     again (`stmt.go:1049-1070`), so the flags and `maxLen` are kept.
     Vector tx 10: value `00 00000000 'client'`.
   - DROP → the same `CTL.COLUMN` key with md `00` (deleted) and an empty
     value (`persistColumnDeletion`, `stmt.go:1144-1156`). Vector tx 11.
   - No `CTL.TABLE` or `CTL.INDEX` entry in any of the three.
6. Update `_immu_columns`: close the old row (`to_tx`) and add its
   successor, with `dropped = 1` for a drop, as the plan says. Recreate the
   triggers from the new column list and release the savepoint. Return the
   current `tx_id`.

**Proposal 13 (DROP COLUMN restrictions): apply, with a correction.**
Measured on 3.54.1 (`build/decisions/probe3.sql`, `probe4.sql`; Gate E
E3.f, E3.g):

| SQLite refuses DROP COLUMN when the column is | SQLite allows it, and drops with the column |
| --- | --- |
| the primary key, or `UNIQUE` | a column-level `REFERENCES` (the FK goes with it) |
| indexed, including in a partial index's `WHERE` | a column-level `CHECK` |
| named in a table-level `CHECK` | a generated column itself |
| named in a table-level `FOREIGN KEY` | |
| used by a generated column's expression | |
| used in a view | |
| used by a trigger **on the same table** (that is why `immu_alter` drops its own triggers first) | a column used by a trigger on **another** table: allowed, and that trigger then fails at run time |

The proposal's claim that columns "used in foreign keys" are refused holds
only for table-level `FOREIGN KEY` clauses. `immu_alter` does not repeat
SQLite's checks: SQLite's error is returned as is.

---

## 3. `immu_disable(table)`

### Options

- (a) Write the catalog entries immudb writes for `DROP TABLE`: the table
  disappears on the server side, and its history stays in the log.
- (b) Keep the table in the immudb catalog and only stop recording.

### What immudb does

`DropTableStmt.execAt` (`embedded/sql/stmt.go:8254-8350`) deletes, in one
transaction, `CTL.TABLE.{1}{table}`, the `CTL.COLUMN` key of every current
column, any `CTL.CHECK` keys, and the `CTL.INDEX` key of every index. Each
deletion is `tx.Delete`, the same md `00` and empty value as a dropped
column (vector tx 11). Row data is not touched: "a soft delete of the index
and table key, the data is not deleted". On load, a deleted `CTL.TABLE`
still increases `maxTableID` (`catalog.go:955-958`), so the id is never
reused, and the name becomes free again.

### Arguments

- Correctness: with (b) the server keeps showing a table that silently
  stops changing while the local one keeps changing. That divergence looks
  like data, and nothing in the ledger says it is stale. Re-enabling the
  same name is then impossible: a second `CTL.TABLE` with a name the
  catalog still holds makes immudb's catalog load fail with
  `ErrTableAlreadyExists` (`catalog.go:465-468`), which would break the
  replica. Reusing the old id would leave an unrecorded gap. With (a) the
  stop is itself a ledger entry: visible, signed and replicated. Disabling
  an append-only table is therefore tamper-evident too.
- Integration: with (a), "disable, change things, enable again" works with
  the same name. Dropping the SQLite table is also simple: call
  `immu_disable` before or after `DROP TABLE`, and the ledger records it
  just as immudb records `DROP TABLE` (no per-row deletes).
- Compatibility: (a) is byte-for-byte what immudb writes for the same
  statement. (b) has no immudb counterpart.

### Decision

(a). This resolves the plan's open question "Disabling a table".

### Spec

- Entries: deletions (md `00`, empty value) of `CTL.TABLE.{1}{id}`, of
  `CTL.COLUMN.{1}{id}{col}{TYPE}` for every column whose current
  `_immu_columns` row is not dropped, and of `CTL.INDEX.{1}{id}{0}`.
  Together that is `ncols_current + 2` entries.
- Local effects: drop the generated triggers if the table still exists,
  set `_immu_columns.to_tx` on every current row, and set
  `_immu_tables.disabled_tx`. Entries stay, so `immu_history`,
  `immu_verifiable_tx` and the audit's chain checks keep working.
  `immu_verifiable_sql_get` on a disabled table fails, as immudb's
  `VerifiableSQLGet` does for a dropped table.
- Works when the SQLite table has already been dropped. That is how an
  accidental `DROP TABLE` is brought back into agreement with the ledger,
  and the audit's `table_missing` finding goes away.
- Re-enable: `immu_enable` with the same name gets a new `table_id`
  (1.2) and backfills as usual.
- **Schema change (plan change):** `_immu_tables` gains
  `disabled_tx INTEGER`, which may be set once; `options TEXT` (1.1); and
  `backfill_after BLOB` (1.4). `name UNIQUE` becomes a partial unique index
  `ON _immu_tables(name) WHERE disabled_tx IS NULL`. The protection-trigger
  exception list grows accordingly. Returns the `tx_id`.
- **Not yet tested:** that a replica accepts a replicated drop transaction,
  that `SELECT` on it then fails, that a re-created table with the same
  name and a new id works through restart and promotion, and what happens
  to the replica's derived `M.` index of the dropped table. On a server,
  `DROP TABLE` deletes that index in a commit callback that replication
  does not run (`stmt.go:8325-8335`). This becomes part of the Phase 2 exit
  test (8.8).

---

## 4. Foreign-key actions (proposal 12)

### Options

- (a) Keep rejecting `CASCADE`, `SET NULL` and `SET DEFAULT` that change a
  ledgered table.
- (b) Allow them, with rejections only where they cannot work.

### Arguments

- Integration: `ON DELETE CASCADE` is common in existing schemas. Under (a)
  those tables need a rebuild, because SQLite cannot alter an FK clause.
- Correctness: Gate E (E2, 24 observations) showed that all six actions
  fire the child's `AFTER UPDATE` / `AFTER DELETE` triggers with the new
  values, with `recursive_triggers` off and on. They fire inside the
  parent's statement, and so inside the same SQLite transaction, which
  makes them part of the same immudb transaction. Nothing is missed and
  nothing is split. Two cases can never succeed:
  - An `append_only` child aborts any action that changes it (observed).
  - A `versioned` child whose key columns are changed by `ON UPDATE
    CASCADE/SET NULL/SET DEFAULT` hits the "primary key change not
    supported" abort.

  Both already fail loudly at write time, but they are schema
  contradictions that `immu_enable` can name up front.
- With `PRAGMA foreign_keys = OFF` no actions run and nothing changes, so
  the ledger matches the table.
- Very large cascades can exceed the entry limit, and the statement then
  aborts. That is loud and consistent with the contract.
- Compatibility: immudb has no FK actions, so the replica sees ordinary row
  changes, the same as if the app had issued them.

### Decision

(b). This resolves the open question and applies proposal 12 in its second
form. The plan's "Foreign keys" row becomes "Plain references and all
actions, except as below".

### Spec

`immu_enable` and `immu_alter ADD COLUMN` check
`pragma_foreign_key_list(child)` and reject:

1. an `append_only` table with any `on_delete` or `on_update` in
   {`CASCADE`, `SET NULL`, `SET DEFAULT`}: "this action can only abort,
   because the table is append-only";
2. a `versioned` table whose FK `on_update` is one of those three and whose
   `from` columns include a key column.

**Phase 2 test (required before this ships).** Real `immu_record()` for all
six actions on a versioned child. Each must produce one immudb transaction
holding the parent's and the child's entries, a multi-level cascade, and
the two rejections above. Gate E only used a logging stub.

---

## 5. Types beyond the four (BOOLEAN, TIMESTAMP, UUID, JSON)

### Options

- (a) Out of v1.
- (b) In, through declared options (`"types": {"active": "BOOLEAN"}`).
- (c) Only BOOLEAN.

### Arguments

- Integration: the four types cover every STRICT column type, so nothing
  that is STRICT today needs more. With 1.5, a non-STRICT `BOOLEAN` or
  `DATETIME` column can already be ledgered as INTEGER or VARCHAR through
  `column_types`. That keeps the app's own representation, with no
  conversion surprises.
- Correctness and compatibility:
  - immudb encodes BOOLEAN as one byte, UUID as 16 bytes and TIMESTAMP as
    int64 **microseconds** (`catalog.go:1714-1860`, `TimeToInt64`).
  - JSON values are stored as marshalled text, and JSON columns cannot be
    indexed (`stmt.go:875-877`).
  - Mapping SQLite values into these needs conversions: ISO text or
    seconds or milliseconds to microseconds, time zones, text versus blob
    UUIDs, JSON canonical form. Every conversion is a place where the local
    row and the ledger value can disagree, and the audit would have to
    repeat each one.
  - None of these types is pinned by an immudb-generated vector yet
    (`tests/vectors/README.md` covers INTEGER, VARCHAR, FLOAT and BLOB
    only). By `CLAUDE.md`, vectors must come first.
- BOOLEAN (c) is the only one with no conversion ambiguity, but it buys
  nothing over `column_types: INTEGER` except a nicer type on the server.

### Decision

(a). This resolves the open question for v1. Revisit BOOLEAN first, with
vectors, if server-side users ask for it.

### Spec

An options key `types` is not recognised, so it fails with
`unknown option "types"`. `column_types` accepts only `INTEGER`, `FLOAT`,
`VARCHAR` and `BLOB`.

---

## 6. `immu_history` and `immu_audit`

### 6.1 `immu_history(table, pk)`

**Options.**

- (a) The plan's shape: `tx_id, ts, deleted` followed by the table's own
  columns.
- (b) A fixed long format: one row per version and column.
- (c) A fixed format with the row as JSON.

**Arguments.**

- A table-valued function is an eponymous virtual table. Its columns are
  declared in `xConnect`, before the arguments are known, so (a) cannot
  vary by table. Getting (a) needs one module per ledgered table, kept in
  step with `immu_enable`, `immu_alter` and other connections' catalog
  changes. That is a lot of moving parts for an inspection function.
- (c) loses types. SQLite's JSON rejects BLOBs, and REAL versus INTEGER
  blurs. (b) is lossless: values come back with their SQLite storage class,
  and a pivot (`max(value) FILTER (WHERE col_name = 'total')`) gives
  columns when wanted.
- Cost: one index range scan on `_immu_entries_key (key, tx_id)`, a join to
  `_immu_tx` for `ts`, and decoding by column id. That is O(versions).

**Decision.** (b). Plan change: the history row of the table of table-valued
functions.

**Spec.**

```
immu_history(table, pk)  -- hidden arguments
  columns: tx_id INTEGER, ts INTEGER, deleted INTEGER (0/1),
           col_id INTEGER, col_name TEXT, value ANY
```

- One row per (version, non-NULL column), oldest version first, then by
  `col_id`. NULL columns are absent, as in the immudb value.
- A version with no non-NULL columns is impossible, because key columns are
  never NULL.
- `col_name` is the name `_immu_columns` held at that `tx_id` (the plan's
  historical decoding rule). Ids of dropped columns are skipped, as
  immudb's decoder does.
- A deletion's row carries the row's last value with `deleted = 1`.
- `pk` is the value for a single-column key. For multi-column keys it is a
  JSON array in key order (`'["eu", 42]'`). The two cannot be confused,
  because the table's key column count decides how `pk` is read.
- Only versions under the table's current `table_id` are shown. The first
  version of a backfilled row is its backfill transaction, not its
  original insert time. A disabled table is an error.

### 6.2 `immu_audit([table])`

**Options.**

- (a) Full recomputation on every call, as the plan says.
- (b) Incremental from a stored checkpoint ("verified up to tx N").
- (c) Full by default, with an optional `since_tx` argument.

**Arguments.**

- Correctness: a checkpoint stored in the file can be changed by the same
  attacker the audit is looking for. Worse, an incremental audit never
  re-reads old entries, so editing an old entry's value (without touching
  the stored `Alh`) goes unnoticed. The full audit catches that by
  re-hashing. (b) is unsound for this purpose. (c) is sound only if the
  caller holds the checkpoint outside the file, which is what a dual proof
  against a trusted state already gives, at far less cost.
- Cost of (a) is linear: SHA-256 of every entry, `Eh` and `Alh` per
  transaction, rebuilding the tree, and re-encoding every live row with one
  index lookup for its latest entry. It runs as a maintenance job, not on
  the write path. Measure it in the Phase 2 benchmark; it has not been
  measured yet.
- Integration: one function with no state is the simplest.

**Decision.** (a). The optional `table` argument narrows only the row
checks. Chain checks are shared by all tables and always run in full.

**Spec.**

```
immu_audit([table])
  columns: check TEXT, table_name TEXT, pk TEXT, tx_id INTEGER, detail TEXT
```

- `pk` is rendered as an SQL literal, or a JSON array for multi-column
  keys.
- It never writes, and it is allowed inside a write transaction. The last
  transaction may then be unfinalized, and its `Eh`/`Alh` are computed on
  the fly the way publication does.
- Zero rows means clean.

| `check` | What is compared |
| --- | --- |
| `table_missing` | Enabled table no longer in `sqlite_schema` |
| `schema` | `pragma_table_xinfo` vs current `_immu_columns` (names, order, mapped types, key positions, NOT NULL), STRICT or the type mapping still valid, no generated columns, key collation BINARY. Catches `ALTER TABLE` that bypassed `immu_alter` |
| `trigger` | Each generated trigger exists and its `sqlite_schema.sql` equals the text the extension would generate now, byte for byte; no extra `_immu_*` trigger on the table |
| `catalog` | For every table id: the latest `CTL.TABLE`, `CTL.COLUMN` and `CTL.INDEX` entries in the ledger equal the encoding of `_immu_tables`/`_immu_columns` (including deletions for dropped columns and disabled tables); table ids dense from 1; column ids never reused |
| `row_missing_entry` | Live row whose key has no latest entry, or whose latest entry is a deletion. Suppressed for keys after a pending backfill cursor |
| `row_mismatch` | Re-encoded live row ≠ latest entry's value |
| `entry_without_row` | Latest entry for a key of an enabled table is not a deletion but the row is absent |
| `backfill_pending` | One row per table with a non-NULL cursor |
| `hvalue` | `sha256(value) ≠ hvalue` |
| `entry` | Key or value over the limits; an entry's `table_id` helper ≠ the id in its key; md other than empty or `00` |
| `idx` | `idx` of a finalized transaction is not `0..n−1` in key order (proposal 14) |
| `eh`, `alh` | Recomputed vs stored |
| `chain` | Ids dense; `n_entries` = count; `prev_alh` = previous `Alh` (genesis `sha256("")`); `bl_tx_id = tx_id − 1`; `bl_root` = tree root at `bl_tx_id` |
| `tree` | Every `_immu_nodes` row recomputed; no missing or extra nodes |
| `state` | Each `_immu_states` row: `alh` equals the transaction's; signature verifies under the pinned signer key when one is pinned |

Rows and entries are matched by decoding each latest-entry key to key
values and looking up the row. A merge join over both in key order is an
allowed optimization, because the two orders agree (1.4).

---

## 7. Proposals 5, 6 and 9

| Proposal | Decision | Reason |
| --- | --- | --- |
| 5. Transport is `ReplicateTx` streaming with `pkg/stream` framing, gRPC metadata options, a session, and `replica=true` | **Apply the factual part now** (the Transport section names it, as recorded in Gate A, A2 and A3). **Defer the shipper's form to the start of Phase 3** | It is a fact, not a choice, and the plan should not hide it. The form of the shipper (a separate Go program reading `immu_export_tx()`, or anything else) does not affect Phase 2, and it has a licensing angle that needs the owner (see "For the owner") |
| 6. Wording: key encoding with `0x80` marker, INTEGER as `v XOR 2^63`, VARCHAR padded to n plus length; signatures DER with a 65-byte uncompressed key and randomised; `BlTxID = tx_id − 1` a valid special case | **Apply** | Pinned by vectors and already implemented and tested in Phase 1 |
| 9. Failed statements also remove the transaction row | **Apply** (one more row in "Rollback, savepoints and crashes") | Observed in Gate C (C4), and already covered by the per-call row check that Phase 1 tests ("a failed statement") |

---

## 8. Other decisions Phase 2 needs

### 8.1 Multi-column primary keys: in v1, vectors first

- Integration: link tables and natural keys are common.
- Compatibility: immudb concatenates the encoded key values, each with its
  `0x80` marker, in key order. The `CTL.INDEX` value lists all key column
  ids, and `VerifyRow` loops over the key values (`pkg/client/sql.go:186-216`).
- Correctness: nothing in the contract depends on the key width.
- But no vector pins a multi-column key yet ("Not covered by Gate F"), so
  `spike/vectors` must first gain a table such as `PRIMARY KEY (region,
  id)` with `VARCHAR[8]` and `INTEGER`, inserted, updated and deleted.
  Phase 1's `immu_verifiable_sql_get` is single-column and needs extending.
- **BLOB keys** stay rejected, as the plan says. immudb encodes `BLOB[n]`
  keys exactly like `VARCHAR[n]` (`catalog.go:1462-1478`), and 16-byte BLOB
  UUID keys are common, so allowing them with `max_len` is a likely
  follow-up. It needs a vector first.

### 8.2 Collations

- Key columns: the collation comes from `pragma_index_xinfo` of the index
  with `origin = 'pk'` (`coll` column, `build/decisions/probe1.sql`
  tables `b`, `c`, `h`). A rowid alias has no such index and is an integer,
  so collation does not apply to it. No `sqlite_schema` parsing is needed.
  Anything other than `BINARY` is rejected.
- **Relax the plan's rule for `UNIQUE` columns (plan change).** v1 does not
  mirror secondary indexes or `UNIQUE` constraints into the immudb catalog,
  so immudb never compares those values, and `email TEXT UNIQUE COLLATE
  NOCASE` (very common) is harmless. `REPLACE` conflicts on such a
  constraint are recorded through `recursive_triggers` either way. If a
  later version mirrors secondary indexes, it mirrors only those with
  BINARY collation.
- Secondary indexes, `CHECK` constraints and defaults are local SQLite
  features. They are allowed and not written to the immudb catalog. After
  promotion the server enforces none of them. Document this.

### 8.3 Generated columns, STRICT and table kind

All are detected by pragmas, none by parsing:

- `pragma_table_list`: `type`, `strict`, `wr`.
- `pragma_table_xinfo.hidden`: 2 and 3 are generated; 1 occurs only in
  virtual tables, which are already rejected.

### 8.4 Names

immudb lower-cases every identifier, quoted or not (`embedded/sql/parser.go:428`,
`:446`). Identifiers are `[A-Za-z_][A-Za-z0-9_]*` (`:671-675`, `:755-757`),
and the column names `_rev`, `_tx_metadata` and `_diff_action` are reserved
(`stmt.go:62-76`).

**Spec.**

- The catalog stores the **ASCII lower-cased** SQLite name. SQLite names
  are ASCII case-insensitive, so no two columns can collide.
- A table or column name with any character outside the identifier set,
  including non-ASCII, is rejected with the reason "immudb identifiers are
  [A-Za-z_][A-Za-z0-9_]*". So is a reserved column name.
- `immu_verifiable_sql_get` emits the lower-cased names in
  `ColNamesById`/`ColIdsByName`, which is what `VerifyRow` matches on.
- Names that are immudb keywords are accepted; server-side SQL must quote
  them.

### 8.5 Key length

immudb refuses a primary-key insert whose **mapped** key
`02 'M.' tableID(4) indexID(4) ‖ pk ‖ pk` is longer than `MaxKeyLen` (1024)
(`stmt.go:1510-1513`). At `CREATE TABLE` it also refuses key columns whose
declared lengths add up to more than 1024 (`stmt.go:879-889`).

**Spec.** `immu_enable` computes `11 + 2·Σ enc_i`, where `enc_i = 9` for
INTEGER and `1 + max_len + 4` for VARCHAR, and rejects the table if that is
greater than `max_key_len`. A single VARCHAR key therefore allows
`max_len ≤ 501`. Without this check every row would fail at write time.

### 8.6 `trusted_schema`

With `PRAGMA trusted_schema = OFF`, a trigger that calls a function not
marked innocuous fails with `unsafe use of rec()`
(`build/decisions/trusted.c`). `immu_record()` must not be innocuous,
because it writes.

**Spec.** `immu_enable` rejects the call while `trusted_schema` is OFF on
its connection, with that reason. Other connections with it OFF fail
loudly on their first ledgered write. Document it as a requirement next to
`synchronous` and `recursive_triggers`.

### 8.7 Limits default (owner)

The plan and `IMMU_DEFAULT_MAX_VALUE_LEN` use 4,096 bytes for an encoded
row. That is the *embedded store's* default (`embedded/store/options.go:39`).
An immudb **server** creates databases with 32 MiB
(`pkg/server/db_options.go:135`, `:150`).

**Recommendation.** Keep 4,096 as the default until a replica test at a
larger value passes, and let `immu_init` options raise it. A 4 KB row cap
is the most likely integration surprise after STRICT, so this is worth
testing early in Phase 2. Neither the larger value nor
`max_entries > 1024` has been tested against a replica.

### 8.8 Exit test definition

"immudb's client row verification passes on immu-sqlite output" is made
concrete as follows:

1. **New immudb vectors** (from `spike/vectors`, regenerated by `make
   vectors`):
   - a multi-column key;
   - NOT NULL non-key columns;
   - `VARCHAR[n]` and `BLOB[n]` non-key columns;
   - `DROP TABLE`, followed by `CREATE TABLE` with the same name (table id
     counting);
   - ALTER on a table that has a NOT NULL column (the rename value keeps
     the flag).

   Every catalog entry `immu_enable`, `immu_alter` and `immu_disable` write
   is compared with them byte for byte.
2. **Gate-A style replication.** A test harness exports the committed
   transactions of a SQLite file built only through the public SQL API.
   That file includes enable with inline and chunked backfill, both modes,
   multi-column and VARCHAR keys, add, rename and drop, disable and
   re-enable of the same name, and FK cascades. The harness feeds the
   export to an unmodified immudb replica with integrity checks on. Then:
   - every `SELECT` on the replica equals the SQLite table;
   - the disabled table is gone;
   - restart and promotion work;
   - the real `client.VerifyRow` succeeds for every live row.
3. **Phase 1's checker.** `tests/immudb-verify` accepts
   `immu_verifiable_sql_get` output for multi-column keys and for tables
   changed by `immu_alter`.

### 8.9 Smaller points

- **Idempotent enable.** Apps run setup code on every start. Calling
  `immu_enable` on an enabled table with the same mode and the same
  effective options returns the existing `table_id` and writes nothing. A
  different mode or different options is an error. **Changing mode is not
  in v1**: the error names the disable-and-enable route.
- **Deleted rows in `immu_verifiable_sql_get`.** immudb's
  `VerifiableSQLGet` does not return deleted rows. `VerifyRow` hashes the
  entry without metadata (`pkg/client/sql.go:228`), so a deletion entry
  could never verify. The function therefore fails with "row is deleted"
  for a key whose latest entry is a deletion.
- **Primary-key updates** stay rejected in `versioned` mode (the plan's
  trigger), consistent with immudb.
- **Rows changed by a user's own triggers** are recorded by the generated
  triggers of each ledgered table they touch, in the same transaction
  (`recursive_triggers` is on).

---

## For the owner (needs a human decision)

1. **Licensing.** Unchanged and still open: implementing immudb's formats
   under Apache-2.0 is Codenotary's to judge. Phase 2 adds more immudb
   behaviour (catalog semantics, drop table, key-length rules). All of it
   was learned by reading and is pinned by vectors; nothing is copied into
   `src/`. Separately, a Phase 3 shipper that imports immudb's Go client
   would be BUSL-1.1 code shipped to users, unlike the spikes. That needs a
   licensing answer before the shipper's form is chosen (proposal 5).
2. **Plan changes to approve:**
   - non-STRICT tables with write-time type checks and `column_types`
     (1.5);
   - chunked backfill and `immu_backfill` (1.4);
   - `_immu_tables` gains `disabled_tx`, `options` and `backfill_after`,
     with partial name uniqueness and new protection exceptions (1.4, 3);
   - disable = immudb `DROP TABLE` (3);
   - FK actions allowed (4);
   - `immu_history` in long format (6.1);
   - the `UNIQUE` collation rule relaxed (8.2);
   - multi-column keys in v1 (8.1).
3. **Default row size** 4,096 vs the server's 32 MiB (8.7).
4. **AUTO_INCREMENT** deliberately not set (1.3). Post-promotion inserts
   must supply keys. Say so if that matters for the migration story.

## Commands run for this document

```
$ cd build/decisions && ../sqlite3-cli probe.db < probe1.sql   # pragmas: table_list, table_xinfo, index_list/xinfo, foreign_key_list
$ ../sqlite3-cli probe2.db < probe2.sql                        # non-STRICT values as triggers see them; NULL keys
$ ../sqlite3-cli p3.db < probe3.sql; ../sqlite3-cli p4.db < probe4.sql   # DROP/ADD COLUMN restrictions
$ cc -std=c99 -O1 -I../sqlite-amalgamation-3540100 nested.c ../sqlite3.o -o nested && ./nested
$ cc ... nested2.c ... && ./nested2                             # ALTER inside a function during a scan
$ cc ... trusted.c ... && ./trusted                             # trusted_schema = OFF
```

Key outputs:

- `nested`:
  - case 2 (autocommit, failure after DDL): `triggers=0 cat=NULL`;
  - case 3 (failure inside `BEGIN`, then `COMMIT`): `triggers=0 cat=NULL
    t_rows=1`;
  - case 5: `t_cols=id,b` after `DROP COLUMN` inside the function.
- `trusted`: `INSERT INTO t VALUES (2) -> unsafe use of rec()`.
- `probe3`/`probe4`:
  - refused: `error in table t after drop column: no such column: tck`,
    `error in index t_pi ...`, `error in view v ...`,
    `unknown column "f2" in foreign key definition`;
  - allowed: dropping `fk` (column-level `REFERENCES`), `ck`, `gen`, and
    `tr` (used by another table's trigger);
  - `Cannot add a NOT NULL column with default value NULL` on a non-empty
    table only; `cannot add a STORED column`.

Not tested here: anything against a running immudb server (drop-table
replication, larger limits, multi-column keys). Those are listed as Phase 2
work above.
