<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Phase 0 results

## Summary

**All six gates pass.** No gate failed, so no gate forces a redesign. Nine
findings call for changes to `docs/plan.md`; they are proposals in
`docs/plan-changes.md` (items 1 to 13) and need the owner's decision. Phase 1
has not started and waits for the owner.

`make test` runs every gate locally and exits 0 (needs the network once, for
the immudb clone, Go modules and the SQLite amalgamation). Versions: immudb
`2a8917177ffdc3831e7c7ce99e75874a8b216add`, SQLite 3.54.1 (hash-checked),
Go 1.26.5, macOS 27.2.1 arm64.

**What the gates establish**

- immudb's formats are pinned by vectors immudb generated itself (F), and
  transactions built without immudb's code match them byte for byte (A, B).
- An unmodified immudb server accepts those transactions as a replica, with
  integrity checks on, through restart and promotion, and immudb's client
  verifies rows and transactions against them (A). The same holds with
  entries in key order and a 33-byte `extra` (B).
- Publication sees only committed, durable transactions, through rollback,
  savepoints and a killed writer, in rollback-journal and WAL mode (C).
- The plan's transaction-boundary mechanism holds, including `SQLITE_BUSY`
  on `COMMIT` and injected I/O faults during `COMMIT` (D).
- The plan's claims about `REPLACE`, `ALTER` and non-NULL defaults match
  SQLite 3.54.1 (E).

**Changes to `docs/plan.md` that follow** (details and evidence in
`docs/plan-changes.md`)

| Must change (the plan is wrong or incomplete) | Item |
| --- | --- |
| Deletes record the row's full last value; the delete trigger must pass every `OLD` column | 1 |
| Genesis `PrevAlh` is `sha256("")` | 2 |
| `immu_enable()` writes the primary-key `CTL.INDEX` too, in immudb's catalog order | 3 |
| `VerifiableSQLEntry.sqlEntry.key` carries the `M.` key; verifiers hash the rebuilt `R.` key | 4 |
| Writers must also run with `synchronous` `FULL`/`EXTRA`; checking the publisher is not enough | 8 |

| Owner's decision | Item |
| --- | --- |
| Transport: `replicateTx` needs gRPC streaming and a session; the shipper likely cannot live in the dependency-free C file | 5 |
| `extra` collides with immudb's request metadata (`_tx_metadata` queries fail); wrap the root, accept it, or use the fallback | 7 |
| Hook re-registration silently disables host hooks; document it, or switch to the data-version check that passed the same Gate D cases without hooks | 10, 11 |
| FK actions fire child triggers; keep rejecting or allow under conditions after a Phase 1 test | 12 |

Wording and detail only: items 6, 9, 13.

**Not tested anywhere in Phase 0:** power loss or OS crash, multi-threaded
use, attached databases, load, immudb limits (key, value and entry counts),
tables with secondary indexes, multi-column keys, defaults and NULL keys in
immudb's catalog, and the real extension (spikes only).

| Gate | Verdict | Date |
| --- | --- | --- |
| F. Byte-exact vectors | **pass** | 2026-11-15 |
| A. Replication with hand-built transactions | **pass** | 2026-11-15 |
| B. Key order and `extra` | **pass**, with a finding (`_tx_metadata` queries fail) | 2026-11-15 |
| C. Committed-only publication | **pass**, with a finding (writer's `synchronous` is not checked) | 2026-11-15 |
| D. Boundary detection | **pass**, with findings (host hooks are silently displaced; a hook-free alternative also passes) | 2026-11-15 |
| E. Conflict, FK and ALTER cases | **pass**: every plan claim matches; FK actions observed to fire child triggers | 2026-11-15 |

## Environment

| Item | Version |
| --- | --- |
| immudb | commit `2a8917177ffdc3831e7c7ce99e75874a8b216add` (Go module `v1.11.3-0.20261110140946-2a8917177ffd`) |
| Go | go1.26.5 darwin/arm64 |
| OS | macOS 27.2.1, arm64 |
| SQLite amalgamation | 3.54.1 (2026-10-16), `sqlite-amalgamation-3540100.zip`, SHA3-256 `92281c86e2957f9b9305890f9ac04204caa7b677cc868dc326d942689df28e30` (matches sqlite.org), pinned and hash-checked in the Makefile. Compiled with `-DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION`; the spike is linked statically |

---

## Gate F: byte-exact test vectors from immudb

**Verdict: pass.** Vectors exist, are deterministic across runs (except ECDSA
signatures, which immudb randomises by design, see below), and
`tests/vectors/README.md` explains every field.

### What was built

`spike/vectors/main.go` imports immudb at the pinned commit and drives
`pkg/database` (the server's database layer, SQL prefix `0x02`) with a fixed
store time function (`ts = 1763164800`). Script, one SQLExec call per line:

```
CREATE TABLE orders (id INTEGER, customer VARCHAR, total FLOAT, PRIMARY KEY id)
CREATE TABLE tags (name VARCHAR[32], note VARCHAR, data BLOB, PRIMARY KEY name)
INSERT orders (1,'acme',120.0)
BEGIN; INSERT orders (2,'globex',NULL),(3,'initech',-0.5); INSERT tags ('alpha','n',x'00ff'); COMMIT
INSERT orders (-5,'neg',0.0)
UPDATE orders SET total = 130.25 WHERE id = 1
DELETE FROM orders WHERE id = 2
ALTER TABLE orders ADD COLUMN note VARCHAR
UPDATE orders SET note = 'hi' WHERE id = 3
ALTER TABLE orders RENAME COLUMN customer TO client
ALTER TABLE orders DROP COLUMN note
INSERT orders (4,'umbrella',1.0)
BEGIN; UPDATE orders SET total = 1.5 WHERE id = 4; UPDATE ... total = 2.5 ...; COMMIT
DELETE FROM tags WHERE name = 'alpha'
```

14 transactions. For each: header fields, header bytes, inner hash, `Eh`,
`Alh`, entries (key, md, value, value hash, digest), `ExportTx` bytes, tree
root after it. Proofs: 3 × `VerifiableSQLEntry`, 3 × `VerifiableTx`, and one
signed `ImmutableState` (test key in `spike/vectors/test-signing-key.pem`).

The generator fails unless immudb's own functions agree with every value it
writes: export header = `TxHeader.Bytes()`; `sha256(value)` = stored `hVal`;
`htree` root over `TxEntryDigest_v1_2` = `Eh`; independently recomputed inner
hash and `Alh` = `TxHeader.Alh()`; tree root from immudb's `aht` files = next
transaction's `BlRoot`; proofs pass `store.VerifyInclusion` and
`store.VerifyDualProof`; the state passes `ImmutableState.CheckSignature`.

### Commands and output

```
$ make vectors
cd spike/vectors && go run . -out ../../tests/vectors
wrote 14 transactions, 6 proofs, 1 signed state to ../../tests/vectors
cp spike/vectors/test-signing-key.pub.pem tests/vectors/

$ make vectors-check
rm -rf build/vec-a build/vec-b
cd spike/vectors && go run . -out ../../build/vec-a && go run . -out ../../build/vec-b
wrote 14 transactions, 6 proofs, 1 signed state to ../../build/vec-a
wrote 14 transactions, 6 proofs, 1 signed state to ../../build/vec-b
for f in transactions proofs state; do \
  cmp build/vec-a/$f.json build/vec-b/$f.json && \
  cmp build/vec-a/$f.json tests/vectors/$f.json || exit 1; \
done
vectors-check: deterministic and matching tests/vectors

$ shasum -a 256 tests/vectors/*.json
e4c5d5c627bf066372216525789137058e5c416411ae2f30447a676aa3bdd1a4  proofs.json
1e9190272d2caced8cef32123bcdd9da6eb72f0756b379c8d885a8fd2bb6ad28  state.json
999a9df0d28d06ed51aa192557b5e2fb5d8616871b8acf82f47be4cf37acb95a  state_signature.json   (changes every run)
737026b390f2103b95bc1f8d9ea4f0e3364122ff9618678994f3b656f8257f6c  transactions.json
```

Two problems found and fixed in the generator during the run, recorded for
honesty: (1) the first proof check failed because `VerifiableSQLEntry` carries
the `M.` key, not the hashed `R.` key (difference F5 below); (2) `proofs.json`
differed between runs until protobuf marshalling was made deterministic (Go
map order in `VerifiableSQLEntry`'s id maps).

### Where immudb matches the plan

Confirmed byte for byte by the generator's checks: entry digest
(`mdLen(2) ‖ md ‖ keyLen(2) ‖ key ‖ sha256(value)`), inner hash field order,
`Alh = sha256(id ‖ PrevAlh ‖ innerHash)`, header version 1, signed-state
payload (`nameLen(4) ‖ name ‖ txID(8) ‖ Alh`), `BlTxID = id - 1` in every
transaction, one entry for a row changed twice in one transaction, NULL
columns omitted from the row value, FLOAT encoded as IEEE-754 bit for bit,
updates and deletes as new entries under the same `R.` key, only `R.` and
`CTL.` keys in transactions (no `M.` index entries; those are derived by the
indexer).

### Where the layout differs from, or is more specific than, `docs/plan.md`

| # | Plan says | immudb does | Consequence |
| --- | --- | --- | --- |
| F1 | Delete: "an entry under the same key whose metadata carries immudb's deleted attribute" | md is `00` (attribute code 0, no payload) **and the value is the row's full last encoded value**, not empty | The plan's delete trigger `immu_record(1, 3, 1, OLD.id)` passes only the key, so it cannot produce the value immudb writes. It must pass all `OLD` columns. Needs a plan change |
| F2 | Row key: "each key value in immudb's sortable key encoding" | Each key value is preceded by a non-NULL marker `0x80`. INTEGER: `uint64(v XOR 1<<63)`, 8 bytes. VARCHAR[n]: bytes, zero-padded to n, then length (4) | Detail, consistent with the plan's "declared maximum length" rule for TEXT keys |
| F3 | `immu_enable()` writes catalog entries for the table and its columns | `CREATE TABLE` writes `CTL.INDEX` (primary key), then one `CTL.COLUMN` per column, then `CTL.TABLE`, in that order, not key order | `immu_enable()` must also write `CTL.INDEX` for the primary key, and in Gate A the order immudb uses should be reproduced first |
| F4 | `_immu_columns.nullable` | Column flag byte: bit 0 means NOT NULL (immudb names it `nullableFlag`), bit 1 auto-increment, bit 2 has-default (which switches the value to a second layout). The primary-key column is **not** flagged NOT NULL. The type is spelled in the key as ASCII (`INTEGER`, `VARCHAR`, `FLOAT`, `BLOB`). `maxLen` is 8 for INTEGER and FLOAT, 0 for unbounded VARCHAR and BLOB | Detail for the catalog encoder |
| F5 | `immu_verifiable_sql_get` returns `VerifiableSQLEntry`; verifier checks "entry's key equals the key rebuilt" | `VerifiableSQLEntry.sqlEntry.key` is the `M.` mapped primary-index key (`02 'M.' tableID indexID pk pk`), not the `R.` key that was hashed. immudb's `VerifyRow` ignores it and rebuilds the `R.` key from table id and pk values | The extension must emit the `M.` key in that field to look like immudb; the C verifier must hash the rebuilt `R.` key, as the plan's step 4 already implies |
| F6 | ALTER: rename "adds a new row", drop "records the drop" | Rename writes the same `CTL.COLUMN` key again (same id, same type) with the new name. Drop writes that `CTL.COLUMN` key with md `00` (deleted) and an empty value. Add writes a new `CTL.COLUMN` key. No `CTL.TABLE` entry in ALTER transactions | Consistent with the plan; now pinned |
| F7 | Export format not described | `hdrLen(4) ‖ header ‖ {keyLen(2) key mdLen(2) md valueLen(4) value}* ‖ 0x0001 ‖ truncated(1)` | Note the key-before-metadata order in export, opposite to the digest |
| F8 | "Signed state ... ECDSA P-256" | Signature is ASN.1 DER `(r, s)`; the public key in the message is the uncompressed point (65 bytes). immudb signs with `crypto/rand`, so signatures are not reproducible | Signature vectors are checked by verification, not by bytes |
| F9 | `BlTxID` always `tx_id - 1` | True in this run. In immudb in general `BlTxID = aht.Size()` at commit time, which can lag; the replica accepts any `BlTxID < id` whose `BlRoot` matches its own tree | No change; the plan's choice is a valid special case |

### Not covered by Gate F

- Multi-column primary keys, NULL in a key column (marker other than `0x80`).
- Tables with a `UNIQUE` column. The plan allows them; immudb would model a
  secondary index (`CTL.INDEX` with index id > 0). Not generated.
- `DEFAULT` values (the second `CTL.COLUMN` value layout), auto-increment.
- Header version 0, transaction metadata (Gate B covers `extra`), truncated
  transactions, transactions near the 1,024-entry limit.
- Signature bytes are not pinned (randomised); only verification is.

---

## Gate A: replication spike with hand-built transactions

**Verdict: pass.** All seven steps succeed against an unmodified immudb server
built from the pinned commit.

### What was built

- `spike/replicate/txbuild`: header, entry digest, `Eh`, inner hash, `Alh`,
  export bytes, RFC 6962 tree, SQL row keys and values, catalog entries.
  Standard library only. `go list -deps ./txbuild` lists no immudb package
  (command and output below).
- `spike/replicate/script`: the Gate F script as logical operations (table
  definitions and full row states). No bytes are taken from the vectors.
- `spike/replicate/cmd/check` (step 1): builds the 14 transactions and compares
  every entry field, header field, header bytes, export bytes and tree root
  with `tests/vectors/transactions.json`.
- `spike/replicate/cmd/drive` (steps 2 to 7): starts `build/bin/immudb`
  (built from the clone at the pinned commit, `make immudb`) on
  127.0.0.1:3323 with the Gate F test signing key, and uses the unmodified
  immudb Go client for transport, SQL and verification. Transactions are sent
  with `skip-integrity-check=false` and `wait-for-indexing=true`, so the server
  recomputes `Eh` and checks `PrevAlh` and `BlRoot` itself.

The hand-built transactions carry the fixed timestamp `1763164800`, so they
are byte-identical to the Gate F vectors.

### Commands and output

```
$ cd spike/replicate && go list -deps ./txbuild | grep -c codenotary
0

$ make test        (exit status 0; Gate F part shown above, Gate A part below)
cd spike/replicate && go run ./cmd/check -vectors ../../tests/vectors
tx  1 create_orders        entries=5 export=350 bytes alh=78d10ba6… ok
tx  2 create_tags          entries=5 export=344 bytes alh=ed0c3684… ok
tx  3 insert_one           entries=1 export=215 bytes alh=53d37909… ok
tx  4 insert_multi_tx      entries=3 export=380 bytes alh=63b38907… ok
tx  5 insert_negative_key  entries=1 export=214 bytes alh=89818fdf… ok
tx  6 update               entries=1 export=215 bytes alh=aa9211c5… ok
tx  7 delete               entries=1 export=202 bytes alh=4d8f88d6… ok
tx  8 add_column           entries=1 export=183 bytes alh=886f06b2… ok
tx  9 update_new_column    entries=1 export=228 bytes alh=f4c20329… ok
tx 10 rename_column        entries=1 export=185 bytes alh=7a1af9b7… ok
tx 11 drop_column          entries=1 export=175 bytes alh=2e192559… ok
tx 12 insert_after_drop    entries=1 export=219 bytes alh=4fb452f0… ok
tx 13 same_row_twice       entries=1 export=219 bytes alh=18e97b71… ok
tx 14 delete_tag           entries=1 export=232 bytes alh=ea643f27… ok
replicate-check: all 14 hand-built transactions match the vectors byte for byte
rm -f build/gateA-immudb.log
cd spike/replicate && go run ./cmd/drive -immudb ../../build/bin/immudb -data ../../build/gateA-data

== step 1: hand-built transactions (see make replicate-check for the byte comparison)
   tx  1 create_orders        5 entries, 350 export bytes
   tx  2 create_tags          5 entries, 344 export bytes
   tx  3 insert_one           1 entries, 215 export bytes
   tx  4 insert_multi_tx      3 entries, 380 export bytes
   tx  5 insert_negative_key  1 entries, 214 export bytes
   tx  6 update               1 entries, 215 export bytes
   tx  7 delete               1 entries, 202 export bytes
   tx  8 add_column           1 entries, 183 export bytes
   tx  9 update_new_column    1 entries, 228 export bytes
   tx 10 rename_column        1 entries, 185 export bytes
   tx 11 drop_column          1 entries, 175 export bytes
   tx 12 insert_after_drop    1 entries, 219 export bytes
   tx 13 same_row_twice       1 entries, 219 export bytes
   tx 14 delete_tag           1 entries, 232 export bytes

== step 2: start immudb at the pinned commit and create a replica database
   server pid 31405 listening on 3323
   ok   database "ledger" created with replica=true and no primary configured

== step 3: send the hand-built transactions through replicateTx (integrity checks on)
   ok   tx  1 create_orders        accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  2 create_tags          accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  3 insert_one           accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  4 insert_multi_tx      accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  5 insert_negative_key  accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  6 update               accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  7 delete               accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  8 add_column           accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  9 update_new_column    accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 10 rename_column        accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 11 drop_column          accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 12 insert_after_drop    accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 13 same_row_twice       accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 14 delete_tag           accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   server state = tx 14, alh ea643f278bd553072aea9a033c8d9128c9c76b3a2bf79425e98b2e143fc58362 (equals hand-built Alh)

== step 4: query the replica with SQL
   ok   SELECT id, client, total FROM orders ORDER BY id -> [(orders.id) (orders.client) (orders.total)] [[-5 neg 0] [1 acme 130.25] [3 initech -0.5] [4 umbrella 2.5]]
   ok   SELECT name FROM tags -> [(tags.name)] []
   ok   SELECT id, client, total FROM orders BEFORE TX 7 ORDER BY id -> [(orders.id) (orders.client) (orders.total)] [[-5 neg 0] [1 acme 130.25] [2 globex <nil>] [3 initech -0.5]]

== step 5: restart the server and query again
   server pid 31405 stopped
   server pid 31407 listening on 3323
   ok   server state = tx 14, alh ea643f278bd553072aea9a033c8d9128c9c76b3a2bf79425e98b2e143fc58362 (equals hand-built Alh)
   ok   SELECT id, client, total FROM orders ORDER BY id -> [(orders.id) (orders.client) (orders.total)] [[-5 neg 0] [1 acme 130.25] [3 initech -0.5] [4 umbrella 2.5]]

== step 6: promote the replica to primary, then write through normal SQL
   ok   database "ledger" promoted (replica=false)
   ok   insert committed as tx 15 (BlTxID 14, PrevAlh ea643f278bd553072aea9a033c8d9128c9c76b3a2bf79425e98b2e143fc58362)
   ok   new tx chains onto hand-built tx 14 (PrevAlh = its Alh)
   ok   server BlRoot equals hand-built tree root over tx 1..14
   ok   SELECT id, client, total FROM orders ORDER BY id -> [(orders.id) (orders.client) (orders.total)] [[-5 neg 0] [1 acme 130.25] [3 initech -0.5] [4 umbrella 2.5] [5 after-promotion 9]]

== step 7: verify rows with the unmodified immudb Go client (VerifyRow), signed state checked
   ok   VerifyRow orders id=1 (hand-built)
   ok   VerifyRow orders id=-5 (hand-built)
   ok   VerifyRow orders id=4 (hand-built)
   ok   VerifyRow orders id=3 (hand-built)
   ok   VerifyRow orders id=5 (written by the server after promotion)
   ok   VerifiedTxByID 1 (5 entries)
   ok   VerifiedTxByID 7 (1 entries)
   ok   VerifiedTxByID 14 (1 entries)

gate A: all steps passed
   server pid 31407 stopped
```

The driver's first two runs failed for harness reasons, recorded for honesty:
(1) the server never started because `--logfile` is resolved under the data
dir; output is now captured directly; (2) step 7 failed with "no such file or
directory" because the immudb client does not create its state directory; the
driver now creates it. Neither touched the transactions or the server.

### Found while building: genesis `PrevAlh`

The first step-1 comparison failed on tx 1 only: every entry, digest and `Eh`
matched, but `PrevAlh` did not. immudb uses **SHA-256 of the empty string**
(`e3b0c442…b855`) as the `PrevAlh` of transaction 1, not 32 zero bytes. `BlRoot`
of tx 1 is zero bytes. The plan does not specify the genesis value. After that
one fix all 14 transactions matched byte for byte.

### What the server required that the plan does not mention

| # | Requirement | Evidence |
| --- | --- | --- |
| A1 | Genesis `PrevAlh` = `sha256("")` | Step 1 mismatch above; server checks `PrevAlh` against its own precommitted `Alh` |
| A2 | The target database must be created as a replica (`replica=true`). It needs no primary address. With a primary configured, or on a non-replica, `ReplicateTx` is refused (`ErrReplicationInProgress`, `ErrNotReplica`) | Step 2; the refusals are from reading `pkg/server/stream_replication.go` and `pkg/database/database.go`, **not tested** |
| A3 | Transport is the gRPC streaming RPC `ReplicateTx(stream Chunk)`, framed by immudb's `pkg/stream` (first chunk starts with the 8-byte message length), with options in gRPC metadata (`skip-integrity-check`, `wait-for-indexing`), inside an authenticated session on that database | Step 3. The shipper (plan level 3) must implement this framing and a session login; the plan only names `replicateTx` |
| A4 | `BlRoot` must equal the server's own tree root at `BlTxID`, `PrevAlh` must equal its last `Alh`, `Eh` is recomputed from the entries, entry count and tx metadata must match the header | Step 3, plus `embedded/store/immustore.go` `precommit` |
| A5 | Timestamps are taken as given. Fourteen transactions with the same timestamp, a year before the server's clock, were accepted; nothing checks monotonicity or clock skew | Step 3 |
| A6 | Catalog: `CTL.INDEX` (primary key), `CTL.COLUMN` per column, `CTL.TABLE`, in immudb's order, were sufficient for SQL queries, time travel, restart and `VerifyRow`. Other orders not tried here (Gate B) | Steps 4, 5, 7 |
| A7 | Index handling: no `M.` index entries are needed in transactions; the server derives the primary index from `R.` keys and serves `VerifiableSQLGet` with the `M.` key (Gate F, F5) | Steps 4 and 7 |
| A8 | Promotion is `UpdateDatabaseV2(replica=false)` with no restart. The server's next transaction chains onto the hand-built history (`PrevAlh` = tx 14 `Alh`, `BlTxID` 14, `BlRoot` equal to the hand-built tree root) | Step 6 |
| A9 | A row whose latest value still contains a dropped column id (orders id=3, written before `DROP COLUMN note`) passes `VerifyRow`; immudb's decoder skips the dropped id, as the plan assumes | Step 7 |

### Not covered by Gate A

- Entry order other than immudb's own, and the metadata `extra` field (Gate B).
- Limits: maximum key length, value length, entries per transaction, and
  `maxActiveTransactions` were not exercised; all transactions were small.
- Transactions with truncated values, header version 0, `skip-integrity-check`
  left at `true` (only `false` was used, the stricter setting).
- A replica that also has a primary configured, a non-replica target, and
  a non-admin user: read from source only, not run.
- Concurrency or load: transactions were sent one at a time.
- Tables with secondary (`UNIQUE`) indexes, multi-column primary keys,
  defaults, NULL key values.
- Signatures were checked by the client (`WithServerSigningPubKey`), but the
  hand-built side does not sign anything; signing is Phase 1.

---

## Gate B: key order and the metadata `extra` field

**Verdict: pass** on the gate's criteria: Gate A steps 1 to 7 all succeed with
entries in key order and a 33-byte `extra` in every transaction. **Finding:**
on such a database, any SQL query that selects immudb's `_tx_metadata`
system column fails. The plan's claim that immudb ignores `extra` holds for
verifiers but not for the SQL engine. Details and an option that avoids it are
below. The fallback from the plan (root as an ordinary entry) was not needed
and not tested, because `extra` was not rejected.

### What was built

- `spike/vectors/keyorder_extra.go`: immudb's own store commits the entries
  of `transactions.json`, sorted byte-wise by key, with tx metadata
  `extra = 0x01 ‖ sha256("immu-sqlite gate B " + id)` (33 bytes), at the fixed
  timestamp. Output: `tests/vectors/keyorder_extra.json`, same fields as
  `transactions.json`. immudb kept the given entry order (the generator checks
  this) and `BlTxID = id - 1` throughout. Part of `make vectors-check`
  (deterministic across two runs).
- `txbuild.TxMdExtra`, `txbuild.SortByKey`, `script.GateB`: the hand-built
  side, still standard library only.
- `cmd/check -gate b` (step 1) and `cmd/drive -gate b` (steps 2 to 7). The
  driver also checks that the server returns the same `extra` in each
  transaction header, and runs a `_tx_metadata` probe (not one of the seven
  steps; reported, never counted as pass or fail).

### Bytes

Transaction metadata with only `extra` is 36 bytes:
`01` (attribute code) ‖ `0021` (length 33) ‖ the 33 bytes. With it the header
grows from 128 to 164 bytes and each export by 36 bytes. Both the inner hash
and the header bytes include it, as the plan says.

### Commands and output

```
$ make test        (exit status 0; Gate B parts shown)
cd spike/replicate && go run ./cmd/check -gate b -vectors ../../tests/vectors
tx  1 create_orders        entries=5 export=386 bytes alh=9a860b94… ok
tx  2 create_tags          entries=5 export=380 bytes alh=592a4683… ok
tx  3 insert_one           entries=1 export=251 bytes alh=2c101b01… ok
tx  4 insert_multi_tx      entries=3 export=416 bytes alh=d7c8c648… ok
tx  5 insert_negative_key  entries=1 export=250 bytes alh=c5d93f00… ok
tx  6 update               entries=1 export=251 bytes alh=8d4c9d95… ok
tx  7 delete               entries=1 export=238 bytes alh=c7b157bb… ok
tx  8 add_column           entries=1 export=219 bytes alh=3e312be7… ok
tx  9 update_new_column    entries=1 export=264 bytes alh=e9e29f0c… ok
tx 10 rename_column        entries=1 export=221 bytes alh=29f08af1… ok
tx 11 drop_column          entries=1 export=211 bytes alh=c2abf32c… ok
tx 12 insert_after_drop    entries=1 export=255 bytes alh=74ce6525… ok
tx 13 same_row_twice       entries=1 export=255 bytes alh=c2c455f8… ok
tx 14 delete_tag           entries=1 export=268 bytes alh=84c45d4b… ok
replicate-check (gate b, keyorder_extra.json): all 14 hand-built transactions match the vectors byte for byte

cd spike/replicate && go run ./cmd/drive -gate b -immudb ../../build/bin/immudb -data ../../build/gateB-data
gate b

== step 1: hand-built transactions (see make replicate-check for the byte comparison)
   tx  1 create_orders        5 entries, 386 export bytes
   tx  2 create_tags          5 entries, 380 export bytes
   tx  3 insert_one           1 entries, 251 export bytes
   tx  4 insert_multi_tx      3 entries, 416 export bytes
   tx  5 insert_negative_key  1 entries, 250 export bytes
   tx  6 update               1 entries, 251 export bytes
   tx  7 delete               1 entries, 238 export bytes
   tx  8 add_column           1 entries, 219 export bytes
   tx  9 update_new_column    1 entries, 264 export bytes
   tx 10 rename_column        1 entries, 221 export bytes
   tx 11 drop_column          1 entries, 211 export bytes
   tx 12 insert_after_drop    1 entries, 255 export bytes
   tx 13 same_row_twice       1 entries, 255 export bytes
   tx 14 delete_tag           1 entries, 268 export bytes

== step 2: start immudb at the pinned commit and create a replica database
   server pid 32763 listening on 3323
   ok   database "ledger" created with replica=true and no primary configured

== step 3: send the hand-built transactions through replicateTx (integrity checks on)
   ok   tx  1 create_orders        accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  2 create_tags          accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  3 insert_one           accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  4 insert_multi_tx      accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  5 insert_negative_key  accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  6 update               accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  7 delete               accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  8 add_column           accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  9 update_new_column    accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 10 rename_column        accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 11 drop_column          accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 12 insert_after_drop    accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 13 same_row_twice       accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 14 delete_tag           accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   server state = tx 14, alh 84c45d4b000d5541f430b3f7bb826021a6edeb633e3a14eb61a02288e065e813 (equals hand-built Alh)

== step 4: query the replica with SQL
   ok   SELECT id, client, total FROM orders ORDER BY id -> [(orders.id) (orders.client) (orders.total)] [[-5 neg 0] [1 acme 130.25] [3 initech -0.5] [4 umbrella 2.5]]
   ok   SELECT name FROM tags -> [(tags.name)] []
   PROBE SELECT id, _tx_metadata FROM orders ORDER BY id -> error: invalid transaction metadata: corrupted metadata
   ok   SELECT id, client, total FROM orders BEFORE TX 7 ORDER BY id -> [(orders.id) (orders.client) (orders.total)] [[-5 neg 0] [1 acme 130.25] [2 globex <nil>] [3 initech -0.5]]

== step 5: restart the server and query again
   server pid 32763 stopped
   server pid 32765 listening on 3323
   ok   server state = tx 14, alh 84c45d4b000d5541f430b3f7bb826021a6edeb633e3a14eb61a02288e065e813 (equals hand-built Alh)
   ok   SELECT id, client, total FROM orders ORDER BY id -> [(orders.id) (orders.client) (orders.total)] [[-5 neg 0] [1 acme 130.25] [3 initech -0.5] [4 umbrella 2.5]]

== step 6: promote the replica to primary, then write through normal SQL
   ok   database "ledger" promoted (replica=false)
   ok   insert committed as tx 15 (BlTxID 14, PrevAlh 84c45d4b000d5541f430b3f7bb826021a6edeb633e3a14eb61a02288e065e813)
   ok   new tx chains onto hand-built tx 14 (PrevAlh = its Alh)
   ok   server BlRoot equals hand-built tree root over tx 1..14
   ok   SELECT id, client, total FROM orders ORDER BY id -> [(orders.id) (orders.client) (orders.total)] [[-5 neg 0] [1 acme 130.25] [3 initech -0.5] [4 umbrella 2.5] [5 after-promotion 9]]

== step 7: verify rows with the unmodified immudb Go client (VerifyRow), signed state checked
   ok   VerifyRow orders id=1 (hand-built)
   ok   VerifyRow orders id=-5 (hand-built)
   ok   VerifyRow orders id=4 (hand-built)
   ok   VerifyRow orders id=3 (hand-built)
   ok   VerifyRow orders id=5 (written by the server after promotion)
   ok   VerifiedTxByID 1 (5 entries)
   ok   VerifiedTxByID 7 (1 entries)
   ok   VerifiedTxByID 14 (1 entries)

gate b: all steps passed
   server pid 32765 stopped
```

Gate B step 1 matched on the first run. The `vectors-check` output includes
`keyorder_extra.json` (see the Makefile loop).

### Finding: `_tx_metadata` and the `extra` field

`_tx_metadata` probe, same query on three databases (from the run above):

```
   PROBE SELECT id, _tx_metadata FROM orders ORDER BY id -> 4 rows, first: [n:-5 null:NULL_VALUE]
   PROBE SELECT id, _tx_metadata FROM orders ORDER BY id -> error: invalid transaction metadata: corrupted metadata
   PROBE SELECT id, _tx_metadata FROM orders ORDER BY id -> 4 rows, first: [n:-5 s:"{\"immu.idx\":\"\\u0001'w\\ufffd\\ufffd̉\\u001a\\t\\ufffd^\\ufffdpFGH,\\\\u\\f\\ufffd(\\u001f\\ufffd\\ufffd?\\ufffd@\x7fUb+\\ufffd\"}"]
```

(in order: Gate A, no extra; Gate B, raw 33-byte extra; exploratory, wrapped extra)

- immudb uses `extra` for its own purpose: request metadata
  (`schema.Metadata`, a list of `lenK-1 ‖ lenV-1 ‖ key ‖ value`, at most 256
  bytes), written by the server and parsed by the SQL engine
  (`pkg/database/database.go` `parseTxMetadata`, `embedded/sql/row_reader.go`).
- The parse happens only when a query selects `_tx_metadata`. Ordinary
  queries, time travel, restart, promotion, `VerifyRow` and `VerifiedTxByID`
  are unaffected (all passed above).
- A raw 33-byte root is not valid `schema.Metadata`, so those queries fail for
  every row whose latest transaction carries it.

**Exploratory option (not a gate run, no immudb-generated vector):**
`-gate bmeta` wraps the same 33 bytes as one `schema.Metadata` entry with key
`immu.idx` (43 bytes of `extra`). All seven steps pass and `_tx_metadata`
returns `{"immu.idx": ...}`. The raw bytes are rendered lossily in that JSON
(invalid UTF-8 becomes U+FFFD), so a hex value (about 76 bytes) would be
cleaner. Output:

```
cd spike/replicate && go run ./cmd/drive -gate bmeta -immudb ../../build/bin/immudb -data ../../build/gateBmeta-data
gate bmeta

== step 1: hand-built transactions (see make replicate-check for the byte comparison)
   tx  1 create_orders        5 entries, 396 export bytes
   tx  2 create_tags          5 entries, 390 export bytes
   tx  3 insert_one           1 entries, 261 export bytes
   tx  4 insert_multi_tx      3 entries, 426 export bytes
   tx  5 insert_negative_key  1 entries, 260 export bytes
   tx  6 update               1 entries, 261 export bytes
   tx  7 delete               1 entries, 248 export bytes
   tx  8 add_column           1 entries, 229 export bytes
   tx  9 update_new_column    1 entries, 274 export bytes
   tx 10 rename_column        1 entries, 231 export bytes
   tx 11 drop_column          1 entries, 221 export bytes
   tx 12 insert_after_drop    1 entries, 265 export bytes
   tx 13 same_row_twice       1 entries, 265 export bytes
   tx 14 delete_tag           1 entries, 278 export bytes

== step 2: start immudb at the pinned commit and create a replica database
   server pid 32772 listening on 3323
   ok   database "ledger" created with replica=true and no primary configured

== step 3: send the hand-built transactions through replicateTx (integrity checks on)
   ok   tx  1 create_orders        accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  2 create_tags          accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  3 insert_one           accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  4 insert_multi_tx      accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  5 insert_negative_key  accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  6 update               accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  7 delete               accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  8 add_column           accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx  9 update_new_column    accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 10 rename_column        accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 11 drop_column          accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 12 insert_after_drop    accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 13 same_row_twice       accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   tx 14 delete_tag           accepted, server header id/ts/Eh/BlTxID/PrevAlh match
   ok   server state = tx 14, alh 48e6f1c7b22b22450c452fe222651ce3c3374e42c8055441338bc8fee878bee3 (equals hand-built Alh)

== step 4: query the replica with SQL
   ok   SELECT id, client, total FROM orders ORDER BY id -> [(orders.id) (orders.client) (orders.total)] [[-5 neg 0] [1 acme 130.25] [3 initech -0.5] [4 umbrella 2.5]]
   ok   SELECT name FROM tags -> [(tags.name)] []
   PROBE SELECT id, _tx_metadata FROM orders ORDER BY id -> 4 rows, first: [n:-5 s:"{\"immu.idx\":\"\\u0001'w\\ufffd\\ufffd̉\\u001a\\t\\ufffd^\\ufffdpFGH,\\\\u\\f\\ufffd(\\u001f\\ufffd\\ufffd?\\ufffd@\x7fUb+\\ufffd\"}"]
   ok   SELECT id, client, total FROM orders BEFORE TX 7 ORDER BY id -> [(orders.id) (orders.client) (orders.total)] [[-5 neg 0] [1 acme 130.25] [2 globex <nil>] [3 initech -0.5]]

== step 5: restart the server and query again
   server pid 32772 stopped
   server pid 32773 listening on 3323
   ok   server state = tx 14, alh 48e6f1c7b22b22450c452fe222651ce3c3374e42c8055441338bc8fee878bee3 (equals hand-built Alh)
   ok   SELECT id, client, total FROM orders ORDER BY id -> [(orders.id) (orders.client) (orders.total)] [[-5 neg 0] [1 acme 130.25] [3 initech -0.5] [4 umbrella 2.5]]

== step 6: promote the replica to primary, then write through normal SQL
   ok   database "ledger" promoted (replica=false)
   ok   insert committed as tx 15 (BlTxID 14, PrevAlh 48e6f1c7b22b22450c452fe222651ce3c3374e42c8055441338bc8fee878bee3)
   ok   new tx chains onto hand-built tx 14 (PrevAlh = its Alh)
   ok   server BlRoot equals hand-built tree root over tx 1..14
   ok   SELECT id, client, total FROM orders ORDER BY id -> [(orders.id) (orders.client) (orders.total)] [[-5 neg 0] [1 acme 130.25] [3 initech -0.5] [4 umbrella 2.5] [5 after-promotion 9]]

== step 7: verify rows with the unmodified immudb Go client (VerifyRow), signed state checked
   ok   VerifyRow orders id=1 (hand-built)
   ok   VerifyRow orders id=-5 (hand-built)
   ok   VerifyRow orders id=4 (hand-built)
   ok   VerifyRow orders id=3 (hand-built)
   ok   VerifyRow orders id=5 (written by the server after promotion)
   ok   VerifiedTxByID 1 (5 entries)
   ok   VerifiedTxByID 7 (1 entries)
   ok   VerifiedTxByID 14 (1 entries)

gate bmeta: all steps passed
   server pid 32773 stopped
```

Open point for the owner: immudb servers can be configured to write their own
request metadata into `extra`; how an immu-sqlite root would coexist with that
on a promoted replica is not tested.

### Not covered by Gate B

- The plan's fallback (root as an ordinary entry under a reserved key): not
  needed, not run.
- `extra` sizes other than 33 and 43 bytes, and the 256-byte maximum.
- Entry orders other than immudb's and byte-wise key order.
- A promoted replica whose server writes its own request metadata.
- Everything listed under "Not covered by Gate A" still applies.

---

## Gate C: committed-only publication

**Verdict: pass.** Every case in `docs/phase0.md` has a test, and all 69 checks
pass in both rollback-journal (`DELETE`) and `WAL` mode, on six consecutive
runs. **Finding:** the plan's durability rule checks `synchronous` on the
publishing connection only. A commit made on another connection with
`synchronous = OFF` is published (probe below). That is a gap in the plan,
not in the tested rules.

### What was built

`spike/publication/pub.c` (C99, linked statically with the pinned
amalgamation) implements the plan's write path and publication rules in
miniature:

- `immu_record(value)` (called from an `AFTER INSERT` trigger): on the first
  change in a SQLite transaction it inserts a `_immu_tx` row (`tx_id = max + 1`,
  `owner` = random per-connection id) and sets an in-transaction flag, which
  the commit and rollback hooks clear. On every call it checks that its row
  still exists and recreates it if not. It appends the value as the next
  entry. It refuses to run outside a write transaction.
- `immu_state()`: fails if `sqlite3_txn_state(db, NULL) == SQLITE_TXN_WRITE`,
  fails if `PRAGMA main.synchronous < 2`, never writes, and returns the whole
  ledger as text (`"1:a|2:b,c"`).

`spike/publication/test_publication.c` runs every case in both journal modes.
The kill case forks a writer, makes it insert until pages leave the cache
(`cache_size = 10`, 3,000 rows of about 107 bytes), confirms the hot journal or
uncommitted WAL frames are on disk, sends `SIGKILL`, and reopens the file.

Not in this spike: hook-displacement detection (Gate D), finalizing, hashing.

### Commands and output

```
$ make gate-c      (exit status 0)
rm -rf build/gateC && mkdir -p build/gateC
build/test_publication build/gateC
SQLite 3.54.1 (source 2026-10-16 14:45:20 )

== journal_mode delete
 C1 publication fails inside a write transaction on the same connection
  ok   [delete] after autocommit insert: state "1:a" (want "1:a")
  ok   [delete] BEGIN + insert, uncommitted: immu: publication inside a write transaction
  ok   [delete] after COMMIT: state "1:a|2:b" (want "1:a|2:b")
  ok   [delete] BEGIN IMMEDIATE, nothing written yet: immu: publication inside a write transaction
  ok   [delete] deferred BEGIN with no write is a read transaction: allowed: state "1:a|2:b" (want "1:a|2:b")
  ok   [delete] publication called from a writing statement: immu: publication inside a write transaction
 C2 a second connection sees only committed data
  ok   [delete] reader while writer holds uncommitted tx 2: state "1:a" (want "1:a")
  ok   [delete] reader after writer COMMIT: state "1:a|2:b,c" (want "1:a|2:b,c")
 C3 publication fails when PRAGMA synchronous is below FULL
  ok   [delete] synchronous = OFF: immu: publication requires PRAGMA synchronous FULL or EXTRA
  ok   [delete] synchronous = NORMAL: immu: publication requires PRAGMA synchronous FULL or EXTRA
  ok   [delete] synchronous = FULL: state "1:a" (want "1:a")
  ok   [delete] synchronous = EXTRA: state "1:a" (want "1:a")
  PROBE [delete] writer synchronous=OFF, publisher FULL: published "1:a|2:written-with-sync-off"
 C4 rolled-back work is never published, including ROLLBACK TO
  ok   [delete] other connection during tx 2 (to be rolled back): state "1:a" (want "1:a")
  ok   [delete] after ROLLBACK: state "1:a" (want "1:a")
  ok   [delete] next tx reuses id 2 and holds only its own entry: state "1:a|2:c" (want "1:a|2:c")
  ok   [delete] tx row created after savepoint, rolled back, recreated: state "1:a|2:c|3:e" (want "1:a|2:c|3:e")
  ok   [delete] entries after savepoint rolled back, earlier kept: state "1:a|2:c|3:e|4:f" (want "1:a|2:c|3:e|4:f")
  ok   [delete] only change rolled back to savepoint: no tx: state "1:a|2:c|3:e|4:f" (want "1:a|2:c|3:e|4:f")
  ok   [delete] SAVEPOINT used as BEGIN, rolled back: state "1:a|2:c|3:e|4:f" (want "1:a|2:c|3:e|4:f")
  ok   [delete] nested savepoints then full ROLLBACK: state "1:a|2:c|3:e|4:f" (want "1:a|2:c|3:e|4:f")
  ok   [delete] autocommit multi-row insert fails on 2nd row: UNIQUE constraint failed: t.v
  ok   [delete] after failed autocommit statement: state "1:a|2:c|3:e|4:f" (want "1:a|2:c|3:e|4:f")
  ok   [delete] multi-row insert fails inside BEGIN: UNIQUE constraint failed: t.v
  ok   [delete] failed statement undone, next change recreates tx row: state "1:a|2:c|3:e|4:f|5:o" (want "1:a|2:c|3:e|4:f|5:o")
 C5 writer process killed with SIGKILL mid-transaction, changes spilled to disk
  ok   [delete] before: state "1:a" (want "1:a")
    killed pid 34910: db 20480 -> 1175552 bytes, journal 22016 bytes at kill
  ok   [delete] hot journal present and pages spilled into the db file at kill time
  ok   [delete] integrity_check after recovery: ok
  ok   [delete] killed tx is absent, nothing partial: state "1:a" (want "1:a")
  ok   [delete] next tx after recovery reuses id 2: state "1:a|2:after" (want "1:a|2:after")
 C5 writer process killed with SIGKILL right after COMMIT returned
  ok   [delete] before: state "1:a" (want "1:a")
    killed pid 34911: db 20480 -> 20480 bytes, journal -1 bytes at kill
  ok   [delete] integrity_check after recovery: ok
  ok   [delete] committed tx survives the kill: state "1:a|2:k00000,k00001,k00002" (want "1:a|2:k00000,k00001,k00002")
  ok   [delete] next tx after recovery is 3: state "1:a|2:k00000,k00001,k00002|3:after" (want "1:a|2:k00000,k00001,k00002|3:after")

== journal_mode wal
 C1 publication fails inside a write transaction on the same connection
  ok   [wal] after autocommit insert: state "1:a" (want "1:a")
  ok   [wal] BEGIN + insert, uncommitted: immu: publication inside a write transaction
  ok   [wal] after COMMIT: state "1:a|2:b" (want "1:a|2:b")
  ok   [wal] BEGIN IMMEDIATE, nothing written yet: immu: publication inside a write transaction
  ok   [wal] deferred BEGIN with no write is a read transaction: allowed: state "1:a|2:b" (want "1:a|2:b")
  ok   [wal] publication called from a writing statement: immu: publication inside a write transaction
 C2 a second connection sees only committed data
  ok   [wal] reader while writer holds uncommitted tx 2: state "1:a" (want "1:a")
  ok   [wal] reader after writer COMMIT: state "1:a|2:b,c" (want "1:a|2:b,c")
  ok   [wal] reader opens snapshot: state "1:a|2:b,c" (want "1:a|2:b,c")
  ok   [wal] reader inside its snapshot after another commit: state "1:a|2:b,c" (want "1:a|2:b,c")
  ok   [wal] reader after ending snapshot: state "1:a|2:b,c|3:d" (want "1:a|2:b,c|3:d")
 C3 publication fails when PRAGMA synchronous is below FULL
  ok   [wal] synchronous = OFF: immu: publication requires PRAGMA synchronous FULL or EXTRA
  ok   [wal] synchronous = NORMAL: immu: publication requires PRAGMA synchronous FULL or EXTRA
  ok   [wal] synchronous = FULL: state "1:a" (want "1:a")
  ok   [wal] synchronous = EXTRA: state "1:a" (want "1:a")
  PROBE [wal] writer synchronous=OFF, publisher FULL: published "1:a|2:written-with-sync-off"
 C4 rolled-back work is never published, including ROLLBACK TO
  ok   [wal] other connection during tx 2 (to be rolled back): state "1:a" (want "1:a")
  ok   [wal] after ROLLBACK: state "1:a" (want "1:a")
  ok   [wal] next tx reuses id 2 and holds only its own entry: state "1:a|2:c" (want "1:a|2:c")
  ok   [wal] tx row created after savepoint, rolled back, recreated: state "1:a|2:c|3:e" (want "1:a|2:c|3:e")
  ok   [wal] entries after savepoint rolled back, earlier kept: state "1:a|2:c|3:e|4:f" (want "1:a|2:c|3:e|4:f")
  ok   [wal] only change rolled back to savepoint: no tx: state "1:a|2:c|3:e|4:f" (want "1:a|2:c|3:e|4:f")
  ok   [wal] SAVEPOINT used as BEGIN, rolled back: state "1:a|2:c|3:e|4:f" (want "1:a|2:c|3:e|4:f")
  ok   [wal] nested savepoints then full ROLLBACK: state "1:a|2:c|3:e|4:f" (want "1:a|2:c|3:e|4:f")
  ok   [wal] autocommit multi-row insert fails on 2nd row: UNIQUE constraint failed: t.v
  ok   [wal] after failed autocommit statement: state "1:a|2:c|3:e|4:f" (want "1:a|2:c|3:e|4:f")
  ok   [wal] multi-row insert fails inside BEGIN: UNIQUE constraint failed: t.v
  ok   [wal] failed statement undone, next change recreates tx row: state "1:a|2:c|3:e|4:f|5:o" (want "1:a|2:c|3:e|4:f|5:o")
 C5 writer process killed with SIGKILL mid-transaction, changes spilled to disk
  ok   [wal] before: state "1:a" (want "1:a")
    killed pid 34912: db 20480 -> 20480 bytes, wal 1161872 bytes at kill
  ok   [wal] uncommitted frames were in the WAL at kill time
  ok   [wal] integrity_check after recovery: ok
  ok   [wal] killed tx is absent, nothing partial: state "1:a" (want "1:a")
  ok   [wal] next tx after recovery reuses id 2: state "1:a|2:after" (want "1:a|2:after")
 C5 writer process killed with SIGKILL right after COMMIT returned
  ok   [wal] before: state "1:a" (want "1:a")
    killed pid 34913: db 20480 -> 20480 bytes, wal 16512 bytes at kill
  ok   [wal] integrity_check after recovery: ok
  ok   [wal] committed tx survives the kill: state "1:a|2:k00000,k00001,k00002" (want "1:a|2:k00000,k00001,k00002")
  ok   [wal] next tx after recovery is 3: state "1:a|2:k00000,k00001,k00002|3:after" (want "1:a|2:k00000,k00001,k00002|3:after")

gate C: 69 passed, 0 failed
```

Run five more times with `build/test_publication build/gateC`: `69 passed,
0 failed` each time. `make test` (Gates F, A, B, C) exits 0.

One harness bug during development, recorded for honesty: the first run
aborted because a test buffer for the expected string was too small
(`want[256]`, fortify trap). The extension code was not involved.

### Results against the gate

| Requirement (`docs/phase0.md`) | Result |
| --- | --- |
| Fails inside a write transaction on the same connection | Yes, for `BEGIN` + insert, for `BEGIN IMMEDIATE` with nothing written yet, and when called from a writing statement (`INSERT INTO sink SELECT immu_state()`). A deferred `BEGIN` that has only read is a read transaction and is allowed; it sees its snapshot, like any reader |
| Sees only committed data from a second connection | Yes, in both modes. In WAL, a reader's open snapshot keeps showing its point in time after another commit |
| Fails when `synchronous` is below `FULL` | Yes for `OFF` and `NORMAL`; works for `FULL` and `EXTRA` |
| Nothing from a rolled-back transaction, including `ROLLBACK TO` | Yes: full `ROLLBACK` (id reused by the next tx, which holds only its own entry), `ROLLBACK TO` with the tx row created after the savepoint (recreated), entries after a savepoint with the row before it, `ROLLBACK TO` leaving no change (no tx), `SAVEPOINT` used as `BEGIN`, nested savepoints then `ROLLBACK`, a failed autocommit statement, and a failed statement inside `BEGIN` |
| Correct after the writer is killed mid-transaction | Yes. Journal mode: db grew 20,480 → 1,175,552 bytes and a 22,016-byte hot journal existed at the kill; WAL mode: 1,161,872 bytes of uncommitted WAL. After reopening: `integrity_check` ok, killed tx absent, next tx reuses id 2. Killed right after `COMMIT` returned: the tx is present, the next tx is 3 |

### Findings

| # | Finding | Evidence | Consequence |
| --- | --- | --- | --- |
| C1 | Durability depends on the writer's `synchronous`, but the plan checks the publisher's. A commit made with `synchronous = OFF` on another connection is published by a `FULL` connection | `PROBE` lines above, both modes | Proposed plan change 8: `immu_record()` also refuses unless `synchronous` is `FULL` or `EXTRA` on the writing connection |
| C2 | A failed statement inside `BEGIN` also removes a `_immu_tx` row created by that statement, with no rollback hook. The plan names only `ROLLBACK TO` | C4 case "failed statement undone, next change recreates tx row" | The per-call existence check the plan already requires covers it; wording only |
| C3 | `sqlite3_txn_state(db, NULL)` is the right test for "inside a write transaction". It counts `BEGIN IMMEDIATE` with nothing written as a write transaction | C1 case | Implementation note |

### Not covered by Gate C

- Power loss and OS crash. A process kill leaves the OS page cache intact, so
  it does not test `fsync`; the `synchronous` rule rests on SQLite's documented
  guarantee, not on a test here.
- Hook displacement, and `COMMIT` failing with `SQLITE_BUSY`. The commit hook
  fires before the commit is final; if the commit then fails, the transaction
  stays open while the in-transaction flag is already cleared, so the next
  change would start a second `_immu_tx` row in the same SQLite transaction.
  This is a boundary question for **Gate D** and is noted here so it is
  tested there.
- Attached databases, `journal_mode` `MEMORY`, `OFF` and `TRUNCATE`/`PERSIST`,
  `locking_mode = EXCLUSIVE`, shared-cache mode, multi-threaded use (built with
  `SQLITE_THREADSAFE=0`).
- Loading the spike as a run-time extension; it is statically linked.

---

## Gate D: transaction boundary detection

**Verdict: pass.** The plan's mechanism (commit and rollback hooks clear an
in-transaction flag; `immu_record()` re-registers them on every call and
poisons the connection if SQLite returns a pArg that is not its own) passes
every Gate D case in rollback-journal and WAL mode: 85 checks, 0 failures, on
four consecutive runs. It also passes three cases added because they could
break it: `COMMIT` returning `SQLITE_BUSY`, `COMMIT` failing after the commit
hook has run (14 fault points per mechanism, 12 of them reached), and a statement that rolls back the
whole transaction. Detection is reliable in everything tested.

**Findings:** the mechanism silently disables a host's own commit hook after
the next ledgered write, and costs the host one failed transaction each time
it installs one. A hook-free alternative, based on SQLite's public data-version
counter, passes the same cases (83 checks, 0 failures) without either
side effect. Both are proposed in `docs/plan-changes.md` (items 10, 11).

### What was built

`spike/boundary/boundary.c` has the Gate C write function with two
interchangeable boundary mechanisms, selected per connection:

- `hooks` (the plan): as above. `immu_chain_commit_hook(db, fn, arg)` stores
  a host hook that ours calls first; a non-zero return vetoes the commit, as
  with `sqlite3_commit_hook`.
- `dataversion` (alternative, for comparison only): no hooks. The
  transaction row remembers the main database's `SQLITE_FCNTL_DATA_VERSION`;
  a different value on a later call means a commit has become final since,
  so the change starts a new transaction.

Both modes keep Gate C's per-call check that the current `_immu_tx` row still
exists.

`spike/boundary/test_boundary.c` runs every case for both mechanisms in both
journal modes. It installs a fault-injecting VFS shim (test only) that fails
the Nth `xWrite` with `SQLITE_FULL` or the Nth `xSync` with
`SQLITE_IOERR_FSYNC`. The exit status reflects the plan's mechanism only.

### Why `SQLITE_BUSY` on `COMMIT` does not split a transaction

Gate C predicted a split: the hook clears the flag, `COMMIT` then fails with
`SQLITE_BUSY`, the transaction stays open, and the next change opens a second
`_immu_tx` row. The test (D6) shows no split. The reason is in the 3.54.1
source, `vdbeCommit`: SQLite takes the exclusive lock on every database
(`sqlite3PagerExclusiveLock`) **before** it calls `xCommitCallback`, so lock
contention returns `SQLITE_BUSY` before the hook runs. All commit I/O comes
after the hook. D10 injects faults into that I/O: in every case where the
fault was reached, SQLite ended the transaction itself (rolled back, data row
and ledger entry both absent, `integrity_check` ok). It never left a
transaction open after the hook had run.

### Commands and output

```
$ make gate-d      (exit status 0)
cc -std=c99 -O1 -g -Wall -Wextra -Ibuild/sqlite-amalgamation-3540100 -Ispike/boundary spike/boundary/boundary.c spike/boundary/test_boundary.c build/sqlite3.o -o build/test_boundary
rm -rf build/gateD && mkdir -p build/gateD
build/test_boundary build/gateD
SQLite 3.54.1

== mechanism hooks, journal_mode delete
 D1 two consecutive transactions are always seen as two
  ok   [hooks/delete] two autocommit inserts: ledger "1:a|2:b" (want "1:a|2:b")
  ok   [hooks/delete] two explicit transactions back to back: ledger "1:a|2:b|3:c|4:d" (want "1:a|2:b|3:c|4:d")
  ok   [hooks/delete] 50 more autocommit inserts: 54 transactions, max 1 entries each (want 54, 1)
 D2 several statements in one transaction are seen as one
  ok   [hooks/delete] four rows in three statements: ledger "1:a,b,c,d" (want "1:a,b,c,d")
  ok   [hooks/delete] reads between writes do not split: ledger "1:a,b,c,d|2:e,f" (want "1:a,b,c,d|2:e,f")
 D3 a host installs its own commit hook
  ok   [hooks/delete] between transactions: next write detects it and fails: immu: commit or rollback hook was replaced; ledgered writes fail until this transaction ends (use immu_chain_commit_hook)
  ok   [hooks/delete] the write after that succeeds
  ok   [hooks/delete] ledger: ledger "1:a|2:q" (want "1:a|2:q")
    host hook calls: 0 (our re-registration displaced it again)
  ok   [hooks/delete] commit happened unseen: next write in the next tx fails: immu: commit or rollback hook was replaced; ledgered writes fail until this transaction ends (use immu_chain_commit_hook)
  ok   [hooks/delete] connection stays poisoned until the transaction ends: immu: commit or rollback hook was replaced; ledgered writes fail until this transaction ends (use immu_chain_commit_hook)
  ok   [hooks/delete] after the transaction ends, writes work again
  ok   [hooks/delete] tx 1 gained no entries after its commit: ledger "1:a1|2:a4" (want "1:a1|2:a4")
 D4 a host hook and ours both run (immu_chain_commit_hook)
  ok   [hooks/delete] host hook ran on every commit: 3 calls (want 3)
  ok   [hooks/delete] ledger correct with host hook present: ledger "1:a|2:b,c|3:d" (want "1:a|2:b,c|3:d")
  ok   [hooks/delete] host hook vetoes the commit: constraint failed
  ok   [hooks/delete] vetoed tx absent, next tx reuses id 4: ledger "1:a|2:b,c|3:d|4:f" (want "1:a|2:b,c|3:d|4:f")
 D6 COMMIT returns SQLITE_BUSY, transaction stays open, more writes, COMMIT again
  ok   [hooks/delete] first COMMIT: rc=5 (database is locked), transaction still open: yes
  ok   [hooks/delete] second COMMIT succeeds
  ok   [hooks/delete] one SQLite transaction = one immudb transaction: ledger "1:a|2:x1,x2" (want "1:a|2:x1,x2")
 D7 one large transaction with cache spill and ROLLBACK TO stays one
  ok   [hooks/delete] 2 transactions, tx 2 has 301 entries (want 2, 301)
 D8 another connection commits between our transactions
  ok   [hooks/delete] interleaved writers: ledger "1:a1|2:b1|3:a2|4:b2,b3|5:a3" (want "1:a1|2:b1|3:a2|4:b2,b3|5:a3")
 D9 a statement that rolls back the whole transaction (OR ROLLBACK)
  ok   [hooks/delete] transaction was rolled back by the statement (UNIQUE constraint failed: t.v)
  ok   [hooks/delete] rolled-back tx absent, next tx is its own: ledger "1:a|2:r2" (want "1:a|2:r2")
 D10 xWrite FULL #1 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [hooks/delete] transaction rolled back: data row x1 absent as well
  ok   [hooks/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [hooks/delete] integrity_check: ok
 D10 xWrite FULL #2 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [hooks/delete] transaction rolled back: data row x1 absent as well
  ok   [hooks/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [hooks/delete] integrity_check: ok
 D10 xWrite FULL #3 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [hooks/delete] transaction rolled back: data row x1 absent as well
  ok   [hooks/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [hooks/delete] integrity_check: ok
 D10 xWrite FULL #4 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [hooks/delete] transaction rolled back: data row x1 absent as well
  ok   [hooks/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [hooks/delete] integrity_check: ok
 D10 xSync IOERR_FSYNC #1 during COMMIT: rc=10 (disk I/O error), fault hit, transaction ended
  ok   [hooks/delete] transaction rolled back: data row x1 absent as well
  ok   [hooks/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [hooks/delete] integrity_check: ok
 D10 xSync IOERR_FSYNC #2 during COMMIT: rc=10 (disk I/O error), fault hit, transaction ended
  ok   [hooks/delete] transaction rolled back: data row x1 absent as well
  ok   [hooks/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [hooks/delete] integrity_check: ok
 D10 xSync IOERR_FSYNC #3 during COMMIT: rc=10 (disk I/O error), fault hit, transaction ended
  ok   [hooks/delete] transaction rolled back: data row x1 absent as well
  ok   [hooks/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [hooks/delete] integrity_check: ok

== mechanism hooks, journal_mode wal
 D1 two consecutive transactions are always seen as two
  ok   [hooks/wal] two autocommit inserts: ledger "1:a|2:b" (want "1:a|2:b")
  ok   [hooks/wal] two explicit transactions back to back: ledger "1:a|2:b|3:c|4:d" (want "1:a|2:b|3:c|4:d")
  ok   [hooks/wal] 50 more autocommit inserts: 54 transactions, max 1 entries each (want 54, 1)
 D2 several statements in one transaction are seen as one
  ok   [hooks/wal] four rows in three statements: ledger "1:a,b,c,d" (want "1:a,b,c,d")
  ok   [hooks/wal] reads between writes do not split: ledger "1:a,b,c,d|2:e,f" (want "1:a,b,c,d|2:e,f")
 D3 a host installs its own commit hook
  ok   [hooks/wal] between transactions: next write detects it and fails: immu: commit or rollback hook was replaced; ledgered writes fail until this transaction ends (use immu_chain_commit_hook)
  ok   [hooks/wal] the write after that succeeds
  ok   [hooks/wal] ledger: ledger "1:a|2:q" (want "1:a|2:q")
    host hook calls: 0 (our re-registration displaced it again)
  ok   [hooks/wal] commit happened unseen: next write in the next tx fails: immu: commit or rollback hook was replaced; ledgered writes fail until this transaction ends (use immu_chain_commit_hook)
  ok   [hooks/wal] connection stays poisoned until the transaction ends: immu: commit or rollback hook was replaced; ledgered writes fail until this transaction ends (use immu_chain_commit_hook)
  ok   [hooks/wal] after the transaction ends, writes work again
  ok   [hooks/wal] tx 1 gained no entries after its commit: ledger "1:a1|2:a4" (want "1:a1|2:a4")
 D4 a host hook and ours both run (immu_chain_commit_hook)
  ok   [hooks/wal] host hook ran on every commit: 3 calls (want 3)
  ok   [hooks/wal] ledger correct with host hook present: ledger "1:a|2:b,c|3:d" (want "1:a|2:b,c|3:d")
  ok   [hooks/wal] host hook vetoes the commit: constraint failed
  ok   [hooks/wal] vetoed tx absent, next tx reuses id 4: ledger "1:a|2:b,c|3:d|4:f" (want "1:a|2:b,c|3:d|4:f")
 D6 COMMIT returns SQLITE_BUSY: rollback-journal mode only (WAL readers do not block COMMIT)
 D7 one large transaction with cache spill and ROLLBACK TO stays one
  ok   [hooks/wal] 2 transactions, tx 2 has 301 entries (want 2, 301)
 D8 another connection commits between our transactions
  ok   [hooks/wal] interleaved writers: ledger "1:a1|2:b1|3:a2|4:b2,b3|5:a3" (want "1:a1|2:b1|3:a2|4:b2,b3|5:a3")
 D9 a statement that rolls back the whole transaction (OR ROLLBACK)
  ok   [hooks/wal] transaction was rolled back by the statement (UNIQUE constraint failed: t.v)
  ok   [hooks/wal] rolled-back tx absent, next tx is its own: ledger "1:a|2:r2" (want "1:a|2:r2")
 D10 xWrite FULL #1 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [hooks/wal] transaction rolled back: data row x1 absent as well
  ok   [hooks/wal] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [hooks/wal] integrity_check: ok
 D10 xWrite FULL #2 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [hooks/wal] transaction rolled back: data row x1 absent as well
  ok   [hooks/wal] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [hooks/wal] integrity_check: ok
 D10 xWrite FULL #3 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [hooks/wal] transaction rolled back: data row x1 absent as well
  ok   [hooks/wal] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [hooks/wal] integrity_check: ok
 D10 xWrite FULL #4 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [hooks/wal] transaction rolled back: data row x1 absent as well
  ok   [hooks/wal] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [hooks/wal] integrity_check: ok
 D10 xSync IOERR_FSYNC #1 during COMMIT: rc=10 (disk I/O error), fault hit, transaction ended
  ok   [hooks/wal] transaction rolled back: data row x1 absent as well
  ok   [hooks/wal] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [hooks/wal] integrity_check: ok
 D10 xSync IOERR_FSYNC #2 during COMMIT: rc=0 (ok), fault not reached, transaction ended
  ok   [hooks/wal] commit had fewer operations; it succeeded normally
  ok   [hooks/wal] normal commit, next tx separate: ledger "1:a|2:x1|3:x2" (want "1:a|2:x1|3:x2")
  ok   [hooks/wal] integrity_check: ok
 D10 xSync IOERR_FSYNC #3 during COMMIT: rc=0 (ok), fault not reached, transaction ended
  ok   [hooks/wal] commit had fewer operations; it succeeded normally
  ok   [hooks/wal] normal commit, next tx separate: ledger "1:a|2:x1|3:x2" (want "1:a|2:x1|3:x2")
  ok   [hooks/wal] integrity_check: ok

== mechanism dataversion, journal_mode delete
 D1 two consecutive transactions are always seen as two
  ok   [dataversion/delete] two autocommit inserts: ledger "1:a|2:b" (want "1:a|2:b")
  ok   [dataversion/delete] two explicit transactions back to back: ledger "1:a|2:b|3:c|4:d" (want "1:a|2:b|3:c|4:d")
  ok   [dataversion/delete] 50 more autocommit inserts: 54 transactions, max 1 entries each (want 54, 1)
 D2 several statements in one transaction are seen as one
  ok   [dataversion/delete] four rows in three statements: ledger "1:a,b,c,d" (want "1:a,b,c,d")
  ok   [dataversion/delete] reads between writes do not split: ledger "1:a,b,c,d|2:e,f" (want "1:a,b,c,d|2:e,f")
 D3 a host installs its own commit hook
  ok   [dataversion/delete] between transactions: next write succeeds (no hooks used)
  ok   [dataversion/delete] the write after that succeeds
  ok   [dataversion/delete] ledger: ledger "1:a|2:p|3:q" (want "1:a|2:p|3:q")
    host hook calls: 2 (host hook left alone)
  ok   [dataversion/delete] commit happened unseen: next write succeeds
  ok   [dataversion/delete] after the transaction ends, writes work again
  ok   [dataversion/delete] tx 1 gained no entries after its commit: ledger "1:a1|2:a2,a3|3:a4" (want "1:a1|2:a2,a3|3:a4")
 D4 a host hook and ours both run (host uses sqlite3_commit_hook directly)
  ok   [dataversion/delete] host hook ran on every commit: 3 calls (want 3)
  ok   [dataversion/delete] ledger correct with host hook present: ledger "1:a|2:b,c|3:d" (want "1:a|2:b,c|3:d")
  ok   [dataversion/delete] host hook vetoes the commit: constraint failed
  ok   [dataversion/delete] vetoed tx absent, next tx reuses id 4: ledger "1:a|2:b,c|3:d|4:f" (want "1:a|2:b,c|3:d|4:f")
 D6 COMMIT returns SQLITE_BUSY, transaction stays open, more writes, COMMIT again
  ok   [dataversion/delete] first COMMIT: rc=5 (database is locked), transaction still open: yes
  ok   [dataversion/delete] second COMMIT succeeds
  ok   [dataversion/delete] one SQLite transaction = one immudb transaction: ledger "1:a|2:x1,x2" (want "1:a|2:x1,x2")
 D7 one large transaction with cache spill and ROLLBACK TO stays one
  ok   [dataversion/delete] 2 transactions, tx 2 has 301 entries (want 2, 301)
 D8 another connection commits between our transactions
  ok   [dataversion/delete] interleaved writers: ledger "1:a1|2:b1|3:a2|4:b2,b3|5:a3" (want "1:a1|2:b1|3:a2|4:b2,b3|5:a3")
 D9 a statement that rolls back the whole transaction (OR ROLLBACK)
  ok   [dataversion/delete] transaction was rolled back by the statement (UNIQUE constraint failed: t.v)
  ok   [dataversion/delete] rolled-back tx absent, next tx is its own: ledger "1:a|2:r2" (want "1:a|2:r2")
 D10 xWrite FULL #1 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [dataversion/delete] transaction rolled back: data row x1 absent as well
  ok   [dataversion/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [dataversion/delete] integrity_check: ok
 D10 xWrite FULL #2 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [dataversion/delete] transaction rolled back: data row x1 absent as well
  ok   [dataversion/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [dataversion/delete] integrity_check: ok
 D10 xWrite FULL #3 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [dataversion/delete] transaction rolled back: data row x1 absent as well
  ok   [dataversion/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [dataversion/delete] integrity_check: ok
 D10 xWrite FULL #4 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [dataversion/delete] transaction rolled back: data row x1 absent as well
  ok   [dataversion/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [dataversion/delete] integrity_check: ok
 D10 xSync IOERR_FSYNC #1 during COMMIT: rc=10 (disk I/O error), fault hit, transaction ended
  ok   [dataversion/delete] transaction rolled back: data row x1 absent as well
  ok   [dataversion/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [dataversion/delete] integrity_check: ok
 D10 xSync IOERR_FSYNC #2 during COMMIT: rc=10 (disk I/O error), fault hit, transaction ended
  ok   [dataversion/delete] transaction rolled back: data row x1 absent as well
  ok   [dataversion/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [dataversion/delete] integrity_check: ok
 D10 xSync IOERR_FSYNC #3 during COMMIT: rc=10 (disk I/O error), fault hit, transaction ended
  ok   [dataversion/delete] transaction rolled back: data row x1 absent as well
  ok   [dataversion/delete] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [dataversion/delete] integrity_check: ok

== mechanism dataversion, journal_mode wal
 D1 two consecutive transactions are always seen as two
  ok   [dataversion/wal] two autocommit inserts: ledger "1:a|2:b" (want "1:a|2:b")
  ok   [dataversion/wal] two explicit transactions back to back: ledger "1:a|2:b|3:c|4:d" (want "1:a|2:b|3:c|4:d")
  ok   [dataversion/wal] 50 more autocommit inserts: 54 transactions, max 1 entries each (want 54, 1)
 D2 several statements in one transaction are seen as one
  ok   [dataversion/wal] four rows in three statements: ledger "1:a,b,c,d" (want "1:a,b,c,d")
  ok   [dataversion/wal] reads between writes do not split: ledger "1:a,b,c,d|2:e,f" (want "1:a,b,c,d|2:e,f")
 D3 a host installs its own commit hook
  ok   [dataversion/wal] between transactions: next write succeeds (no hooks used)
  ok   [dataversion/wal] the write after that succeeds
  ok   [dataversion/wal] ledger: ledger "1:a|2:p|3:q" (want "1:a|2:p|3:q")
    host hook calls: 2 (host hook left alone)
  ok   [dataversion/wal] commit happened unseen: next write succeeds
  ok   [dataversion/wal] after the transaction ends, writes work again
  ok   [dataversion/wal] tx 1 gained no entries after its commit: ledger "1:a1|2:a2,a3|3:a4" (want "1:a1|2:a2,a3|3:a4")
 D4 a host hook and ours both run (host uses sqlite3_commit_hook directly)
  ok   [dataversion/wal] host hook ran on every commit: 3 calls (want 3)
  ok   [dataversion/wal] ledger correct with host hook present: ledger "1:a|2:b,c|3:d" (want "1:a|2:b,c|3:d")
  ok   [dataversion/wal] host hook vetoes the commit: constraint failed
  ok   [dataversion/wal] vetoed tx absent, next tx reuses id 4: ledger "1:a|2:b,c|3:d|4:f" (want "1:a|2:b,c|3:d|4:f")
 D6 COMMIT returns SQLITE_BUSY: rollback-journal mode only (WAL readers do not block COMMIT)
 D7 one large transaction with cache spill and ROLLBACK TO stays one
  ok   [dataversion/wal] 2 transactions, tx 2 has 301 entries (want 2, 301)
 D8 another connection commits between our transactions
  ok   [dataversion/wal] interleaved writers: ledger "1:a1|2:b1|3:a2|4:b2,b3|5:a3" (want "1:a1|2:b1|3:a2|4:b2,b3|5:a3")
 D9 a statement that rolls back the whole transaction (OR ROLLBACK)
  ok   [dataversion/wal] transaction was rolled back by the statement (UNIQUE constraint failed: t.v)
  ok   [dataversion/wal] rolled-back tx absent, next tx is its own: ledger "1:a|2:r2" (want "1:a|2:r2")
 D10 xWrite FULL #1 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [dataversion/wal] transaction rolled back: data row x1 absent as well
  ok   [dataversion/wal] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [dataversion/wal] integrity_check: ok
 D10 xWrite FULL #2 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [dataversion/wal] transaction rolled back: data row x1 absent as well
  ok   [dataversion/wal] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [dataversion/wal] integrity_check: ok
 D10 xWrite FULL #3 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [dataversion/wal] transaction rolled back: data row x1 absent as well
  ok   [dataversion/wal] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [dataversion/wal] integrity_check: ok
 D10 xWrite FULL #4 during COMMIT: rc=13 (database or disk is full), fault hit, transaction ended
  ok   [dataversion/wal] transaction rolled back: data row x1 absent as well
  ok   [dataversion/wal] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [dataversion/wal] integrity_check: ok
 D10 xSync IOERR_FSYNC #1 during COMMIT: rc=10 (disk I/O error), fault hit, transaction ended
  ok   [dataversion/wal] transaction rolled back: data row x1 absent as well
  ok   [dataversion/wal] transaction rolled back: x1 absent, next tx is its own: ledger "1:a|2:x2" (want "1:a|2:x2")
  ok   [dataversion/wal] integrity_check: ok
 D10 xSync IOERR_FSYNC #2 during COMMIT: rc=0 (ok), fault not reached, transaction ended
  ok   [dataversion/wal] commit had fewer operations; it succeeded normally
  ok   [dataversion/wal] normal commit, next tx separate: ledger "1:a|2:x1|3:x2" (want "1:a|2:x1|3:x2")
  ok   [dataversion/wal] integrity_check: ok
 D10 xSync IOERR_FSYNC #3 during COMMIT: rc=0 (ok), fault not reached, transaction ended
  ok   [dataversion/wal] commit had fewer operations; it succeeded normally
  ok   [dataversion/wal] normal commit, next tx separate: ledger "1:a|2:x1|3:x2" (want "1:a|2:x1|3:x2")
  ok   [dataversion/wal] integrity_check: ok

hooks (the plan's mechanism): 85 passed, 0 failed
dataversion (alternative):    83 passed, 0 failed
```

Run three more times with `build/test_boundary build/gateD`: `hooks: 85
passed, 0 failed` each time. `make test` (Gates F, A, B, C, D) exits 0.

### Results against the gate

| Requirement (`docs/phase0.md`) | Case | Result, plan's mechanism |
| --- | --- | --- |
| Two consecutive transactions are always seen as two | D1, D8 | Yes: autocommit, back-to-back explicit transactions, 50 more autocommit inserts (54 transactions, one entry each), and another connection committing in between |
| Several statements in one transaction are seen as one | D2, D7 | Yes, including reads between writes, and a 600-row transaction with cache spill and `ROLLBACK TO` (one transaction, 301 entries) |
| A host's own commit hook is detected on the next write; ledgered writes fail until the transaction ends | D3 | Yes, installed between transactions and inside one. In the second order the host's hook hides a commit from ours; the next write still fails and no entry is added to the committed transaction |
| The chaining function lets a host hook and ours both run | D4 | Yes: host hook ran on all 3 commits, ledger correct; a host veto rolls the transaction back and the ledger with it |
| Same in rollback-journal and WAL mode | all | Yes. D6 runs in rollback-journal mode only: in WAL, readers do not block `COMMIT`, so that `SQLITE_BUSY` cannot be produced this way |
| Added: `COMMIT` returns `SQLITE_BUSY`, more writes, `COMMIT` again | D6 | One transaction (`2:x1,x2`) |
| Added: `COMMIT` fails after the hook ran | D10 | 4 write and 3 sync fault points per mode. Reached: all 7 in rollback-journal mode, 5 in WAL mode (a small WAL commit does only one sync, so sync #2 and #3 are not reached and the commit succeeds normally, which is also checked). SQLite rolled back every time a fault was reached; the contract held |
| Added: statement rolls back the whole transaction (`INSERT OR ROLLBACK`) | D9 | Rolled-back transaction absent, next transaction is its own |

### Findings

| # | Finding | Evidence | Consequence |
| --- | --- | --- | --- |
| D1 | Re-registering the hooks on every call **silently disables a host's own hook**. After the host installs one with `sqlite3_commit_hook`, the next ledgered write fails, and from then on the host's hook never runs again, with no error to the host | D3: "host hook calls: 0" for `hooks`, 2 for `dataversion` | Hosts and libraries that use commit or rollback hooks break in a way they cannot see. Needs a plan decision (item 10) |
| D2 | Each time a host installs a hook, one transaction's ledgered writes fail (fail-closed, as designed) | D3 | Correct per the plan, but it is an operational cost the plan should state |
| D3 | The plan names only the commit hook. A displaced rollback hook alone is harmless, because the per-call row-existence check catches every rollback (Gate C, and D9 here). Re-registering it as well only adds to D1 | D9, Gate C | The plan can drop the rollback hook, or say why it keeps it |
| D4 | A hook-free alternative passes every case: `SQLITE_FCNTL_DATA_VERSION` changes only when a commit becomes final (commit phase two, or the page cache is reset), never while one write transaction is open; no host hook is touched, nothing is poisoned | `dataversion` results: 83 passed, 0 failed, same cases | Proposed as item 11. The plan finalizes lazily on the next transaction's first change, so it does not otherwise need a commit hook |

### Not covered by Gate D

- Multi-threaded use (built with `SQLITE_THREADSAFE=0`), shared-cache mode.
- Ledgered tables in an `ATTACH`ed database (both mechanisms watch `main`).
- `sqlite3_interrupt()` during `COMMIT`, `SQLITE_NOMEM` faults, faults
  beyond the 4th write or 3rd sync of a commit, faults in multi-database
  commits (super-journal).
- `SQLITE_BUSY` on `COMMIT` in WAL mode (not producible with readers).
- A host that deliberately re-installs our hook function with our pArg (it
  cannot learn them through the public API; out of scope).
- `dataversion`: the counter is 32 bits; a wrap to the same value between
  two calls of one connection would need 2^32 commits in between. Not tested.

---

## Gate E: conflict, foreign-key and ALTER cases

**Verdict: pass.** Results are recorded for every case in `docs/phase0.md`.
Every case where the plan makes a claim matches it (31 `ok`, 0 `DIFF`). The
foreign-key answer the gate asks for: **every FK action fires the child
table's triggers**, with `recursive_triggers` off or on.

### What was built

`spike/sqlite-cases/`: plain SQL files run by a CLI built from the pinned
3.54.1 amalgamation (`shell.c` + the same `sqlite3.o`). `immu_record()` is
replaced by an insert into a `log` table, which shows exactly which triggers
fire and what they would pass. Each check prints `ok` or `DIFF` against the
plan's claim, or `OBS` where the plan makes none. `run.sh` counts them and
fails on any `DIFF` not listed in `known-differences.txt` (empty).
`e1_replace.sql` and `e2_foreign_keys.sql` were written once by a short
script, as plain SQL; the committed SQL is the test.

The runner was checked against a deliberately broken expectation in a scratch
copy: it printed `unlisted DIFF: E1.versioned.rt_off.a` and exited 1; with the
label listed it exited 0.

### Commands and output

```
$ make gate-e      (exit status 0)
cc -O1 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -Ibuild/sqlite-amalgamation-3540100 build/sqlite-amalgamation-3540100/shell.c build/sqlite3.o -o build/sqlite3-cli
spike/sqlite-cases/run.sh $PWD/build/sqlite3-cli $PWD/build/gateE
SQLite 3.54.1 2026-10-16 14:45:20 555e07ef33f69a0957d24d8e555b702464a131d6f1607f4c3c1e4551e8e6ca76 (64-bit)
== e1_replace: 24 ok, 0 DIFF, 0 OBS
ok  |E1.versioned.rt_off.a INSERT OR REPLACE colliding on the primary key|rows=1:z 3:c|log=ins:1|want rows=1:z 3:c log=ins:1
ok  |E1.versioned.rt_off.b INSERT OR REPLACE colliding on email (UNIQUE)|rows=2:a 3:c|log=ins:2|want rows=2:a 3:c log=ins:2
ok  |E1.versioned.rt_off.c UPDATE OR REPLACE colliding on email|rows=3:a|log=upd:3|want rows=3:a log=upd:3
Error near line 24: immu: primary key change not supported
ok  |E1.versioned.rt_off.d UPDATE OR REPLACE colliding on the primary key|rows=1:a 3:c|log=|want rows=1:a 3:c log=
ok  |E1.versioned.rt_off.e table-level ON CONFLICT REPLACE, plain INSERT colliding on email|rows=2:a 3:c|log=ins:2|want rows=2:a 3:c log=ins:2
ok  |E1.versioned.rt_off.f table-level ON CONFLICT REPLACE, plain INSERT colliding on the primary key|rows=1:z 3:c|log=ins:1|want rows=1:z 3:c log=ins:1
ok  |E1.versioned.rt_on.a INSERT OR REPLACE colliding on the primary key|rows=1:z 3:c|log=del:1 ins:1|want rows=1:z 3:c log=del:1 ins:1
ok  |E1.versioned.rt_on.b INSERT OR REPLACE colliding on email (UNIQUE)|rows=2:a 3:c|log=del:1 ins:2|want rows=2:a 3:c log=del:1 ins:2
ok  |E1.versioned.rt_on.c UPDATE OR REPLACE colliding on email|rows=3:a|log=del:1 upd:3|want rows=3:a log=del:1 upd:3
Error near line 45: immu: primary key change not supported
ok  |E1.versioned.rt_on.d UPDATE OR REPLACE colliding on the primary key|rows=1:a 3:c|log=|want rows=1:a 3:c log=
ok  |E1.versioned.rt_on.e table-level ON CONFLICT REPLACE, plain INSERT colliding on email|rows=2:a 3:c|log=del:1 ins:2|want rows=2:a 3:c log=del:1 ins:2
ok  |E1.versioned.rt_on.f table-level ON CONFLICT REPLACE, plain INSERT colliding on the primary key|rows=1:z 3:c|log=del:1 ins:1|want rows=1:z 3:c log=del:1 ins:1
ok  |E1.append_only.rt_off.a INSERT OR REPLACE colliding on the primary key|rows=1:z 3:c|log=ins:1|want rows=1:z 3:c log=ins:1
ok  |E1.append_only.rt_off.b INSERT OR REPLACE colliding on email (UNIQUE)|rows=2:a 3:c|log=ins:2|want rows=2:a 3:c log=ins:2
Error near line 63: immu: u is append-only
ok  |E1.append_only.rt_off.c UPDATE OR REPLACE colliding on email|rows=1:a 3:c|log=|want rows=1:a 3:c log=
Error near line 66: immu: u is append-only
ok  |E1.append_only.rt_off.d UPDATE OR REPLACE colliding on the primary key|rows=1:a 3:c|log=|want rows=1:a 3:c log=
ok  |E1.append_only.rt_off.e table-level ON CONFLICT REPLACE, plain INSERT colliding on email|rows=2:a 3:c|log=ins:2|want rows=2:a 3:c log=ins:2
ok  |E1.append_only.rt_off.f table-level ON CONFLICT REPLACE, plain INSERT colliding on the primary key|rows=1:z 3:c|log=ins:1|want rows=1:z 3:c log=ins:1
Error near line 78: immu: u is append-only
ok  |E1.append_only.rt_on.a INSERT OR REPLACE colliding on the primary key|rows=1:a 3:c|log=|want rows=1:a 3:c log=
Error near line 81: immu: u is append-only
ok  |E1.append_only.rt_on.b INSERT OR REPLACE colliding on email (UNIQUE)|rows=1:a 3:c|log=|want rows=1:a 3:c log=
Error near line 84: immu: u is append-only
ok  |E1.append_only.rt_on.c UPDATE OR REPLACE colliding on email|rows=1:a 3:c|log=|want rows=1:a 3:c log=
Error near line 87: immu: u is append-only
ok  |E1.append_only.rt_on.d UPDATE OR REPLACE colliding on the primary key|rows=1:a 3:c|log=|want rows=1:a 3:c log=
Error near line 90: immu: u2 is append-only
ok  |E1.append_only.rt_on.e table-level ON CONFLICT REPLACE, plain INSERT colliding on email|rows=1:a 3:c|log=|want rows=1:a 3:c log=
Error near line 93: immu: u2 is append-only
ok  |E1.append_only.rt_on.f table-level ON CONFLICT REPLACE, plain INSERT colliding on the primary key|rows=1:a 3:c|log=|want rows=1:a 3:c log=
== e2_foreign_keys: 0 ok, 0 DIFF, 24 OBS
OBS |E2.versioned.rt_off.cascade_delete (ON DELETE CASCADE: DELETE FROM p WHERE id = 1)|parent=0|child=11:0|child triggers=del:10:1
OBS |E2.versioned.rt_off.cascade_update (ON UPDATE CASCADE: UPDATE p SET id = 9 WHERE id = 1)|parent=0 9|child=10:9 11:0|child triggers=upd:10:9
OBS |E2.versioned.rt_off.setnull_delete (ON DELETE SET NULL: DELETE FROM p WHERE id = 1)|parent=0|child=10:NULL 11:0|child triggers=upd:10:NULL
OBS |E2.versioned.rt_off.setnull_update (ON UPDATE SET NULL: UPDATE p SET id = 9 WHERE id = 1)|parent=0 9|child=10:NULL 11:0|child triggers=upd:10:NULL
OBS |E2.versioned.rt_off.setdefault_delete (ON DELETE SET DEFAULT: DELETE FROM p WHERE id = 1)|parent=0|child=10:0 11:0|child triggers=upd:10:0
OBS |E2.versioned.rt_off.setdefault_update (ON UPDATE SET DEFAULT: UPDATE p SET id = 9 WHERE id = 1)|parent=0 9|child=10:0 11:0|child triggers=upd:10:0
OBS |E2.versioned.rt_on.cascade_delete (ON DELETE CASCADE: DELETE FROM p WHERE id = 1)|parent=0|child=11:0|child triggers=del:10:1
OBS |E2.versioned.rt_on.cascade_update (ON UPDATE CASCADE: UPDATE p SET id = 9 WHERE id = 1)|parent=0 9|child=10:9 11:0|child triggers=upd:10:9
OBS |E2.versioned.rt_on.setnull_delete (ON DELETE SET NULL: DELETE FROM p WHERE id = 1)|parent=0|child=10:NULL 11:0|child triggers=upd:10:NULL
OBS |E2.versioned.rt_on.setnull_update (ON UPDATE SET NULL: UPDATE p SET id = 9 WHERE id = 1)|parent=0 9|child=10:NULL 11:0|child triggers=upd:10:NULL
OBS |E2.versioned.rt_on.setdefault_delete (ON DELETE SET DEFAULT: DELETE FROM p WHERE id = 1)|parent=0|child=10:0 11:0|child triggers=upd:10:0
OBS |E2.versioned.rt_on.setdefault_update (ON UPDATE SET DEFAULT: UPDATE p SET id = 9 WHERE id = 1)|parent=0 9|child=10:0 11:0|child triggers=upd:10:0
Error near line 148: immu: c is append-only
OBS |E2.append_only.rt_off.cascade_delete (ON DELETE CASCADE: DELETE FROM p WHERE id = 1)|parent=0 1|child=10:1 11:0|child triggers=none
Error near line 158: immu: c is append-only
OBS |E2.append_only.rt_off.cascade_update (ON UPDATE CASCADE: UPDATE p SET id = 9 WHERE id = 1)|parent=0 1|child=10:1 11:0|child triggers=none
Error near line 168: immu: c is append-only
OBS |E2.append_only.rt_off.setnull_delete (ON DELETE SET NULL: DELETE FROM p WHERE id = 1)|parent=0 1|child=10:1 11:0|child triggers=none
Error near line 178: immu: c is append-only
OBS |E2.append_only.rt_off.setnull_update (ON UPDATE SET NULL: UPDATE p SET id = 9 WHERE id = 1)|parent=0 1|child=10:1 11:0|child triggers=none
Error near line 188: immu: c is append-only
OBS |E2.append_only.rt_off.setdefault_delete (ON DELETE SET DEFAULT: DELETE FROM p WHERE id = 1)|parent=0 1|child=10:1 11:0|child triggers=none
Error near line 198: immu: c is append-only
OBS |E2.append_only.rt_off.setdefault_update (ON UPDATE SET DEFAULT: UPDATE p SET id = 9 WHERE id = 1)|parent=0 1|child=10:1 11:0|child triggers=none
Error near line 211: immu: c is append-only
OBS |E2.append_only.rt_on.cascade_delete (ON DELETE CASCADE: DELETE FROM p WHERE id = 1)|parent=0 1|child=10:1 11:0|child triggers=none
Error near line 221: immu: c is append-only
OBS |E2.append_only.rt_on.cascade_update (ON UPDATE CASCADE: UPDATE p SET id = 9 WHERE id = 1)|parent=0 1|child=10:1 11:0|child triggers=none
Error near line 231: immu: c is append-only
OBS |E2.append_only.rt_on.setnull_delete (ON DELETE SET NULL: DELETE FROM p WHERE id = 1)|parent=0 1|child=10:1 11:0|child triggers=none
Error near line 241: immu: c is append-only
OBS |E2.append_only.rt_on.setnull_update (ON UPDATE SET NULL: UPDATE p SET id = 9 WHERE id = 1)|parent=0 1|child=10:1 11:0|child triggers=none
Error near line 251: immu: c is append-only
OBS |E2.append_only.rt_on.setdefault_delete (ON DELETE SET DEFAULT: DELETE FROM p WHERE id = 1)|parent=0 1|child=10:1 11:0|child triggers=none
Error near line 261: immu: c is append-only
OBS |E2.append_only.rt_on.setdefault_update (ON UPDATE SET DEFAULT: UPDATE p SET id = 9 WHERE id = 1)|parent=0 1|child=10:1 11:0|child triggers=none
== e3_alter: 4 ok, 0 DIFF, 7 OBS
OBS |E3.a ADD COLUMN with triggers present|columns=id,customer,total,note|triggers=3
OBS |E3.a after ADD COLUMN, old triggers still pass only the old columns|log=ins(3,initech,1.0)
OBS |E3.b RENAME COLUMN with triggers present|columns=id,client,total|trigger bodies rewritten to client: 1
OBS |E3.b insert after rename still fires|log=ins(3,initech,1.0)
OBS |E3.b2 RENAME COLUMN with legacy_alter_table = ON|columns=id,client,total|trigger bodies rewritten to client: 1
OBS |E3.b2 insert after legacy rename|log=ins(3,initech,1.0)|rows=3
Error near line 42: error in trigger _immu_ai_orders after drop column: no such column: NEW.total
ok  |E3.c DROP COLUMN referenced by a trigger is refused, nothing changed|columns=id,customer,total|triggers=3
ok  |E3.d plan step order: DROP COLUMN succeeds, recreated triggers fire|columns=id,customer|triggers=3|log=ins(3,initech)|rows=1:acme 2:globex 3:initech
ok  |E3.e plan step order: RENAME and ADD COLUMN, existing rows read NULL|columns=id,client,total,note|log=ins(3,initech,1.0,hi)
Parse error near line 86: cannot drop PRIMARY KEY column: "id"
ok  |E3.f DROP COLUMN of the primary key fails; ROLLBACK restores the triggers|columns=id,customer,total|triggers=3
Parse error near line 95: cannot drop UNIQUE column: "u"
Error near line 96: error in index r_i after drop column: no such column: i
OBS |E3.g DROP COLUMN on UNIQUE, indexed, plain|columns left=id,u,i
== e4_default: 3 ok, 0 DIFF, 1 OBS
ok  |E4.a ADD COLUMN DEFAULT 'x': old rows now read x, no trigger fired|rows=1:x 2:x|log entries=0
ok  |E4.b ADD COLUMN NOT NULL DEFAULT 7 (STRICT): old rows read 7, no trigger fired|rows=1:7 2:7|log entries=0
ok  |E4.c contrast: ADD COLUMN without default, old rows read NULL (absent from the immudb value, so entries still match)|NULL rows=2
Error near line 29: Cannot add a column with non-constant default
OBS |E4.d ADD COLUMN with a non-constant default|columns=id,customer,total

gate E: 31 ok, 0 DIFF, 32 OBS
```

`make test` (Gates F, A, B, C, D, E) exits 0.

### Results against the gate

| Requirement (`docs/phase0.md`) | Result |
| --- | --- |
| `INSERT OR REPLACE`, `UPDATE OR REPLACE`, `ON CONFLICT REPLACE`, colliding on the primary key and on a second unique constraint, `recursive_triggers` on and off | 24 checks, all match the plan's table. **Off:** the colliding row disappears and the delete trigger does not fire (`versioned` records only the insert or update; `append_only` lets the replacing insert through). **On:** the delete trigger fires first (`del:1` then `ins:2`); `append_only` aborts the statement, `versioned` records the deletion. Primary-key collisions behave the same way; under `versioned` they produce two changes to one key in one transaction, which the plan collapses to the final state |
| FK `CASCADE`, `SET NULL`, `SET DEFAULT`: do they fire the child's triggers? | **Yes, all six actions (on delete and on update), with `recursive_triggers` off and on.** The child's `AFTER UPDATE`/`AFTER DELETE` triggers fire with the new values (`upd:10:NULL`, `upd:10:0`, `del:10:1`). An `append_only` child aborts the parent's statement; nothing changes |
| `ALTER TABLE` add, rename and drop column with generated triggers present, then in the plan's step order | Add: succeeds, but the existing triggers keep passing only the old columns until recreated (the plan recreates them). Rename: succeeds and SQLite rewrites the trigger bodies itself, also with `legacy_alter_table = ON`. Drop of a referenced column: refused (`error in trigger _immu_ai_orders after drop column: no such column: NEW.total`), as the plan says. In the plan's order (drop triggers, ALTER, recreate) inside one transaction: drop, rename and add all succeed and the recreated triggers fire; a failing step (`DROP COLUMN id`) followed by `ROLLBACK` restores the triggers |
| Adding a column with a non-NULL default, to confirm why it is rejected | Confirmed: after `ADD COLUMN note TEXT DEFAULT 'x'` (and `INTEGER NOT NULL DEFAULT 7` on a STRICT table) old rows read the default and no trigger fired. Without a default they read NULL, which the immudb value already encodes by omission. Non-constant defaults are refused by SQLite itself |

### Findings

| # | Finding | Evidence | Consequence |
| --- | --- | --- | --- |
| E1 | FK actions fire child triggers regardless of `recursive_triggers`, inside the parent's statement and so inside the same SQLite transaction | E2, 24 `OBS` lines | The plan's open question "whether cascades can be recorded reliably" has a positive first answer for non-key FK columns. Proposal 12 |
| E2 | `DROP COLUMN` is refused by SQLite for `UNIQUE` and indexed columns as well as the primary key (`cannot drop UNIQUE column`, `error in index r_i after drop column`) | E3.g, E3.f | "Whatever else SQLite requires" can be listed in the plan. Proposal 13 |
| E3 | `pragma_recursive_triggers` cannot be read inside a trigger (`unsafe use of virtual table`) | Probe while building the suite: `CREATE TRIGGER ... WHERE (SELECT recursive_triggers FROM pragma_recursive_triggers) = 0` gave `Parse error near line 4: unsafe use of virtual table "pragma_recursive_triggers"` on 3.54.1 | The plan's `recursive_triggers` check has to stay in C inside `immu_record()`, as the plan already has it; a pure-SQL guard is not possible |
| E4 | `RENAME COLUMN` rewrites trigger bodies automatically; dropping the triggers before a rename is unnecessary | E3.b, E3.b2 | No change needed; the plan's uniform step order is harmless |

### Not covered by Gate E

- The real `immu_record()`: the suite checks trigger firing and SQLite
  behaviour, not encoding. Recording cascades for real is Phase 1 work.
- FK actions on a column that is part of the child's primary key (a cascade
  would change a ledgered key, which `versioned` rejects), multi-level
  cascades, deferred constraints, `PRAGMA foreign_keys = OFF` (no actions
  run at all).
- `UPSERT` (`ON CONFLICT ... DO UPDATE`), `REPLACE` with more than one
  colliding row, `WITHOUT ROWID` tables in the REPLACE cases.
- `immu_alter()`'s first step (statement check), `_immu_columns` and catalog
  entries: not modelled.
