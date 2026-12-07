<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Phase 0: gates

Throwaway code that proves the constraints the design rests on. Nothing here
ships. Each gate records its result in `docs/phase0-results.md`: versions,
commands, output, verdict (pass / fail / partial), and what was not covered.

Order matters. Gates F and A decide whether the architecture stands, so they
come first. Stop and report after A before continuing.

## Gate F: byte-exact test vectors from immudb

Goal: a set of vectors that pins every format the plan depends on.

1. In `spike/vectors/`, a Go program that imports immudb at the pinned commit,
   opens an embedded store and SQL engine, and runs a fixed script: create a
   table, insert, update, delete, add a column, rename a column, drop a column.
2. For every transaction, dump as JSON: header fields, header bytes, `Eh`,
   `Alh`, each entry's key, metadata, value, value hash and digest, the
   exported transaction bytes (`ExportTx`), and the tree root after it.
3. Dump proofs for a few rows: inclusion proof, dual proof, signed state.
4. Write the vectors to `tests/vectors/`.

Pass: vectors exist, are deterministic across two runs (fixed timestamps), and
a short README explains each field. Report every place where the layout
differs from what `docs/plan.md` describes.

## Gate A: replication spike with hand-built transactions

Goal: an immudb server accepts transactions that immudb did not produce.

1. In `spike/replicate/`, build transactions **without** immudb's store code:
   header, entries, `Eh`, `Alh`, export bytes. Check them against the Gate F
   vectors first.
2. Start an immudb server at the pinned commit. Create a database as a replica.
3. Send the hand-built transactions through `replicateTx`: table creation,
   inserts, updates, deletes.
4. Query the replica with SQL and check the rows.
5. Restart the server and query again.
6. Promote the replica to primary, then write a new row through normal SQL.
7. Verify a row with the unmodified immudb Go client (`VerifyRow`).

Pass: all seven steps succeed. Record anything the server required that the
plan does not mention (timestamps, limits, header version, catalog entries,
index handling).

## Gate B: key order and the metadata extra field

Repeat Gate A steps 1 to 7 with two changes: entries inside each transaction
are in key order, and each transaction carries a 33-byte value in the metadata
`extra` field.

Pass: same as Gate A. If `extra` is rejected, test the fallback from the plan
(root stored as an ordinary entry under a reserved key) and report which works.

## Gate C: committed-only publication

A minimal SQLite extension in `spike/publication/` with one write function and
one publication function is enough.

Show that the publication function:

- fails inside a write transaction on the same connection,
- sees only committed data from a second connection,
- fails when `PRAGMA synchronous` is below `FULL`,
- returns nothing for a transaction that was rolled back, including after
  `ROLLBACK TO` a savepoint,
- behaves correctly after the writing process is killed mid-transaction.

Pass: every case has a test and the tests pass.

## Gate D: transaction boundary detection

In `spike/boundary/`, implement the hook re-registration check from the plan.

Show that:

- two consecutive transactions are always seen as two,
- several statements in one transaction are seen as one,
- a host that installs its own commit hook is detected on the next write and
  ledgered writes fail until the transaction ends,
- the chaining function lets a host hook and ours both run,
- behaviour is the same in rollback-journal and WAL mode.

Pass: every case has a test. If detection cannot be made reliable, say so; the
plan then needs a different boundary mechanism.

## Gate E: conflict, foreign-key and ALTER cases

A plain SQL test suite in `spike/sqlite-cases/` against the pinned SQLite.

- `INSERT OR REPLACE`, `UPDATE OR REPLACE` and `ON CONFLICT REPLACE` clauses,
  colliding on the primary key and on a second unique constraint, with
  `recursive_triggers` on and off.
- Foreign-key `CASCADE`, `SET NULL` and `SET DEFAULT`: do they fire the child
  table's triggers? Record the answer; the plan currently rejects them.
- `ALTER TABLE` add, rename and drop column with generated triggers present,
  following the step order in the plan.
- Adding a column with a non-NULL default, to confirm why it is rejected.

Pass: results recorded for every case, and each matches the plan or is
reported as a difference.

## After Phase 0

Write a one-page summary at the top of `docs/phase0-results.md`: which gates
passed, which did not, and the changes to `docs/plan.md` that follow. Then stop
and wait for the owner.
