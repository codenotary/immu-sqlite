<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# immu-sqlite

**Tamper-evident SQLite tables, with immudb's proofs.** Keep your schema and
your queries. Load one extension, name the tables that matter, and every
committed change to them is hashed, chained and provable.

[![CI](https://github.com/codenotary/immu-sqlite/actions/workflows/ci.yml/badge.svg)](https://github.com/codenotary/immu-sqlite/actions/workflows/ci.yml)
![status: preview 0.1.0](https://img.shields.io/badge/status-preview%200.1.0-orange)
![licence: AGPL-3.0-only](https://img.shields.io/badge/licence-AGPL--3.0--only-blue)
![C99, no dependencies](https://img.shields.io/badge/C99-no%20dependencies-brightgreen)

[Try it](#try-it-in-a-minute) · [Get it](#get-it) ·
[Quick start](#quick-start) ·
[Agent guide](#ai-agent-implementation-guide) ·
[Performance](#performance) · [Limits](#requirements-and-limits) ·
[Licence](#licence)

A SQLite extension that makes selected tables tamper-evident and
immudb wire compatible. Every committed SQLite transaction on a ledgered table
becomes exactly one immudb transaction, with immudb's proofs. Design:
`docs/plan.md`.

**Using a coding agent?** Point it at the
[AI agent implementation guide](#ai-agent-implementation-guide): eleven
steps from an existing SQLite application to verified proofs, each with its
check.

**Status:** preview (0.1.0). No package is published to npm or PyPI yet;
build from source. Phases 1 to 5 of the plan are implemented and tested.
The release checks are not finished: fuzzing, the tamper scripts, the
security review and the 24-hour soak have not run
(`docs/phase6-release.md`). Do not rely on it in production yet.
Licence: AGPL-3.0-only, or a commercial licence from Codenotary.

![How immu-sqlite works inside SQLite: generated triggers call immu_record, which stores each row version as an immudb entry in shadow tables of the same file, committed in the same transaction](docs/how-it-works.svg)

What you get, on top of an unchanged SQLite schema and unchanged queries:

- **Tamper evidence:** every committed transaction on a ledgered table is
  hashed into immudb's transaction format (byte-identical to immudb, pinned
  by vectors generated with immudb itself); `immu_audit` checks the whole
  file.
- **Proofs:** signed states, inclusion and consistency proofs for rows and
  transactions, verifiable in SQL or with the standalone C verifier.
- **Current-value and absence proofs** (opt-in index,
  `immu_init('appdb', '{"index": true}')`): prove that a row is the latest
  version, or that a key was never written. immudb has neither.
- **Replication to immudb:** `immu-ship` (`ship/`) feeds an immudb replica
  with the same transactions, so immudb's own clients verify them.

## Try it in a minute

Build the extension (a C99 compiler and `make`; about 10 seconds). This
fetches the pinned SQLite source and builds `build/dist/immu.so`
(`immu.dylib` on macOS):

```sh
git clone https://github.com/codenotary/immu-sqlite && cd immu-sqlite
make sqlite && make loadable
cd build/dist
```

Make a table tamper-evident and write to it:

```
$ sqlite3 demo.db
sqlite> .load ./immu
sqlite> CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT;
sqlite> SELECT immu_init('appdb');
1
sqlite> SELECT immu_enable('orders');
1
sqlite> INSERT INTO orders VALUES (1, 'acme', 120.0);
sqlite> SELECT count(*) FROM immu_audit;
0
sqlite> .quit
```

Now somebody changes the file behind the application's back. A plain
`UPDATE` without the extension is refused, so they drop a trigger first:

```
$ sqlite3 demo.db "UPDATE orders SET total = 1.0 WHERE id = 1"
Error: in prepare, no such function: immu_record
$ sqlite3 demo.db "DROP TRIGGER _immu_au_orders; UPDATE orders SET total = 1.0 WHERE id = 1"
```

The audit finds both the missing trigger and the changed row:

```
$ sqlite3 -header demo.db ".load ./immu" "SELECT * FROM immu_audit"
check|table_name|pk|tx_id|detail
trigger|orders|||trigger _immu_au_orders is missing
row_mismatch|orders|1|2|live row differs from its latest entry in: total
```

Run on Linux x86_64 with the distribution's `sqlite3` (3.46.1) from a fresh
clone. It needs a `sqlite3` that has `.load`; macOS `/usr/bin/sqlite3` has
none, so use the Python or Node lines under "Quick start" there. A
consistent rewrite of data, entries and tree is caught only by a state kept
outside the file (`docs/plan.md`, "Threat model and anchoring").

## Get it

From source, on any platform with a C99 compiler:

```sh
make sqlite          # once: fetch the pinned SQLite amalgamation (network)
make amalgamation    # build/dist/immu.c + immu.h (extension, verifier, micro-ecc)
                     # build/dist/immu_verify.c + .h (verifier only, no SQLite)
make loadable        # build/dist/immu.dylib (macOS) or immu.so (Linux)
make IMMUDB=0 dist   # build/dist/immu-sqlite-<version>-<os>-<arch>.tar.gz (plain "make dist" also checks against immudb and needs Go)
```

Packages are not published yet. From the first release on, with prebuilt
binaries for macOS on Apple silicon and Linux x86_64 and arm64, it will be
`npm install immu-sqlite` (loader, monitor probe, `npx immu-monitor`) and
`pip install immu-sqlite` (loader); see `bindings/node/README.md` and
`bindings/python/README.md`. A package of that name on npm or PyPI today is
not from this project.

The loadable file must stay named `immu.*` or `libimmu.*`: SQLite derives the
entry point (`sqlite3_immu_init`) from the file name.

To use the Python or Node loader from a source checkout, point it at the
built file: `export IMMU_SQLITE_EXT=$PWD/build/dist/immu.so` (`immu.dylib`
on macOS), and for Python also `export PYTHONPATH=$PWD/bindings/python`.

## Quick start

Load the extension, then three SQL statements on an existing `STRICT` table:

```sql
-- load: immu_register(db) in C, or load_extension('./immu') in a wrapper
-- (below); SQLite adds the platform's suffix (.so, .dylib) if it is left out
CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT;
SELECT immu_init('appdb');      -- once per file; the name is part of every signed state
SELECT immu_enable('orders');   -- once per table (default mode 'versioned')
INSERT INTO orders VALUES (1, 'acme', 120.0);   -- then ordinary SQL
```

Both setup calls are idempotent, so they can run at every start
(`immu_init` returns 1 when it creates the ledger, 0 when it is already
there). Loading the extension sets what ledgered writes need, on that
connection: `PRAGMA synchronous = FULL` (left alone if `EXTRA`; set
explicitly, so it survives a later switch to WAL; skipped if the extension
is loaded inside an open transaction or while another connection has the
file locked) and `PRAGMA recursive_triggers = ON`. Do not lower them later;
ledgered writes then fail with a message saying so. `synchronous` is per
connection, so the host's other tables on that connection commit durably
too (the design review measured 8–11% on single-row commits in WAL,
`docs/decisions/phase5.md` §3). `recursive_triggers` applies to the whole
connection, so check your own triggers that update their own table:

```sql
SELECT * FROM immu_check;       -- no rows = ready; otherwise each row has a fix
```

A connection that writes a ledgered table without the extension fails with
`no such function: immu_record`.

Then: `SELECT immu_state()`, `SELECT immu_verifiable_sql_get('orders', 1, 0)`,
`SELECT count(*) FROM immu_audit` (0 rows = no tampering found). Proofs can be
checked in SQL (`immu_verify_sql_entry`, `immu_verify_tx`,
`immu_verify_latest`; see `tests/wrappers/report.sql`) or with the C
verifier (`immu_verify.c`, no SQLite needed). To get a proof for the row
above and verify it:

```sql
SELECT immu_verify_sql_entry(
  immu_verifiable_sql_get('orders', 1, 0),  -- table, primary key, tx of the state you hold (0 = none)
  '{"db":"appdb","table_id":1,
    "key":[{"col_id":1,"type":"INTEGER","value":1}],
    "row":[{"col_id":1,"type":"INTEGER","value":1},
           {"col_id":2,"type":"VARCHAR","value":"acme"},
           {"col_id":3,"type":"FLOAT","value":120.0}]}',
  NULL);                                    -- the state you hold (NULL = none)
SELECT immu_verify_error();                 -- 'ok', or why the proof was refused
```

The second argument is what you expect the proof to say: the name given to
`immu_init`, the table's id (1 for the first enabled table), and each
column with its immudb type (`INTEGER`, `VARCHAR`, `FLOAT`, ...). The call
returns the verified state, or NULL when the proof does not match.

Change ledgered tables only
through `SELECT immu_alter('orders', 'ALTER TABLE orders ADD COLUMN note TEXT')`:
publication refuses a table whose triggers or columns no longer match the
ledger, and says how to fix it.

The snippets below are the load step each environment needs (`immu.so` on
Linux; only the macOS builds were run). Each was run by
`make wrappers` on macOS arm64 with the version shown (results:
`docs/phase5-results.md`).

**C / C++, static** (pinned SQLite 3.54.1; Apple's system SQLite 3.54.0,
also built for a macOS 15 deployment target)

```c
#include "immu.h"                 /* build immu.c with -DSQLITE_CORE */
sqlite3_open("app.db", &db);
immu_register(db);                /* after every open; sets synchronous and recursive_triggers */
```

On non-Apple platforms `sqlite3_auto_extension((void (*)(void))sqlite3_immu_init)`
once per process also works. Apple's system SQLite ignores it: use
`immu_register`.

**Python 3.13** (`sqlite3`, SQLite 3.53.1)

```python
import sqlite3
db = sqlite3.connect("app.db", isolation_level=None)
db.enable_load_extension(True); db.load_extension("./immu.dylib"); db.enable_load_extension(False)
```

`bindings/python/immu_sqlite` wraps the load step as `immu_sqlite.load(db)`.
macOS `/usr/bin/python3` cannot load extensions; use a Python built with
loadable-extension support (for example one installed by uv).

**Node 24** (`node:sqlite`, SQLite 3.51.3)

```js
import { DatabaseSync } from "node:sqlite";
const db = new DatabaseSync("app.db", { allowExtension: true });
db.loadExtension("./immu.dylib"); db.enableLoadExtension(false);
```

**Bun 1.3** (`bun:sqlite`)

```ts
import { Database } from "bun:sqlite";
Database.setCustomSQLite("/path/to/libsqlite3.dylib");   // macOS: before the first Database
const db = new Database("app.db");
db.loadExtension("./immu.dylib");
```

On macOS Bun's default SQLite is Apple's, which cannot load extensions
("This build of sqlite3 does not support dynamic extension loading"). Tested
with a `libsqlite3.dylib` built from the pinned SQLite 3.54.1.
`bindings/node` (`load(db)`) works for both Node and Bun.

**Rust** (`rusqlite` 0.32.1, features `bundled`, `load_extension`; SQLite 3.46.0)

```rust
let db = rusqlite::Connection::open("app.db")?;
unsafe {
    let _guard = rusqlite::LoadExtensionGuard::new(&db)?;
    db.load_extension("./immu.dylib", None::<&str>)?;
}
```

**sqlite3 CLI** (built from SQLite 3.54.1 with extension loading)

```
sqlite> .load ./immu.dylib
```

macOS `/usr/bin/sqlite3` has no `.load`.

Not tested here (need downloads): better-sqlite3, Go (mattn/go-sqlite3),
Java (sqlite-jdbc), .NET (Microsoft.Data.Sqlite), Android, WASM. Untested
snippets for them are in `docs/decisions/phase5.md` §6.

## Signing without C

States are signed with ECDSA P-256 by the host; the key never enters the
extension. From C, `immu_set_signer(db, callback, ctx)`. From any wrapper,
with its own crypto library:

```sql
SELECT immu_state('unsigned');                       -- state S (BLOB)
SELECT immu_state_digest(:S, 'payload');             -- sign these bytes with ECDSA P-256 + SHA-256
SELECT immu_attach_signature(:S, :sig, :public_key); -- checked; returns the signed state
```

`immu_state_digest(:S)` without `'payload'` returns the 32-byte digest for
libraries that sign a precomputed hash. The signature may be DER or raw
`r || s` (64 bytes); the public key is the 65-byte uncompressed point. If a
key is pinned (`immu_pin_signer`), the signature must be by that key.
Signed proofs (`immu_verifiable_*` with a pinned key) still need the C
signer. Tested with `node:crypto` in `make wrappers` (W4).

## Quantum computers

The hash chain, the entry digests and both trees use SHA-256, which a
quantum computer does not break: the best known attack still leaves
128-bit strength. immu-sqlite encrypts nothing, so there is nothing to
record now and decrypt later. The state signature is ECDSA P-256, the
scheme immudb clients check, and a large quantum computer could forge it.
For records that must stay provable beyond that point:

- **Keep a trusted state.** A verifier that holds an earlier state checks
  later ones with a consistency proof, which uses hashes only. A forged
  signature does not get a rewritten history past it.
- **Anchor states outside the file** (`docs/plan.md`, "Threat model and
  anchoring"). A state that was published before such a computer existed
  stays evidence afterwards.
- **Add a second signature in the host.** Sign the 32 bytes of
  `immu_state_digest(:S)` with a post-quantum scheme (ML-DSA or SLH-DSA)
  from your own library and keep that signature with the state.
  immu-sqlite neither stores nor checks it today; plan-change 60 proposes
  that.

This is analysis, not a tested property.

## Performance

macOS arm64 (Apple M4 Max), WAL, `synchronous = FULL` with full flushes,
3 repetitions, medians; full tables and method in `docs/bench-results.md`,
charts in `docs/benchmark.html` (open it in a browser).

| Workload | immu-sqlite | plain SQLite |
| --- | ---: | ---: |
| Single-row insert, durable | 4.37 ms | 0.94× its throughput |
| 100-row transaction, durable | 6.20 ms | 0.72× its throughput |
| Point read | 1.26 M/s | same |
| Signed state | 8 µs | – |
| Prove a row (signed) | 37 µs | – |
| Verify a row (every signature checked) | 42 µs | – |
| Verify a row, cached key table / with signature memo | 24 / 16 µs | – |
| Make an existing table tamper-evident | 95k rows/s | – |

The proving and verifying rows are from the later speed-up run (same
machine; immu-sqlite re-uses one signature per state; see "Prove and
verify speed-up").
Per-connection overhead of loading the extension and checking it: about
0.1–0.3 ms. The current-value index adds 25–45 µs per changed row.

### Running under load

With several writing connections, take WAL checkpoints off the commit path,
or the insert p99 under 4 writers reaches 0.5–1.3 s against 6 ms for plain
SQLite (`docs/operating-notes.md`, with the evidence):

```sql
-- every writing connection
PRAGMA wal_autocheckpoint = 0;
PRAGMA busy_timeout = 10000;        -- only with several writers
PRAGMA temp_store = MEMORY;         -- with the current-value index
PRAGMA mmap_size = 4294967296;      -- with the index; at least the file size
PRAGMA fullfsync = ON;              -- macOS, or commits do not survive power loss
PRAGMA checkpoint_fullfsync = ON;   -- macOS
-- one separate connection, every second
PRAGMA wal_checkpoint(PASSIVE);     -- RESTART above 64 MiB of WAL (busy_timeout 100-250 ms,
                                    -- retried next tick); TRUNCATE when idle
```

With this, 4 durable writers reach 0.81× plain SQLite's throughput (0.79×
with the index) at plain SQLite's p99. Better still, use one writer
connection fed by a queue and group queued writes into one transaction
(one immudb transaction, at most 1,024 entries). Have it pause above 256 MiB of
WAL until a RESTART succeeds: the 64 MiB bound holds only while writes leave
the checkpointer time. Keep `synchronous = FULL`: `NORMAL` is refused.

Where the flush per commit sets the pace and each request must stay its own
transaction, that one writer can share the flush (group commit):

```sql
SELECT immu_group_commit('on');     -- once per file
SELECT immu_defer_flush(1);         -- on the writer connection
-- one transaction per request, up to a batch limit, then:
SELECT immu_flush();                -- returns N: acknowledge requests up to tx N
SELECT immu_checkpoint();           -- about once a second, on a checkpointer connection
```

Nothing is acknowledged before `immu_flush()` returns, and states and proofs
come from another connection, which syncs before it reads. So every
acknowledged or published transaction is on disk; after a power loss only
unacknowledged ones can be missing. On macOS with full flushes, 8 workers
and batches of up to 8 this gave 4.5× the throughput without the index and
3.0× with it; on a disk with a cheap flush the gain is small. It needs WAL
mode. `immu_checkpoint()` is the measured checkpoint policy in one call:
it keeps the WAL bounded and the `RESTART` short. Call it from a
connection of its own (a thread or a timer), not from the writer. Details and limits:
`docs/operating-notes.md` §1 and §2.

If you keep several writers, do not rely on retrying `SQLITE_BUSY`: SQLite's
busy handling starves some writers for tens of seconds. Have each writer take
a first-come, first-served lock around its transaction, and have the
checkpointer take the same lock for RESTART. On a TPC-C-style workload this
cut the longest wait from 23–46 s to 0.2–0.7 s at the same throughput, and
kept the WAL at 94–135 MiB. The lock must survive a crashed holder; `flock`
on macOS is not fair.

## Requirements and limits

- SQLite 3.37.0 or later (`STRICT` tables), with the JSON functions (built in
  from 3.38; on 3.37 they need `SQLITE_ENABLE_JSON1`). Loading refuses an
  older SQLite with a message. Only 3.46 to 3.54 were run here.
- Ledgered tables are best declared `STRICT`, with a primary key of at most 8
  columns (immudb's limit); the full supported subset is in `docs/plan.md`.
  Every rejection message says what to change.
- Open a ledgered file as `main`, never `ATTACH` it.
- Admin and publication functions (`immu_init`, `immu_enable`,
  `immu_state`, `immu_verifiable_*`, ...) can only be called directly, not
  from triggers or views (`SQLITE_DIRECTONLY`). The trigger function
  `immu_record` works with `PRAGMA trusted_schema = OFF`.
- Performance with the current-value index on and many rows per
  transaction: SQLite moves each statement's journal to a temporary file
  above 64 KiB. Measured on a 100-row transaction with the index (macOS,
  WAL): 4.65 ms default, 2.91 ms with `PRAGMA temp_store = MEMORY`, 2.82 ms
  with a 1 MiB statement-journal threshold (`SQLITE_STMTJRNL_SPILL` at
  compile time, or `sqlite3_config(SQLITE_CONFIG_STMTJRNL_SPILL, ...)`
  before SQLite starts). The extension sets neither: `temp_store = MEMORY`
  also keeps the host's own temporary tables and sorts in memory, and the
  threshold is process-wide. Without the index there is no difference.

## Example app

`examples/pharmacy` (`make example`, then http://127.0.0.1:5180) is a Node
app where only part of the data needs proofs:
- shelf stock and counter sales stay plain SQLite;
- prescriptions and dispensing records are ledgered with immu-sqlite,
  in the same file and the same transactions.

Next to the app it shows every database call, as a live map or as the
Node.js code that ran, with its time, and a tamper demo that
`immu_audit` catches. It also has a read, write and proof benchmark on a
plain and a ledgered table. A "simulate a day" mode runs the pharmacy with
two counters, each its own database writer, where customers wait as long as
the database takes, and a lunch rush in real time. `make example LAN=1`
also serves the UI on the local network; the database stays on this
machine. See `examples/pharmacy/README.md`.

## AI agent implementation guide

For a coding agent (or a person) adding immu-sqlite to an existing SQLite
application. Follow the steps in order. Each step names how to check it.
Where a step fails, stop and report it; do not work around it.

**1. Decide per table, not per database.** Ledger only tables whose rows
someone must later prove or audit (money, records with legal weight,
approvals). Leave caches, sessions, counters and stock levels plain.
Ledgered and plain tables share the file, the connection and the
transactions, so a mixed transaction is fine. Write the decision down per
table (see the table in `examples/pharmacy/README.md`).

**2. Load the extension on every connection, before the first statement.**
- C: `immu_register(db)` after each `sqlite3_open`.
- Wrappers: `load_extension` with the snippets under "Quick start". Prefer
  the `bindings/` helpers.

A connection without the extension cannot write a ledgered table (`no such
function: immu_record`). That error is correct, not something to suppress:
find the connection that skipped the load.

**3. Run setup at every start; it is idempotent.**
```sql
SELECT immu_init('appdb');             -- add '{"index": true}' for current-value and absence proofs
SELECT immu_enable('orders');          -- 'versioned' (default) or 'append_only'
SELECT * FROM immu_check;              -- must return no rows; else refuse to start and log each row's fix
```
- The `immu_init` name is part of every signed state and cannot change
  later; pick it once.
- The index option must also stay the same: either pass it at the first
  `immu_init`, or turn it on later with `immu_index_enable()`.

**4. Make each table fit the supported subset before enabling it.**
- Declare it `STRICT`, with an explicit primary key of at most 8 columns.
- Column types are INTEGER, REAL, TEXT or BLOB. A TEXT key column needs
  `max_len`: `immu_enable('t', 'versioned', '{"max_len": {"code": 64}}')`.
- If `immu_enable` refuses, its message lists every reason. Change the
  table; never weaken the check.
- Open the file as `main`; never `ATTACH` a ledgered file.

**5. Write with ordinary SQL.**
- One committed SQLite transaction is exactly one ledger transaction, so
  keep each business operation in one transaction: do not split it, and do
  not batch unrelated operations together to save commits.
- `ROLLBACK` leaves no trace.
- Change a ledgered table's schema only through
  `SELECT immu_alter('t', 'ALTER TABLE t ...')`; a direct `ALTER TABLE`
  makes publication refuse until fixed.

**6. Keep durability as loaded.**
- Loading sets `synchronous = FULL` and `recursive_triggers = ON`. Do not
  lower either: ledgered writes fail with a message if you do.
  The only way to defer a flush is `immu_defer_flush(1)` with
  `immu_flush()` before every acknowledgement (group commit).
- On macOS, add `PRAGMA fullfsync = ON` if writes must survive power loss;
  plain `fsync` does not reach the disk there.
- Check any of your own triggers that update their own table:
  `recursive_triggers` is on for the whole connection.

**7. Publish proofs outside write transactions, from direct calls.**
- `immu_state`, `immu_verifiable_sql_get`, `immu_verifiable_tx` and
  `immu_verifiable_latest` fail inside a write transaction.
- They also fail when called from a trigger or a view (`SQLITE_DIRECTONLY`).
- Call them after `COMMIT`.

**8. Verify like a real client.**
- Keep one trusted state per verifier. Pass its transaction id as
  `prove_since_tx`, and store the state returned by
  `immu_verify_sql_entry` / `immu_verify_tx` / `immu_verify_latest` as the
  new trusted state.
- Build `expect` (`db`, `table_id`, `key`, `row` by `col_id` and immudb
  type) from what the verifier knows, never from the proof.
- On NULL, read `immu_verify_error()` and treat the data as untrusted.
- Signed states: `immu_set_signer` in C, or `immu_state('unsigned')`,
  `immu_state_digest` and `immu_attach_signature` with any ECDSA P-256
  library (see "Signing without C").

**9. Mind how your driver binds numbers.** Key values and transaction ids
must reach the extension as SQLite integers. `node:sqlite` binds every JS
number as REAL, so pass `BigInt(id)` there. Check other drivers the same
way: `typeof(?)` in SQL shows what arrived.

**10. Sharing with immudb.**
- To give immudb's own clients the same transactions, run `immu-ship`
  (`ship/`).
- To keep a separate record in an immudb server, use an outbox:
  1. Commit locally, with an outbox row in the same transaction.
  2. Write to immudb with `VerifiableSet`.
  3. Check immudb's `VerifiableTx` with `immu_verify_tx` (same message
     format).
  4. Mark the outbox row delivered.
- Never write to immudb before the local commit: that could publish a
  transaction SQLite then rolls back.

**11. Done means all of these hold:**
- `immu_check` returns no rows on every start.
- `SELECT count(*) FROM immu_audit` returns 0 after your test suite.
- A test proves one row and verifies it, and the verification fails when
  the expected row is changed.
- A test shows that a connection without the extension cannot write a
  ledgered table.
- Durability settings are unchanged after your own connection setup:
  `PRAGMA synchronous` returns 2 (FULL) or 3 (EXTRA).

**Do not:**
- edit files in `build/dist/`, which are generated;
- copy immudb code into the project;
- lower `synchronous`, or disable the triggers, to make a test pass;
- turn off `immu_check` or treat a refusal as a warning.

## Development

```sh
make test        # everything that needs no extra runtimes (no network once fetched)
make wrappers    # the language matrix (C, Python, Node, Bun, Rust, CLI) with what is installed
make sanitize    # ASan + UBSan over the extension suites
make bench       # benchmark against SQLite and immudb (about 16 minutes)
```

Prerequisites, the rules for changes and the CI matrix: `CONTRIBUTING.md`.
All documents, by purpose: `docs/README.md`. Security reports:
`SECURITY.md`. Changes: `CHANGELOG.md`.

## Licence

AGPL-3.0-only (`LICENSE`, `NOTICE`). An application that embeds immu-sqlite
must be offered under the AGPL too, also when it only runs as a network
service. For closed-source applications a commercial licence is available
from Codenotary (https://codenotary.com). immu-sqlite implements immudb's formats,
pinned by test vectors generated with immudb itself; it contains no immudb
code (immudb is BUSL-1.1). Only the test, spike and benchmark programs
import immudb, as a Go module; nothing built from `src/` or `ship/` does. ECDSA P-256
verification is the project's own code (`src/immu_p256.c`); the in-process
test signer (`immu_ecdsa_make_key`, `immu_ecdsa_sign`) uses micro-ecc v1.2
(BSD-2-Clause, `src/vendor/micro-ecc/`), which the tests also use as a
reference. Its notice is in `NOTICE`, in the amalgamation header and in the
`NOTICE` file that `make dist` ships, and must be kept with any binary.
