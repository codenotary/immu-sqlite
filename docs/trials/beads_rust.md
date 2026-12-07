<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Trial: immu-sqlite in beads_rust

2026-11-17. App: <https://github.com/Dicklesworthstone/beads_rust> (`br`, an
issue tracker), release tag `v0.7.6` (`ad4212f`). immu-sqlite at `b0ad482`,
release form from `make amalgamation loadable` (`build/dist/immu.dylib`,
version 0.1.0, format 1). macOS arm64. Nothing in `src/` changed, nothing
pushed, nothing filed upstream.

## Summary

**Second pass (2026-11-18), below:** `br` was ported to rusqlite with
`immu.c` compiled in. The full `br` workflow keeps the contract: 26 commands,
0 mismatches, audit clean. After app-side fixes (label rename, test helpers,
fsqlite-only WAL-index paths), `br`'s integration suite fails 11 more tests
with the ledger than without it: 8 hit immudb's 4,096-byte row or 1,024-entry
transaction limit, 2 are correct refusals of test setups, and 1 is probably
the port. Six concurrent `br` writers kept the head exactly equal to the
committed ledgered transactions, with the audit clean; an overnight soak
(6 hours, 6 writers, 168,782 commands) ended with 113,263 ledger
transactions, exactly equal to the committed ledgered SQLite transactions,
and a clean audit, check and integrity check at all 36 checks. Read the licence note in that section first.

First pass (2026-11-17):

- **beads_rust does not use C SQLite.** It uses FrankenSQLite (`fsqlite`
  0.4.10), a pure-Rust reimplementation of SQLite. There is no rusqlite, no
  sqlx, no `libsqlite3-sys`, no `load_extension` and no C ABI. Neither route
  in the brief (loadable extension through rusqlite, or compiling `immu.c`
  into the bundled SQLite) can put immu-sqlite inside `br` as shipped; the
  second pass swaps the engine. The extension
  needs the C SQLite API (`sqlite3_*`, `SQLITE_FCNTL_DATA_VERSION`, virtual
  tables), so a port to fsqlite's Rust scalar-function API is not possible
  without a different design.
- **The file format is compatible.** A `br`-created `beads.db` opens in C
  SQLite 3.54.1 and 3.46.0; `PRAGMA integrity_check` is `ok`.
- So the trial ran the extension on a copy of a real `br` database through
  **rusqlite 0.32.1 (bundled SQLite 3.46.0) + `load_extension`**, replaying
  `br`'s own write shapes. All 15 transactions behaved as the contract says,
  `immu_audit` and `immu_check` returned no rows and `integrity_check` was
  `ok`.
- **`br` refuses an enabled file, loudly.** Its schema contract rejects the
  extension's triggers (exit 7). Its write probe hits `no such function:
  immu_record`, so fail-closed also holds under a foreign engine.
- **`br doctor --repair` drops the ledger.** It rebuilds the database from
  JSONL. The rebuilt file has no `_immu_*` tables and lacks the rows that
  were written outside `br`. `br` keeps the old file under `.br_recovery/`,
  with the whole ledger intact. Only an external state (shipper or anchored
  state) would notice the rebuilt file.

Upstream `main` (`5ff9c29`) did not build: dependabot bumped
`fsqlite-error` to 0.5.0 while `fsqlite` 0.4.10 still uses 0.4.13, and
the build stops with 710 errors (`From<fsqlite::FrankenError>` not
implemented). The tag `v0.7.6` builds (`cargo build --release --bin br`,
4 min 13 s).

## How it was loaded

`br init` and `br create "baseline issue" -p 1` made a fresh workspace. A
copy of `.beads/` was then opened by the harness in
[`beads_rust/`](beads_rust/): a small rusqlite program (same rusqlite pin
as wrapper W6, `cargo build --offline --release`). The harness:

1. Loads the extension: `LoadExtensionGuard::new(&c)`, then
   `c.load_extension("build/dist/immu.dylib", None)`.
2. Calls `immu_init('beads')`.
3. Probes `immu_enable(t)` with no options on every table, each inside a
   savepoint that it rolls back.
4. Enables the set in [`enable.tsv`](beads_rust/enable.tsv).
5. Runs the blocks in [`workflow.sql`](beads_rust/workflow.sql), one SQLite
   transaction each, and compares the growth of `immu_head()` with the
   expected growth.
6. Runs `immu_audit`, `immu_check` and `PRAGMA integrity_check`.

```
cargo build --offline --release        # in docs/trials/beads_rust
target/release/beads-immu-trial build/dist/immu.dylib <copy>/beads.db enable.tsv workflow.sql
```

The full output is in [`beads_rust/run.txt`](beads_rust/run.txt). The run
reported `sqlite_version=3.46.0`, `journal_mode=wal` (as `br` left the file)
and exited 0.

## Tables: accepted and refused

Probe with no options. All 17 tables are refused, and each message lists
every reason at once:

| Table | Reason(s) given by `immu_enable` |
| --- | --- |
| issues | TEXT key `id` needs `max_len`; 7 `DATETIME` columns have no immudb mapping (`column_types`) |
| dependencies | TEXT keys `issue_id`, `depends_on_id`, `type` need `max_len`; `created_at` DATETIME |
| labels | TEXT keys `issue_id`, `label` need `max_len` |
| comments, events | `created_at` DATETIME |
| config, metadata | no declared PRIMARY KEY (`br` deliberately has none: "the current storage engine does not reliably maintain unique autoindexes") |
| dirty_issues, export_hashes, close_metadata, capacity_occupancy, child_counters, blocked_issues_cache | TEXT key needs `max_len`; DATETIME column(s) |
| capacity_exemptions, gate_results | 3 TEXT keys need `max_len`; DATETIME column(s) |
| capacity_exemption_history, gate_result_history | DATETIME column(s) |

With options (`br` stores DATETIME as RFC 3339 text, so `VARCHAR`), all five
main tables are accepted in `versioned` mode:

```
ENABLED issues (versioned, {"max_len":{"id":64},"column_types":{"created_at":"VARCHAR",...7 columns}}): table_id 1, head 0 -> 1
ENABLED dependencies (versioned, {"max_len":{"issue_id":64,"depends_on_id":64,"type":32},"column_types":{"created_at":"VARCHAR"}}): table_id 2, head 1 -> 2
ENABLED labels (versioned, {"max_len":{"issue_id":64,"label":128}}): table_id 3, head 2 -> 3
ENABLED comments (versioned, {"column_types":{"created_at":"VARCHAR"}}): table_id 4, head 3 -> 4
ENABLED events (versioned, {"column_types":{"created_at":"VARCHAR"}}): table_id 5, head 4 -> 5
```

`issues` backfilled the existing `br` issue in its enable transaction
(tx 1 holds 42 entries: the catalog and one row). Other details of the
schema were accepted: `CHECK` constraints, partial indexes,
`AUTOINCREMENT` (`comments`, `events`), `DEFAULT CURRENT_TIMESTAMP`, and
`ON DELETE CASCADE` children. `config` and `metadata` stay unledgered unless
`br` gives them a primary key.

## Workflow results

Statement shapes are taken from `br`'s `mutate()`, `create_issue`,
`update_issue`, close, dependency, label and comment paths:
`PRAGMA foreign_keys = OFF; BEGIN IMMEDIATE; ...; COMMIT`, with events and
`dirty_issues` written in the same transaction, and labels replaced by
DELETE + INSERT.

```
ok   create tr-1 (issues + events + dirty_issues): head 5 -> 6 (expected +1)
ok   create tr-2: head 6 -> 7 (expected +1)
ok   dependency tr-2 blocked by tr-1: head 7 -> 8 (expected +1)
ok   label + comment: head 8 -> 9 (expected +1)
ok   claim tr-1 (status in_progress, same row updated twice in one tx): head 9 -> 10 (expected +1)
ok   rolled-back update leaves no ledger tx: head 10 -> 10 (expected +0)
ok   write only to a table that is not ledgered (dirty_issues): head 10 -> 10 (expected +0)
ok   savepoint rolled back inside a committed tx: head 10 -> 11 (expected +1)
ok   close tr-1: head 11 -> 12 (expected +1)
ok   br's label replace pattern (DELETE + INSERT of the same key): head 12 -> 13 (expected +1)
ok   autocommit single statement: head 13 -> 14 (expected +1)
ok   CHECK constraint failure (closed without closed_at) aborts, no ledger tx: head 14 -> 14 (expected +0) error: CHECK constraint failed: ...
ok   issue id longer than max_len is refused by the extension: head 14 -> 14 (expected +0) error: immu: issues.id: text longer than the column's maximum length
ok   column default CURRENT_TIMESTAMP (created_at omitted): head 14 -> 15 (expected +1)
ok   delete tr-3 with foreign_keys ON: cascade fires child triggers: head 15 -> 16 (expected +1)

immu_audit rows: 0
immu_check rows: 0
PRAGMA integrity_check: ok
final head 16 ; _immu_tx rows 16
workflow blocks: 15 ok, 0 failed
```

16 ledger transactions: 5 enables and 11 committed SQLite transactions that
touched ledgered tables. The rollback, the CHECK failure, the over-long key
and the write to an unledgered table added none. The last transaction holds
2 entries, both deletions: `issues` tr-3, and `labels` (tr-3, gone). The
label was inserted and cascade-deleted in the same transaction, so one entry
holds its final state.

## `br` against the enabled file

The enabled copy was put back as a project's `.beads/`. Commands as run, in
scratch workspaces:

```
$ br list            -> exit 7
Error: Configuration error: schema application refused: persistent trigger "_immu_tx_bu" is outside the canonical schema contract
$ br create "written by br"   -> exit 7, same message
$ br doctor
ERROR db.write_probe: Rollback-only issue write failed: no such function: immu_record
$ br doctor --repair  -> exit 2
Repairing: rebuilding DB from JSONL...
Database reconstruction complete: imported 1, skipped 0
Warning: History NOT fully preserved: could not open the pre-repair database ...
```

After the repair, the live `beads.db` has 0 `_immu_*` objects and only the
issue that was in `issues.jsonl`; tr-1 and tr-2, written by the harness, are
gone. `.br_recovery/beads.db.<ts>.bak` (with its `-wal`) still holds all 45
`_immu_*` objects and 16 `_immu_tx` rows, and its `integrity_check` is `ok`.

## Friction for a Rust user

1. **The engine is the blocker.** Rust apps on fsqlite, or on another
   pure-Rust or non-C engine such as limbo/turso, cannot use immu-sqlite. A
   beads user would need `br` to move to rusqlite, or a separate
   C-SQLite process to own the ledgered writes. Neither is a small change.
2. **No Rust crate.** The user has to find `immu.dylib`, turn on rusqlite's
   `load_extension` feature and write an `unsafe` `LoadExtensionGuard` block.
   The compiled-in route needs a `build.rs` (`cc`, `-DSQLITE_CORE`,
   `DEP_SQLITE3_INCLUDE`), a direct `libsqlite3-sys` dependency for that
   variable, and one `unsafe` call to `immu_register`; see the second pass. A thin `immu-sqlite` crate that does
   either would remove this.
3. **The version floor was not a problem.** rusqlite 0.32.1 bundles SQLite
   3.46.0, above the 3.37.0 floor; current rusqlite bundles newer versions.
   `immu_version()` reported `"sqlite":"3.46.0"`.
4. **Option boilerplate for typical schemas.** Every TEXT key needs
   `max_len`, and every `DATETIME` column needs `column_types`: 7 entries
   for `issues` alone. The refusal messages are clear and name every
   problem at once. One snag: on a table with several TEXT key columns, the
   message suggests one example call per column, each with a single
   `max_len` entry, so pasting the first suggestion fails again on the next
   column. A combined example would help. This is the message text only,
   not a bug.
5. **Apps that police their own schema.** `br` refuses unknown triggers.
   Its recovery path rebuilds from an export, which drops the ledger
   silently; only an anchored state catches that. Apps with JSONL, export or
   VACUUM-into-new-file recovery need to know this before enabling.

No extension bug was found.

## Second pass (2026-11-18): compiled-in route, `br` on C SQLite

**Licence note, read first.** beads_rust is MIT with a rider. The rider
grants no rights to OpenAI, Anthropic or anyone acting for them. It defines
"use" to include modifying, executing, testing and analysing the software
and derivative works, and it forbids giving derivative works to those
parties. This pass was run by an Anthropic model on the owner's behalf. The
rider was read only after the work below was done. The modified `br`
source therefore stays in the local clone (branch `immu-rusqlite`, staged,
not committed) and is **not** copied into this repository. Whether this
trial and its artefacts may be kept is the owner's decision.

### How it was built

`br`'s storage layer talks to the database only through one module,
`src/franken_sync.rs`: a `Connection` with execute, query, prepare and
close methods over fsqlite's `SqliteValue`, `Row` and `FrankenError`. That
module was replaced by one of the same shape over rusqlite 0.32.1 (`bundled`
3.46.0, `hooks`); fsqlite's value and error types were kept as plain data.
`build.rs` compiles `build/dist/immu.c` with `-DSQLITE_CORE` against the
`libsqlite3-sys` bundled header (`DEP_SQLITE3_INCLUDE`). Each new connection
calls `immu_register()` on `rusqlite::Connection::handle()`. No
`load_extension`, no `.dylib`: this is the compiled-in route. Rust friction
here: br denies `unsafe_code`, so the one FFI call needs a scoped
`#[allow(unsafe_code)]`.

`br` then needed three changes of its own before it could run on a ledgered
file. Each one first failed loudly:

| `br` behaviour | What happened | Change |
| --- | --- | --- |
| Refuses any persistent trigger (2 checks in `schema.rs`) | `schema application refused: persistent trigger "_immu_tx_bu" ...` | exclude `_immu_%` triggers |
| `PRAGMA synchronous = NORMAL` on every connection | `immu: ledgered writes require PRAGMA synchronous = FULL or EXTRA ...` | set `FULL` |
| `br label rename` runs `UPDATE labels SET label = …` (a key column) | `immu: primary key change not supported` | insert the new key, delete the old one, in the same transaction |
| fsqlite WAL-index recovery (private snapshot when `-shm` is missing or stale, startup recovery) still ran on a C SQLite file | under 4–6 concurrent writers: `WAL-index recovery refuses hard-linked files` | switched off in the port; C SQLite rebuilds its own `-shm` |
| (instrumentation, opt-in) | — | `BR_TRIAL_TXLOG`: update/commit/rollback hooks log each committed write transaction and the user tables it changed |

Four test helpers that snapshot every table (`e2e_errors`, `e2e_labels`,
`e2e_mcp_protocol`, `e2e_schema_migration_upgrade`) now skip `_immu_*`
tables. The ledger is not app state, and its `WITHOUT ROWID` tables cannot
be read `ORDER BY rowid`.

`br` already turns off auto-checkpointing (`wal_autocheckpoint = 0`) and
checkpoints with PASSIVE itself, as the operating notes recommend.

### `br` end to end

[`beads_rust/e2e.sh`](beads_rust/e2e.sh) creates a fresh workspace, makes
one issue, and enables the five tables with
[`immu-sql`](beads_rust/src/bin/immu-sql.rs). It then runs 26 `br`
commands. After each command it compares the ledger growth with the number
of committed SQLite transactions that changed a ledgered table, taken from
the commit log. Output: [`beads_rust/e2e.txt`](beads_rust/e2e.txt).

```
ok       rc=0  head   5 -> 6   ledgered-commits=1  br q Ledger the tracker -p 1
ok       rc=0  head   6 -> 7   ledgered-commits=1  br create Blocked follow-up -p 2 -t feature -d needs the ledger first
...      (create epic and child, dep add/remove, label add/remove, comments add,
          update status/assignee/priority/title, defer, undefer, close, reopen,
          close, delete: each +1, each matching)
ok       rc=0  head  22 -> 23  ledgered-commits=1  br delete e2e4-y8n --reason no longer needed --force
ok       rc=0  head  23 -> 23  ledgered-commits=0  br sync --flush-only
...      (list, ready, show, blocked, stats, search, doctor: +0)
immu_audit rows|0
immu_check rows|0
ok
head|23|tx rows|23
commands: 26, contract mismatches: 0
```

Each `br` write command commits 2 or 3 SQLite transactions. Exactly one of
them changes ledgered tables; the others change `metadata`, `dirty_issues`,
`export_hashes` and `blocked_issues_cache`. The commit log is in
[`beads_rust/e2e-txlog.tsv`](beads_rust/e2e-txlog.tsv). `br doctor` reports
`HEALTH workspace: healthy`.

Tamper check on a copy of that file:
- Editing an issue with Apple's `/usr/bin/sqlite3`, which has no extension,
  fails: `no such function: immu_record`.
- After dropping the triggers by hand, editing a title and deleting a label,
  `immu_audit` reports `trigger ... is missing`, `row_mismatch issues
  'e2e4-55d' ... title` and `entry_without_row labels`. `immu_check` reports
  `missing_trigger` with the re-enable command.

### `br`'s own test suite

The 188 integration test binaries were run twice with
`cargo test --release --test '*' --no-fail-fast`. The library's unit tests
were not run, because they test fsqlite internals of the bridge.

1. **Port only:** the rusqlite build, with no ledger.
2. **Port with ledger:** the same build with feature `immu_auto`. Every
   writable connection that finds br's schema and no ledger creates one:
   `immu_init` and the five `immu_enable` calls in one `BEGIN IMMEDIATE`
   transaction, which makes one ledger transaction.

| Run | Passed | Failed | Ignored |
| --- | --- | --- | --- |
| 1, port only | 24,166 | 192 | 102 |
| 2, port with ledger | 24,140 | 218 | 102 |

Every test that failed in run 1 also failed in run 2. Run 1's failures are
in fsqlite-specific areas: WAL-index recovery (`repro_507_recovery`, 28),
JSONL import and repair (`jsonl_import_export`, 23), and doctor repair and
locking. They come from the port, not the ledger, and were not investigated
further. Upstream v0.7.6 on fsqlite was not run as a baseline. In both runs,
one `br doctor --repair` child spun at 100 % CPU and was killed after 3 to
9 minutes: a hang in the port.

The 26 tests that fail only with the ledger, by cause:

| Cause | Tests | Message |
| --- | --- | --- |
| Row over immudb's 4,096-byte value limit (long description, comment or wide columns) | 4: `e2e_comments_long_text`, `e2e_parallel_writes_preserve_large_description_and_freelist`, `list_fields_…`, `search_fields_…` | `immu: issues: encoded row is 15337 bytes, over the limit of 4096` |
| Transaction over 1,024 entries (bulk import of 2,000 issues, auto-import) | 4: `bulk_two_thousand_issue_input`, `restored_export_no_op_import_…`, 2 × `e2e_noop_auto_import_…` | `immu: transaction would exceed 1024 entries; commit smaller transactions` |
| `br label rename` updates the key column `labels.label` | 2: `e2e_label_rename`, `e2e_harness_label_rename_fresh` | `immu: primary key change not supported` |
| A test lowers `synchronous` itself | 1: `direct_sqlite_profile_marks_bypassed_sync_health` | `immu: ledgered writes require PRAGMA synchronous = FULL ...` |
| A test stores a non-text value in `issues.notes` | 1: `startup_auto_recovery_refuses_unrepresentable_dirty_notes` | `immu: issues.notes: VARCHAR column holds a non-text value` |
| Test helper reads every table `ORDER BY rowid`; the ledger's `WITHOUT ROWID` tables have none | 11: 6 in `e2e_errors`, 5 in `e2e_labels` | `no such column: rowid in SELECT * FROM "_immu_columns" ORDER BY rowid` |
| Migration test compares every table before and after (`_immu_meta` changed) | 2: `e2e_migrate_schema_upgrades_real_schema15/16_database` | assertion |
| Flaky under contention | 1: `e2e_actor_oriented_command_families_…` | `WAL-index recovery refuses hard-linked files`; passed 3 of 3 alone |

All of these fail loudly, and none is an extension bug. The first three are
real limits for `br` users: long issue text, bulk imports and label renames
do not work on ledgered tables as they stand. The 4,096-byte and 1,024-entry
limits are immudb's defaults, kept so a replica accepts the data.

**After the fixes above (overnight run, 2026-11-18).** An upstream baseline
was added: unmodified `br` v0.7.6 on fsqlite, run in its own worktree on the
same machine.

| Run | Passed | Failed | Ignored |
| --- | --- | --- | --- |
| Upstream v0.7.6 (fsqlite) | 24,197 | 159 | 102 |
| Port only, before the fixes (run 1) | 24,166 | 192 | 102 |
| Port with ledger, after the fixes | 24,157 | 201 | 102 |
| Port only, after the fixes | 24,167 | 191 | 102 |

- **Upstream fails 159 tests on this machine.** Python 3.9 lacks `tomllib`
  and `hashlib.file_digest`. macOS temp paths run through the `/var`
  symlink, which br's JSONL path checks refuse. One test,
  `e2e_structured_error_ambiguous_id`, is broken itself: it takes "w" from
  the dashed workspace prefix as its ambiguous prefix.
- **Upstream `br doctor --repair` hangs too.** It spun at 100 % CPU and the
  watchdog killed it after 3 minutes. The hang is upstream behaviour on this
  machine, not caused by the port.
- **The port adds 34 failures to upstream (run 1).** Nearly all are fsqlite
  recovery tests with nothing to test on C SQLite: `e2e_legacy_wal_index`
  (6), `repro_507_recovery` (4), torn WAL, schema heal, doctor.

With the ledger, 11 tests now fail that passed in port run 1. There were 26
before the fixes; 18 tests that failed with the ledger before now pass.

| Cause | Tests |
| --- | --- |
| Row over 4,096 bytes | 4 (`e2e_comments_long_text`, `e2e_parallel_writes_preserve_large_description_and_freelist`, `list_fields_…`, `search_fields_…`) |
| Transaction over 1,024 entries | 4 (`bulk_two_thousand_issue_input`, `restored_export_no_op_import_…`, 2 × `e2e_noop_auto_import_…`) |
| Test lowers `synchronous` | 1 |
| Test stores a non-text value in `issues.notes` | 1 (correct refusal) |
| `refused_automatic_recovery_keeps_one_snapshot_per_incident` (`e2e_torn_wal_startup`): "fixture must be refused" | 1, but it also fails in the port-only run after the fixes: caused by the WAL-index change, not the ledger |

Measured against the port-only run after the fixes, exactly **10** tests
fail only because of the ledger: the 8 size-limit tests and the 2 test
setups the extension correctly refuses. The port itself fails 33 tests more
than upstream, nearly all fsqlite recovery tests (legacy WAL index, #507
recovery, torn WAL, schema heal, doctor). So with the label rename and the
test-helper fixes in place, only immudb's two size limits remain as
ledger-only failures in `br`'s own tests. Both are
fixed in the extension today; `docs/plan-changes.md` already proposes an
`immu_init` option for `max_value_len`.

**Schema migration behind the ledger.** Done by hand on the schema-15
fixture. `br doctor migrate-schema apply` adds `issues.prerequisites` with
`ALTER TABLE` and rebuilds `dependencies`, bypassing `immu_alter`:
- `immu_audit` reports `table has 39 columns, the ledger 38` and the three
  missing `dependencies` triggers. `immu_check` reports `schema_drift` and
  `missing_trigger`.
- `br create` still succeeds and grows the head. The new column is not
  recorded.
- `immu_state` and `immu_export_tx` refuse: `immu: publication refused:
  issues has the columns ...`.

This is what the plan specifies (Publication, plan-changes 39). For an app
that migrates its own schema, it means every upgrade needs an operator step
(`immu_alter`, or disable and enable again), or the app's migrator must call
`immu_alter`.

### Concurrent writers (soak)

[`beads_rust/soak.sh`](beads_rust/soak.sh) runs W `br` processes against
one ledgered workspace for a set time, with a random mix: create, update
status, close, reopen, label add and remove, comment, dependency add and
remove, retitle, list. It runs `immu_audit`, `immu_check` and
`integrity_check` periodically. At the end it requires the ledger head to
equal the enable transactions plus the committed SQLite transactions that
changed a ledgered table (from the commit log).

Smoke run (3 minutes, 6 writers, after the fixes):

```
writer 1: ops=329 ok=311 busy=10 other=8   (writers 2-6 alike)
07:52:09 final head=1357 expected=1357 audit_rows=0 check_rows=0 integrity=ok issues=539
```

All failed operations were `br`'s own validations: claiming or closing an
issue an open issue blocks, an issue already closed, an issue that cannot
depend on itself, a dependency cycle. The script's "busy" column counts
them too, because its pattern `locked` matches "blocked"; there was no lock
contention. Periodic checks taken while writers run can be off by one,
because the head and the log are read at different moments. The final check
is exact.

**Overnight soak (2026-11-18, 09:38–15:39):** log in [`beads_rust/soak-overnight.log`](beads_rust/soak-overnight.log). 6 hours, 6 writers, a check
every 10 minutes (36 checks).

```
writer 1: ops=28116 ok=26993 busy=830 other=293   (writers 2-6 alike)
15:39:30 final head=113263 expected=113263 audit_rows=0 check_rows=0 integrity=ok issues=41983
```

- 168,782 `br` commands ran, and 162,229 succeeded. Every failure was a
  `br` validation: 2,578 `Validation failed`, mostly claiming a blocked
  issue; 2,206 closes skipped because of open blockers; 1,753 issues already
  closed; 16 cycle or self-dependency refusals. None was a database or
  extension error.
- Final state: 41,983 issues, 11,834 labels, 12,541 comments, 12,687
  dependencies, 133,800 events, 284,996 ledger entries.
- **113,263 ledger transactions, equal to the committed SQLite
  transactions that changed a ledgered table.** `immu_audit`, `immu_check`
  and `integrity_check` were clean at all 36 checks and at the end. The
  periodic checks differed by at most 1, from the read timing.
- Throughput fell from about 730 to about 190 ledger transactions a minute
  as the file grew. That fall comes from `br`, not from the ledger. See
  "Why throughput fell" below.

**Second overnight soak (2026-11-18 19:19 to 2026-11-19 01:20):** log in [`beads_rust/soak-overnight2.log`](beads_rust/soak-overnight2.log). The
same script, binaries and settings: 6 hours, 6 writers, and a check every
10 minutes (36 checks). It ran under `caffeinate -i`. Another session's
overnight job ran on the same machine at the same time, so the throughput
figures here cannot be compared with the first night's.

```
writer 1: ops=25368 ok=24392 busy=707 other=269   (writers 2-6 alike)
01:20:41 final head=102198 expected=102198 audit_rows=0 check_rows=0 integrity=ok issues=38069
```

- 152,121 `br` commands ran, and 146,224 succeeded. The 5,897 failures
  were all `br` validations:
  - 2,325 `Validation failed`, mostly claiming a blocked issue;
  - 2,000 closes skipped because of open blockers;
  - 1,552 issues already closed;
  - 20 cycle or self-dependency refusals.

  None was a database or extension error.
- Final state: 38,069 issues, 10,546 labels, 11,438 comments, 11,452
  dependencies, 120,703 events, 257,064 ledger entries.
- **102,198 ledger transactions, equal to the committed SQLite transactions
  that changed a ledgered table.** `immu_audit`, `immu_check` and
  `integrity_check` were clean at all 36 checks and at the end. The periodic
  checks differed by at most 1.
- Ledger transactions a minute were about 720 in the first 20 minutes, 320
  after an hour, and 200 to 235 from the second hour on. That is the same
  pattern as the first night, explained below.

#### Why throughput fell

After every write, `br` rewrites its whole JSONL export (`issues.jsonl`,
16 MB at the end of the soak). It also serialises writers behind its own
write lock. So the cost of each write grows with the number of issues, and
six writers queue behind each other.

[`beads_rust/time.sh`](beads_rust/time.sh) times single `br` commands (one
writer, median of 15) on copies of a workspace:

- with the ledger on (`led`), or with `immu_disable` run on all five tables
  (`noled`), which drops the capture triggers;
- with `br`'s auto-flush on, or with `--no-auto-flush`.

| Workspace | Mode | `q` | `update` | `label add` | `comments add` | `list --json` |
| --- | --- | --- | --- | --- | --- | --- |
| End of soak, 42k issues, `led` | flush | 306 ms | 304 ms | 304 ms | 305 ms | 164 ms |
| End of soak, 42k issues, `led` | no flush | 24 ms | 14 ms | 15 ms | 15 ms | 163 ms |
| End of soak, 42k issues, `noled` | flush | 306 ms | 303 ms | 304 ms | 303 ms | 163 ms |
| End of soak, 42k issues, `noled` | no flush | 22 ms | 14 ms | 14 ms | 14 ms | 163 ms |
| Fresh, 4k issues, `led` | flush | 49 ms | 49 ms | 50 ms | 49 ms | 27 ms |
| Fresh, 4k issues, `led` | no flush | 15 ms | 14 ms | 14 ms | 14 ms | 27 ms |

- **The ledger's cost does not grow with the file.** At 113,263 ledger
  transactions and 285k entries it adds 0 to 2 ms a write, which is within
  run-to-run noise. Writes with no flush take 14–15 ms at 4k issues and at
  42k issues, ledger on or off.
- **The JSONL flush accounts for the slowdown.** Over a write with no
  flush, it adds about 35 ms at 4k issues and about 290 ms at 42k issues,
  roughly in proportion to the issue count. With writes serialised, about
  300 ms a write gives about 200 writes a minute. That matches the 190 seen
  at the end of the soak.
- Not measured: whether the periodic audit, which reads the whole file,
  delayed writers while it ran. The single-writer timings above ran with no
  audit running.

**Third overnight soak, without the JSONL flush (2026-11-19 20:00 to
2026-11-20 02:03):** log in
[`beads_rust/soak-overnight3.log`](beads_rust/soak-overnight3.log). The
same script and settings, but every `br` command ran with
`--no-auto-flush`. A wrapper script added the flag; the soak script did not
change. Without the flush, `br` writes several times faster, so this night
puts more load on the ledger.

```
writer 1: ops=90628 ok=84933 busy=2763 other=2932   (writers 2-6 alike)
02:03:20 final head=364224 expected=364224 audit_rows=0 check_rows=0 integrity=ok issues=135967
```

- **364,224 ledger transactions, equal to the committed SQLite transactions
  that changed a ledgered table.** `immu_audit`, `immu_check` and
  `integrity_check` were clean at all 37 checks and at the end. The periodic
  checks differed by at most 8, from the read timing at the higher rate.
- Final state: 135,967 issues, 37,908 labels, 40,696 comments, 41,044
  dependencies, 429,078 events, 915,539 ledger entries, and an 823 MB file.
- Ledger transactions a minute: about 1,800 in the first 20 minutes, 1,340
  after 70 minutes, 1,010 after 2 hours, and 760 after 5 hours. The file
  grew 3.6 times as large as on the first night. `list --json` slows as the
  number of issues grows (164 ms at 42k issues, see the table above). This
  fall was not split further.
- 543,704 `br` commands ran, and 509,699 succeeded. Of the 34,005 failures:
  - 21,982 were `br` validations: 8,749 `Validation failed`, 7,675 closes
    skipped because of open blockers, 5,530 issues already closed, and 28
    cycle or self-dependency refusals;
  - **12,023 were `br list --json` failing with
    `DATABASE_ERROR: database disk image is malformed`** (exit code 2). The
    soak script printed an empty reason for these, because `list` writes
    its JSON error to stdout and the script discarded stdout. They began
    about 10 minutes into the run and kept up at about 2,000 to 2,400 an
    hour.

#### The `list` failures come from the port, not the ledger

These failures were investigated after the run, on copies of the final file,
with 3 `br q` writers running against 3 `br list --json` loops for 25 to 30
seconds each:

| Reader | Ledger | Failures |
| --- | --- | --- |
| `br list --json` | on | 253–255 |
| `br list --json` | off (`immu_disable` on all five tables) | 129 |
| `br list --json --no-auto-import` | off | 30 or more |
| `br show <id> --json` | off | 0 |
| `sqlite3` CLI, 3.54.0, read-write open | on | 0 of 1,520 reads |
| `ro-read`: rusqlite, bundled SQLite 3.46.0, read-only or read-write, immu loaded or not | on | 0 of about 270 reads |

The "30 or more" figure is a lower bound, because the readers overwrote one
another's capture files.

- **The failures come from SQLite itself, not from `br`'s code.** With the
  port's error trace switched on (`BR_TRIAL_SQLERR`, local only), every
  failure was SQLite returning `SQLITE_CORRUPT` on a plain autocommit
  `SELECT` with a full scan:
  - `SELECT issue_id, label FROM labels ORDER BY issue_id, label`;
  - the full `SELECT id, content_hash, … FROM issues`.

  The file on disk was never damaged. `integrity_check` was clean at all 37
  checks, and other C SQLite readers of the same file at the same moment
  saw no error.
- **The ledger is not the cause.** The failures occur with the ledger
  disabled. A reader that is not `br`, with immu-sqlite loaded or not, does
  not fail.
- **Likely mechanism: POSIX advisory locks.** On Unix, closing any file
  descriptor to a file drops every POSIX lock the process holds on that
  file. If a process opens and closes the `-shm` file while one of its
  SQLite connections is open, that connection loses its shared-memory
  locks. Another process can then reset the WAL index under it.

  `ro-read` reproduces this (see
  [`beads_rust/src/bin/ro-read.rs`](beads_rust/src/bin/ro-read.rs), sixth
  argument). After connecting, it opens and closes `beads.db-shm` with
  `std::fs`. Under the same writers it died with `SIGBUS` (exit 138) in both
  read-only and read-write mode. Opening and closing the main file or the
  `-wal` the same way caused no error in 13,000 reads each.
- **Where `br` does this is not pinned down.** `br`'s read path inspects the
  database family directly in several places. Examples: the header peek in
  `open_current_read_only_inner`, the WAL-index checks, the sidecar mode
  checks, and the opener lease. FrankenSQLite does not use C SQLite's POSIX
  locks, so upstream `br` is not exposed to this. In C SQLite it is the
  hazard SQLite's "How To Corrupt An SQLite Database File" page describes
  in section 2.2.

  Pinning down the call would mean tracing file opens inside `br`, which
  needs root on macOS. That was not done.
- **Writes were not affected:** the contract held and every check was clean.
  Why the first two nights had no such failures was not tested. With the
  flush, writes ran about 6 times slower, so fewer checkpoints and WAL
  resets overlapped a `list`.
- **For immu-sqlite:** no bug was found. A host that touches the database
  family's files from inside the process while a C SQLite connection is
  open can make its own readers fail. This holds with or without the
  extension. A port of `br` to C SQLite would have to remove those direct
  file accesses or keep them out of processes that hold a connection.

The end-to-end script ran again after the fixes: 26 commands, 0 contract
mismatches.

## Not tested

- `br`'s library unit tests.
- Proofs, signed states, export and shipping on a `br` database. The
  wrappers matrix covers rusqlite there (`make wrappers`, W6).
- Linux; only macOS arm64 was used.
