<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Phase 1 progress

Phase 1 (plan, "Build phases"): the ledger. Exit test: unmodified immudb Go
verifier functions accept the proofs. The owner approved Phase 1 on
2026-11-15, choosing data-version boundary detection (plan-changes item 11)
and micro-ecc for P-256 verification.

## Status

| Part | State |
| --- | --- |
| SHA-256, entry digest, Eh, append-only tree, header bytes, inner hash, Alh | **done**, tested against immudb vectors |
| Shadow tables with protection triggers, `immu_init()` | **done** |
| Write path: `immu_record()`, data-version boundary, synchronous and `recursive_triggers` checks, limits | **done**, entries match immudb vectors |
| Finalizing with sorted entries, `_immu_nodes` | **done** |
| `immu_state()` (unsigned) | **done**, accepted by immudb |
| Signer callback, signed states and proofs | **done**, accepted by immudb's `CheckSignature` |
| Signer key pinning (`immu_pin_signer`) | **done** |
| Signed latest claims (`immu_latest_claim`) | **done**, checked by independent Go code and by the C verifier |
| Inclusion and dual proofs, protobuf encoding (`immu_verifiable_tx`, `immu_verifiable_sql_get`) | **done**, accepted by immudb |
| micro-ecc vendored (v1.2, BSD-2-Clause), ECDSA verify in C | **done**, verifies immudb's own signature |
| C verifier with the full contract (`immu_verify_sql_entry`, `immu_verify_tx`, `immu_verify_latest_claim`) | **done**, 119,239 checks |
| Exit test: immudb Go verifiers accept the proofs | **passing**, signed |

## 2026-11-15: hashing primitives

`src/immu_verify.c` / `.h`: SHA-256 (FIPS 180-4), immudb's entry digest,
the hash tree root (batch, for `Eh`) and an incremental append-only tree
(frontier of complete subtrees, for `BlRoot`), transaction header v1 bytes,
inner hash and `Alh`. Written from the vectors and the plan; no immudb code.

`tests/test_hash.c` checks SHA-256 known answers (empty, `abc`, the 448-bit
NIST message, one million `a`, streaming in 7-byte pieces), that the
incremental and batch trees agree for sizes 1 to 300, and then rebuilds every
transaction of `transactions.json` and `keyorder_extra.json` from its entries.
`PrevAlh`, `BlTxID` and `BlRoot` come from the test's own running chain, not
from the vector, and are compared with it.

```
$ make unit
build/test_hash
transactions.json: 14 transactions, ok
keyorder_extra.json: 14 transactions, ok
test_hash: 653 checks, 0 failures
```

Mutation check (not part of `make test`): swapping the children in the
incremental tree root gives 423 failures; a zero-byte genesis `PrevAlh` gives
164 failures.

`make test` (all of the above plus Gates F, A to E) exits 0 in 9.3 s.

Also changed: Gate D (`make gate-d`) now fails if the data-version mechanism
fails, not only the hook mechanism, since the plan now relies on it.
`tests/vectors/README.md` said tx 1 has a zero `prev_alh`; corrected to
SHA-256 of the empty input, which is what the vector holds.

Not tested yet: transaction metadata other than the Gate B `extra`, headers
other than version 1 (rejected by the code), and inputs over 14 transactions
(the tree comparison to 300 is self-consistency only).

## 2026-11-15: shadow tables, write path, finalizing

`src/immu.c` / `.h`:

- `immu_register(db)` (or `sqlite3_immu_init` as a loadable extension) keeps
  per-connection state with `sqlite3_set_clientdata` (needs SQLite 3.44 or
  later) and turns on `recursive_triggers`. `immu_set_clock()` lets tests fix
  the timestamp.
- `immu_init(db_name)` creates the seven shadow tables of the plan plus the
  protection triggers with exactly the plan's list of exceptions, and the
  meta rows (format version, name, SQL database id 1, limits 1,024 / 1,024 /
  4,096 from immudb's defaults, frozen 0).
- `immu_record(table_id, op, pk_count, pk..., columns...)` checks: write
  transaction, `synchronous` `FULL`/`EXTRA`, `recursive_triggers` on, ledger
  not frozen, table ledgered, append-only tables accept inserts only,
  argument count matches the current columns, key arguments repeat the key
  columns, each value matches its column type, VARCHAR maximum lengths, no
  NULL keys. It encodes the row key and value, enforces the key, value and
  entry limits, and upserts the entry (the final state replaces an earlier
  entry for the same key).
- Boundary: data version plus a per-call check that this connection's
  unfinalized `_immu_tx` row still exists. No hooks.
- The first change of a new SQLite transaction finalizes the previous
  transaction: entries renumbered in key order, `Eh` and `Alh` stored, the
  leaf and every subtree it completes appended to `_immu_nodes`. `BlRoot` of
  the new transaction is read from those nodes.

`tests/test_ledger.c`:

- **Part 1.** The data steps of the vector script (3 to 7, 9, 12 to 14) run
  through real SQLite triggers as the plan writes them. For each, the
  committed entries (key, metadata, value, in key order) equal the bytes
  immudb produced. The schema changes in steps 8 and 11 are applied by hand,
  the way `immu_alter()` will; catalog entries (steps 1, 2, 8, 10, 11) are
  Phase 2. Tx ids differ from the vector's because those catalog transactions
  are missing.
- **Part 2.** After every scenario the whole ledger is recomputed from the
  stored entries with the primitives from `test_hash` (themselves pinned by
  the vectors). The check covers dense ids, `BlTxID`, `BlRoot`, the `PrevAlh`
  chain, `hvalue`, key-order `idx`, stored `Eh` and `Alh`, and every
  `_immu_nodes` row. Only the last transaction may be unfinalized.
- **Part 3.** Autocommit (one statement one transaction), `ROLLBACK` (id
  reused), `ROLLBACK TO` before and after the row was created, a failed
  statement, the same row twice (update, insert then delete, delete then
  insert), `synchronous` `NORMAL` and `recursive_triggers` `OFF` rejected,
  a direct call outside a write transaction rejected, the input checks, the
  entry limit, every protection trigger, the frozen flag, a host commit hook
  that keeps firing, two connections interleaved, and 100 transactions in
  WAL mode.

```
$ make ledger
build/test_ledger build/ledger
SQLite 3.54.1
part 1: data steps 3-7, 9, 12-14 of the vector script: ok
part 3: boundary and failure cases: ok
test_ledger: 2099 checks, 0 failures
```

Mutation check (not part of `make test`), each a one-line change to
`src/immu.c`:

| Change | Failures |
| --- | --- |
| Ignore the data version (only the row check) | 44 |
| Skip the row-exists check | 7 |
| Skip renumbering in key order | 2 |
| Accept any `synchronous` | 2 |
| Drop the sign flip in INTEGER keys | 9 |
| No deleted attribute on deletes | 3 |

`make test` exits 0 in 9.4 s.

Notes for the plan, not yet proposals:

- `immu_record()` is not marked `SQLITE_INNOCUOUS` (it writes), so a host
  running with `PRAGMA trusted_schema = OFF` cannot call it from triggers;
  ledgered writes then fail loudly. Not tested yet.
- An immudb transaction with zero entries cannot arise: the row and its first
  entry are written in the same statement. Finalizing treats zero entries as
  corruption.

Not tested yet: `SQLITE_BUSY` on `COMMIT` and I/O faults against the real
`immu_record()` (Gate D covered them with the spike), the loadable-extension
build, `trusted_schema = OFF`, keys or rows at exactly the limits, and
performance.

## 2026-11-15: benchmark

`make bench` compares plain SQLite, immu-sqlite and immudb (embedded and
server) on one workload; results and caveats in `docs/bench-results.md`.
Durable single-row commits cost about 13–15% over plain SQLite in WAL mode;
the CPU cost per ledgered row is high (about 43 µs per row in a batch) and is
mostly statement preparation and the `idx` rewrite at finalizing.
`make bench-smoke` runs a tiny version as part of `make test`.

## 2026-11-15: write-path optimization

Statement cache owned by an eponymous virtual table (`sqlite3_close()` still
succeeds), no repeated re-preparation, and one-pass finalizing with
`_immu_entries` keyed by `(tx_id, key)` (plan-changes items 14 and 15; the
plan's schema text is not yet changed). CPU per 100-row transaction 4.29 ms →
0.68 ms; durable single-row commits now about 9% over plain SQLite in WAL
mode. New tests: every `sqlite3_close()` returns `SQLITE_OK` (also inside an
open transaction), out-of-order keys are renumbered on finalizing, and no
cached statement is re-prepared more than once in 50 writes. Mutation check:
not finalizing the cache on disconnect 17 failures, skipping the renumber 8,
not resetting cached statements 178.

```
$ make test   # exit 0, 14.3 s
test_hash: 653 checks, 0 failures
test_ledger: 2928 checks, 0 failures
```

## 2026-11-15: second optimization round

Catalog cache invalidated by a random `catalog_version` (a counter fails the
new rollback test), per-call reads merged, entry upsert with `RETURNING`, and
ARMv8 SHA-256 instructions with the portable code as tested fallback
(plan-changes item 16, plan text not yet changed). CPU per 100-row
transaction 0.68 ms → 0.53 ms; durable single-row commits 8–11% over plain
SQLite in WAL mode, about 4× immudb's commit rate. `make test` exits 0:
test_hash 653 checks with each SHA-256 implementation, test_ledger 3,004
checks. Mutation checks: never invalidating the catalog cache 11 failures,
no catalog trigger on `_immu_columns` 12, always counting an upsert as new
12, a counter instead of `random()` 3, a broken ARM message schedule 294.

## 2026-11-15: states and proofs (exit test, unsigned)

`src/immu.c` publication section: a canonical protobuf encoder (fields in
number order, proto3 defaults omitted, map entries sorted and keeping zero
values, packed `PKIDs`), RFC 6962 audit and consistency paths over the stored
`_immu_nodes` tree and over in-memory entry digests, in immudb's term order
(consistency proofs always carry the first term). New SQL functions:
`immu_state()`, `immu_verifiable_tx(tx_id, prove_since_tx)` and
`immu_verifiable_sql_get(table, pk, prove_since_tx)` (single-column keys).
With `BlTxID = id - 1` the linear proof has at most two terms and no
linear-advance proof is needed. Publication fails inside a write transaction
and without `synchronous` `FULL`/`EXTRA`, never writes, and reports an empty
ledger as an error rather than inventing a state.

Exit test (`make proofs`, part of `make test`): `tests/test_proofs.c` builds
37 transactions through the real write path (multi-entry transactions,
updates, deletes, VARCHAR keys, an empty BLOB) and writes every state, a
`VerifiableTx` for every (tx, trusted tx) pair and 56 `VerifiableSQLEntry`.
`tests/immudb-verify` (Go, immudb at the pinned commit) checks each with
immudb's own functions: canonical re-marshal, `store.VerifyDualProof`,
`store.VerifyInclusion`, `schema.TxFromProto` and the hash tree, the
`VerifiedTxByID` and `VerifyRow` logic (R. key rebuilt with
`sql.EncodeRawValueAsKey`/`sql.MapKey`), and tampered copies that must fail.
The same checker runs on immudb's own vectors first.

```
$ make proofs
test_proofs: 37 transactions, 1406 vtx, 56 sql entries ...; 0 local failures
immudb-verify: 93 checks, 0 failures          # immudb's own vectors
canonical:    1499 checks, 0 failures
states:         37 checks, 0 failures
vtx:          1406 checks, 0 failures
vtx-negative: 13504 checks, 0 failures
sql:            56 checks, 0 failures
sql-negative:  438 checks, 0 failures
immudb-verify: 16940 checks, 0 failures
```

Mutation check: consistency proofs without the first term 326 failures,
audit paths taking the wrong subtree 1,416.

Not covered yet: signatures (states are unsigned), signed latest claims,
multi-column keys in `immu_verifiable_sql_get`, transactions with
metadata, the C verifier, and proof generation cost.

## 2026-11-15: signatures

micro-ecc v1.2 is vendored under `src/vendor/micro-ecc/` (portable C files
only, unmodified, tarball and per-file SHA-256 in its README, BSD-2-Clause
notice kept) and compiled into `src/immu_verify.c` with secp256r1 only, no
assembly, and its public symbols prefixed `immu_` so a host linking
micro-ecc itself does not clash. `immu_verify.h` gains
`immu_state_digest()` (immudb's `ImmutableState.ToBytes()` hashed),
`immu_ecdsa_verify()` (strict DER: minimal integers, exact lengths, no
trailing bytes, valid public key) and, for tests and in-process hosts,
`immu_ecdsa_make_key()` / `immu_ecdsa_sign()`.

`immu_set_signer(db, callback, ctx)`: the callback signs the state digest
and returns a DER signature and its 65-byte public key. Every signature is
checked before it is published; a failing signer or a wrong signature makes
the publication fail ("signer failed or returned an invalid signature").
`immu_state()` carries the signature of the last state; every
`VerifiableTx`, including the one inside a `VerifiableSQLEntry`, carries the
signature of its target state, which is the state immudb's client checks.

Tests: `test_hash` verifies immudb's own state signature from
`tests/vectors/state_signature.json` (Go `crypto/ecdsa`), rejects every
one-bit change of signature, digest and public key, trailing and truncated
DER and a non-minimal integer, and runs 500 sign/verify round trips with
fresh keys (a signature never verifies under another key). `test_proofs`
signs with a fresh key; the Go checker verifies every state and proof with
`ImmutableState.CheckSignature` and rejects a flipped signature byte in every
message.

```
$ make test   # exit 0, 20.2 s
test_hash (sha256 armv8-sha2): 664 checks, 0 failures
test_hash (sha256 portable): 664 checks, 0 failures
signed mode: states and proofs must verify under the given P-256 key
states:         37 checks, 0 failures
vtx:          1406 checks, 0 failures
vtx-negative: 14910 checks, 0 failures
sql:            56 checks, 0 failures
sql-negative:  494 checks, 0 failures
immudb-verify: 18402 checks, 0 failures
```

Not done: the signer's public key is not pinned in `_immu_meta` yet (the
plan's "signer public key" row), so a connection could publish under a
different key; signed latest claims; the C verifier contract.

## 2026-11-15: key pinning, latest claims, C verifier

**Key pinning.** `immu_pin_signer(pubkey)` writes the 65-byte key once into
`_immu_meta` (`signer_public_key`); the protection triggers keep it from
being changed. From then on every publication must be signed, and only by
that key: a connection without a signer, or with another key, gets an error
instead of an unsigned or differently signed message.

**Signed latest claims.** `immu_latest_claim(table, pk)` returns an
immu-sqlite message (not immudb's): database, R. key, the tx of the key's
latest entry (0 = never written), the deleted flag, the state (tx, Alh) and
a signature over `sha256("immu-sqlite/latest-claim/v1" || len(db) || db ||
len(key) || key || tx || deleted || state_tx || state_alh)`. The prefix keeps
a claim from ever being signable as a state. Checked two independent ways:
`tests/immudb-verify` rebuilds key and payload in Go and verifies with
immudb's `signer.Verify` (6 claims, 1,348 flipped bytes rejected), and
`immu_verify_latest_claim` in C (every flipped byte, a stale trusted state
and a wrong table rejected).

**C verifier contract** (plan, "Verifier contract"), written by an agent
from immudb's algorithms, no immudb code: a strict, allocation-free protobuf
reader (unknown fields, wrong wire types, duplicates, overlong varints,
truncation rejected), signature check under the caller's key, dual proof
including linear-advance proofs, the R. key rebuilt from the caller's
expectation (never `sqlEntry.key`), inclusion in Eh, the transaction's own
entries against Eh, and an exact row comparison; `*next` is written only on
success and `*trusted` never. `make verify` (part of `make test`):

```
test_verify: 119239 checks, 0 failures
```

covering immudb's own 6 proofs, our 1,406 + 56, a synthetic chain whose
BlTxID lags (linear-advance proofs, which neither immudb's vectors nor our
producer exercise), 74,742 byte flips, truncations, unknown and duplicated
fields, 14,125 wrong expectations and 10,000 random mutations; also clean
under ASan/UBSan. Mutation check: 21 of 24 one-line breaks of the verifier
are caught; the three survivors are defence-in-depth checks behind a hash
check that always fails first.

Differences from immudb, documented: the verifier is stricter (exact proof
lengths, no unused proof parts, no kv/z entries, version 1 only, signature
must be absent in unsigned mode). Our producer sends an empty consistency
proof where source and target trees are equal; immudb sends two terms; both
verify. `vLen` in transaction entries is covered by no hash (as in immudb).

Not in Phase 1 (decided for Phase 2, `docs/decisions/phase2.md`): multi-column
keys in `immu_verifiable_sql_get`, catalog entries, `immu_enable`.
