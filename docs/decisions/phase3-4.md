<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Decisions for Phases 3 and 4

Status: **proposed**, 2026-11-15. Written by a design-review agent at the
owner's request ("settle the open decisions by arguing for the best answer").
Nothing here is applied to `docs/plan.md`; changes to the plan that follow
from it are listed at the end and belong in `docs/plan-changes.md` once the
owner agrees.

Overriding goal given by the owner: **a very simple integration into existing
SQLite deployments.** For every decision the arguments are weighed in this
order: (1) simplicity of integration, (2) correctness, tamper evidence and the
contract "one committed SQLite transaction is one immudb transaction;
publication covers committed transactions only", (3) immudb compatibility.

Sources read: `CLAUDE.md`, `docs/plan.md`, `docs/plan-changes.md` (items 5,
7), `docs/phase0-results.md` (Gates A, B), `spike/replicate/cmd/drive/main.go`,
`tests/vectors/README.md`, `src/immu.c` (frozen flag, latest claim), and the
immudb source at the pinned commit `2a8917177ffdc3831e7c7ce99e75874a8b216add`
in `build/immudb-src` (read only; nothing copied). No experiment needed a
server; the one computation (byte sizes of the `extra` encoding) is shown
where it is used.

What a "simple integration" means here, concretely:

- The application changes nothing but loading the extension and calling
  `immu_init()` / `immu_enable()` once. No network code, no new threads, no
  hooks in the host process.
- Operations add one sidecar process next to the database file:
  `immu-ship --db /data/app.sqlite --to immudbs://ship@ledger.example:3322/orders_db`.
- Everything the shipper decides (resume point, divergence, freeze) is
  automatic; the operator is involved only after a freeze.

---

## 1. What the shipper is

### Options

| | Option | What it takes |
| --- | --- | --- |
| A | Library function inside the C extension (`immu_ship()` or a background thread) | gRPC over HTTP/2 (framing, HPACK, flow control), protobuf streaming, session handling and **TLS**, all hand-written in C99 with no external library |
| B | Separate small C binary | The same, or linking OpenSSL + nghttp2 or gRPC core (C++) |
| C | Go binary importing immudb's Go client (`pkg/client`, `pkg/stream`, `pkg/api/schema`) | What Gate A did; a few hundred lines |
| D | Go binary written against immudb's public gRPC API **without importing any immudb package**: own minimal `.proto` with immudb's package, service and field numbers, `grpc-go` + `protobuf-go`, the `pkg/stream` framing reimplemented from the wire description (one 8-byte length prefix), SQLite and `src/immu.c` linked in through cgo | A few hundred lines plus a conformance test |
| E | Export only: the extension offers `immu_export_tx()`, the host ships the bytes itself | Nothing for us; everything for every integrator |

### Arguments

**Simplicity of integration.** A (in-process) looks simplest but is not: the
host must schedule the shipping, give it a thread, handle network failure
inside its own process, and network I/O would run on the application's
connection or a second one it must open. D gives the operator one static
binary and one command line; the application is unchanged. E pushes gRPC,
framing, sessions, resume and divergence logic onto every host, in every
language; that is the opposite of the goal. C is as simple to use as D.

**Correctness and the contract.** The shipper must read only committed,
durable transactions and must never publish early. In D the shipper reads the
file through the extension's own publication functions (same C code, same
rules: fails inside a write transaction, requires `synchronous` FULL/EXTRA),
so it cannot see an uncommitted transaction and cannot produce bytes that
differ from what the extension hashes. A second implementation of the export
format (for example a pure-Go reader of the `_immu_` tables) would be a second
source of truth and is rejected for that reason. A in-process would be tempted
to ship from inside the commit path, which is exactly the "publish early" bug
the contract forbids.

**Feasibility under the dependency rule.** `CLAUDE.md` forbids external
libraries for the extension and verifier (`src/immu.c`, `src/immu_verify.c`).
A and B-without-libraries would need a hand-written TLS stack in C. That is
not realistic and not something to ship as a security product; plaintext-only
is not acceptable for a remote replica. B with libraries breaks the "single
file, statically linkable" story and drags C++ (gRPC core) into the build. **A
separate tool is not covered by the "no external libraries" rule as written,
but it is not covered by the deliverables list either; adding it is the
owner's call** (see "Needs the owner").

**Licensing.** `pkg/stream`, `pkg/client` and most of `pkg/api/schema` are
BUSL-1.1 (per-file `SPDX-License-Identifier: BUSL-1.1`); importing them, as C
does, puts BUSL code into a shipped binary of an Apache-2.0 project, which is
exactly the relicensing question the plan leaves open. Note that the Go
package `pkg/api/schema` mixes licences: `schema.pb.go`, `patterns.go` and
`schema.proto` carry an Apache-2.0 header, while `state.go`, `sql.go`,
`database_protoconv.go` and others carry BUSL-1.1 and `metadata.go`,
`schema_grpc.pb.go` carry no header (so the repository's BUSL `LICENSE`
applies). Importing the package therefore imports BUSL code. D imports
nothing from immudb; its dependencies are `google.golang.org/grpc`
(Apache-2.0), `google.golang.org/protobuf` (BSD-3-Clause), `golang.org/x/net`
etc. (BSD-3-Clause), and SQLite (public domain).

**immudb compatibility.** C and D speak the same wire protocol; Gate A proved
it with C. D must prove it again with its own stubs (conformance test below).
The framing D reimplements is a wire fact, not code: the first `Chunk.content`
starts with the 8-byte big-endian message length, the rest of the message
follows in that and later chunks, and `Chunk.metadata` is set on the first
chunk only.

### Decision

**D: a separate Go sidecar, `immu-ship`, that imports no immudb package.** It
links `src/immu.c` and the pinned SQLite amalgamation through cgo (no
third-party Go SQLite driver) and calls the extension's publication functions
to read; it talks gRPC with stubs generated from our own minimal proto.

E remains available implicitly, because `immu_export_tx()` is a public SQL
function and its byte format is pinned by `tests/vectors/README.md`; the
document should say that shipping by hand is possible but that divergence
detection is then the host's job. A Go library entry point
(`immuship.Run(ctx, cfg)`) for Go hosts that want it in-process can come later
at no cost, because the CLI is a thin wrapper around it.

### Spec

Layout (needs the owner, because `CLAUDE.md` lists only `src/` deliverables):
`ship/` (Go module `immu-sqlite/ship`), `ship/proto/immudb_wire.proto`,
`ship/cmd/immu-ship`. Every file Apache-2.0 with the SPDX line.

`immudb_wire.proto` (our file, written from the wire facts, not copied):
`package immudb.schema; service ImmuService` with only these RPCs, names
spelled exactly as immudb's so the gRPC method paths match
(`/immudb.schema.ImmuService/<name>`):

| RPC | Path name | Used for |
| --- | --- | --- |
| `OpenSession(OpenSessionRequest) returns (OpenSessionResponse)` | `OpenSession` | Login to one database; returns `sessionID` (1), `serverUUID` (2) |
| `KeepAlive(Empty) returns (Empty)` | `KeepAlive` | Every 60 s; sessions expire after 3 min idle by default |
| `CloseSession(Empty) returns (Empty)` | `CloseSession` | Shutdown |
| `CurrentState(Empty) returns (ImmutableState)` | `CurrentState` | Replica's committed tx id and `Alh` (+ signature) |
| `GetDatabaseSettingsV2(DatabaseSettingsRequest) returns (DatabaseSettingsResponse)` | `GetDatabaseSettingsV2` | Startup checks (replica flag, limits) |
| `replicateTx(stream Chunk) returns (TxHeader)` | `replicateTx` (lower-case r) | One transaction per call |

Messages declared with immudb's field numbers, only the fields used:
`Chunk {bytes content = 1; map<string, bytes> metadata = 2;}`,
`OpenSessionRequest {bytes username = 1; bytes password = 2; string databaseName = 3;}`,
`ImmutableState {string db = 1; uint64 txId = 2; bytes txHash = 3; Signature signature = 4;}`,
`Signature`, `TxHeader` (with `TxMetadata` and its `extra`), the settings
messages down to `replicationSettings.replica`, `primaryHost`, `maxKeyLen`,
`maxValueLen`, `maxTxEntries`. Unknown fields are ignored by protobuf, so a
subset is wire compatible.

Conformance test (`make test`, no network): a Go test under `tests/` (test
code may import immudb, as `tests/immudb-verify` already does) marshals each
message with our stubs and unmarshals it with immudb's generated types and
back, field by field. A second check, like Gate A's, runs
`go list -deps ./ship/...` and fails if any `github.com/codenotary` package
appears.

Command line:

```
immu-ship --db /data/app.sqlite \
          --to immudbs://ship@ledger.example:3322/orders_db \
          [--password-file /run/secrets/immu] [--server-key server.pub.pem] \
          [--ca ca.pem] [--poll 100ms] [--batch 256] [--batch-time 25ms] [--record-every 10s]
immu-ship status   --db ... --to ...     # file head, replica head, lag, frozen?
immu-ship unfreeze --db ... --accept <tx_id>:<alh_hex>
```

- `immudbs://` uses TLS with system roots or `--ca`; `immudb://` is plaintext
  and allowed only to loopback addresses unless `--insecure` is given.
- Password from `IMMU_SHIP_PASSWORD` or `--password-file`, never from argv.
- The immudb user needs `PermissionAdmin` (or sysadmin) on that database:
  `ReplicateTx` requires `{SysAdmin, Admin}`.
- One shipper per file: an advisory `flock` on `<db>.immu-ship.lock`.
- The SQLite connection opens the file read-write (it records states and may
  freeze), sets `PRAGMA synchronous=FULL`, `busy_timeout=5000`. At start a busy file
  is retried for about a minute (2026-12-03).

Extension functions the shipper needs (new; plan's API table gains them):

| Function | Kind | Returns |
| --- | --- | --- |
| `immu_export_tx(tx_id)` | Publication | Export bytes (`tests/vectors/README.md`, "Export format"); no signer needed, because it carries no signature |
| `immu_head()` | Publication | 40 bytes: last committed tx id (8, big-endian) ‖ its `Alh`; 0 and `sha256("")` when empty. Unsigned and internal, so a shipper without the host's signing key can run |
| `immu_tx_alh(tx_id)` | Publication | 32-byte `Alh` of a committed transaction |
| `immu_record_state(tx_id, alh, signature, anchor)` | Write | Inserts into `_immu_states`; fails if `alh` differs from the file's `Alh` at `tx_id`, or if a row for `tx_id` exists with a different `alh` |
| `immu_freeze(reason)` | Write | Sets `frozen = 1`, `frozen_reason`, `frozen_at` in `_immu_meta` |
| `immu_unfreeze(tx_id, alh)` | Write | Clears the flag only if the arguments equal the file's current head |

The three publication functions follow the existing rules (never write, fail
inside a write transaction, require FULL/EXTRA). All publication functions,
these included, **fail while the ledger is frozen** (decision 3).

### Evidence

- `build/immudb-src/pkg/api/schema/schema.proto` lines 1-15: Apache-2.0
  header; `rpc replicateTx(stream Chunk) returns (TxHeader)` at line 1972;
  `message Chunk` at 1425; `OpenSession`/`KeepAlive` at 1636-1640.
- Per-file licence scan (`head -6` of each `pkg/api/schema/*.go`):
  `schema.pb.go`, `patterns.go` Apache; `state.go`, `sql.go`, `errors.go`,
  `ops.go`, `database_protoconv.go` BUSL-1.1; `metadata.go`,
  `schema_grpc.pb.go`, `schema.pb.gw.go`, `sql_exec_result.go` no header.
  `pkg/stream/*.go`: BUSL-1.1. `LICENSE`: BUSL-1.1, Change License Apache 2.0
  four years after publication of each version.
- `pkg/stream/sender.go:131-170`: first chunk = 8-byte big-endian size +
  content, metadata on the first chunk only; `pkg/stream/receiver.go`
  `ReadFully`: the server reads exactly that.
- `pkg/auth/permissions.go:158`: `"ReplicateTx": {PermissionSysAdmin, PermissionAdmin}`.
- `pkg/server/sessions/options.go:43`: `MaxSessionInactivityTime: 3 min`.
- `pkg/client/session_id_injector_interceptor.go:41`: session id travels in
  gRPC metadata key `sessionid`.
- Gate A (`docs/phase0-results.md` A2, A3) and `spike/replicate/cmd/drive/main.go:259-297`.

---

## 2. Replication protocol

### Options

- Per transaction: one `replicateTx` call (what immudb's protocol offers) vs.
  several transactions in one call (not possible: the server reads one message
  with `ReadFully` and answers with `SendAndClose(hdr)`).
- In-flight window: 1 vs N concurrent `replicateTx` calls (the server orders
  them itself, waiting for `hdr.ID - 1` to be precommitted).
- `skip-integrity-check`: false vs true. `wait-for-indexing`: true vs false.
- Learning the replica's position: `CurrentState` vs a local cursor file.

### Arguments

- Window: sequential calls are what Gate A tested and give natural
  back-pressure. immudb's own replicator also runs request/response
  sequentially and explains why its pipelining was reverted
  (`pkg/replication/replicator.go` comment around the `ExportTxRequest`).
  A window is an optimisation to add only if the Phase 3 load test shows
  lag. Simplicity wins.
- `skip-integrity-check=false`: the server recomputes `Eh` and checks
  `PrevAlh` and `BlRoot`, so a corrupt or forked export is refused by the
  replica itself; this is an independent check of our bytes for free.
- `wait-for-indexing=true`: the replica is queryable as soon as the call
  returns, and indexing lag cannot grow without bound. It costs latency per
  transaction; measure it under load and revisit only with numbers.
- Position: `CurrentState` on every (re)connect is the only position that
  cannot go stale; a local cursor would be one more file to back up, restore
  and get wrong. The replica's head is authoritative because it was
  independently recomputed.

### Decision

Sequential, one transaction per `replicateTx` call, integrity checks on,
`wait-for-indexing=true`, resume from `CurrentState`, no local cursor.

### Spec

Startup:

1. `OpenSession(user, password, db)`; start `KeepAlive` every 60 s.
2. `GetDatabaseSettingsV2`: require `replica = true` and no `primaryHost`
   (otherwise `ReplicateTx` is refused with `ErrReplicationInProgress` or
   `ErrNotReplica`). Require `maxTxEntries >= _immu_meta.max_entries`,
   `maxKeyLen >= max_key_len`, `maxValueLen >= max_value_len`; refuse to
   start with a message naming the setting. (Not tested in Phase 0.)
3. If `--server-key` is given, every `CurrentState` signature is verified
   (P-256 over `sha256(nameLen(4) ‖ name ‖ txId(8) ‖ txHash)`, the check the
   plan already describes) and its `db` must equal the database name; a bad
   signature stops the shipper with an error but does not freeze the file.

Loop (one iteration per wake-up; wake-up when `PRAGMA data_version` on the
shipper's connection changes, polled every `--poll`, default 100 ms, or after
an error back-off of 1 s doubling to 30 s):

1. If `_immu_meta.frozen` is 1: do nothing, report, sleep.
2. `(R, alhR) = CurrentState()`.
3. In one SQLite read transaction: `(F, alhF) = immu_head()`; run the
   divergence check (decision 3); if clean, export transactions
   `R+1 .. min(F, R+batch)` with `immu_export_tx`, also keeping each `Alh`
   from `immu_tx_alh`. Close the read transaction before sending, so the
   snapshot (and, in WAL mode, checkpoint blocking) is short.
4. For each exported transaction `t`, in order: open `replicateTx` with
   gRPC metadata `sessionid`, `skip-integrity-check: "false"`,
   `wait-for-indexing: "true"`; send the export with the framing from
   decision 1, chunk size 64 KiB; close and receive `TxHeader`. Recompute
   `Alh` from the returned header (`sha256(id(8) ‖ prevAlh ‖ sha256(ts(8) ‖
   version(2) ‖ mdLen(2) ‖ md ‖ nentries(4) ‖ eh ‖ blTxId(8) ‖ blRoot))`) and
   require it to equal the file's `Alh` for `t`. A mismatch is a divergence.
5. Any error from `replicateTx` (including "tx already committed", "invalid
   prevAlh", "invalid blRoot", "entries hash (Eh) differs"): stop the batch
   and go back to step 2. **The freeze decision is made only by the
   comparison in decision 3, never by parsing error strings**, so a
   concurrent shipper, a dropped connection or a changed error text cannot
   freeze a healthy file.
6. Record the replica's head in `_immu_states` (decision 4).

The shipper never calls anything that changes the replica other than
`replicateTx`; it never creates, deletes or truncates replica databases.
(`immu-ship init-replica`, which calls `CreateDatabaseV2` with
`replica=true`, is a convenience to add only if the owner wants it.)

Contract check: every byte sent comes from `immu_export_tx` inside a read
transaction, so it is committed and durable; each export is exactly one
`_immu_tx` row, so one SQLite transaction becomes one immudb transaction,
never split or merged.

### Evidence

- `pkg/server/stream_replication.go:102-150`: `ReplicateTx` reads
  `skip-integrity-check` and `wait-for-indexing` from gRPC metadata, reads one
  message (`ReadFully`), calls `db.ReplicateTx`, `SendAndClose(hdr)`.
- `pkg/database/database.go:1407-1415`: refuses unless the database is a
  replica; passes the bytes straight to the store.
- `embedded/store/immustore.go:1639-1800` (`precommit`): `Eh` check unless
  skipped (1732), `ErrTxAlreadyCommitted` when `hdr.ID` is not new
  (1738, 1791) **without comparing `Alh`**, `BlRoot` check (1764), `PrevAlh`
  check (1799). So re-sending an already-replicated transaction says nothing
  about whether it matched: the shipper must compare itself.
- `embedded/store/immustore.go:2884`: `txSpec.metadata = hdr.Metadata`, the
  transaction metadata (including `extra`) is stored verbatim.
- `pkg/replication/replicator.go` (around `ExportTxRequest`): immudb's own
  follower is sequential request/response; pipelining reverted.
- Gate A step 3 (`docs/phase0-results.md` lines 258-273): 14 transactions,
  sequential, integrity checks on, `wait-for-indexing=true`.

---

## 3. Divergence detection, freeze and recovery

### Options

- Detect by comparing heads (`CurrentState` vs `immu_head`) and one `Alh`.
- Detect from `replicateTx` errors.
- On divergence: freeze writes only; freeze writes and publication; stop
  shipping only.
- Recovery (plan open question): v1 freeze + operator; automatic re-import of
  missing transactions from the replica.

### Arguments

- `Alh` chains every earlier transaction, so comparing one `Alh` at the
  replica's head proves or disproves agreement on the whole common prefix.
  That is one comparison, cheap and exact. Error strings are not a stable
  interface and conflate races with forks (decision 2).
- Freezing writes stops the fork from growing. Publication must stop too: in
  the fork case the file holds transactions with the same ids as the replica
  but different `Alh`; handing out states or proofs for them spreads a
  conflicting history to verifiers. Reads, `immu_history` and `immu_audit`
  keep working so the operator can investigate.
- Re-import would have to rebuild `_immu_tx`, `_immu_entries`, `_immu_nodes`
  **and the user's own tables** from immudb transactions, while the
  application may already have written new rows over them. That is a
  data-merge feature with its own failure modes, and it is never possible in
  the fork case (two histories with the same ids cannot both be kept). It is
  out of proportion for v1 and not needed for the exit test.

### Decision

Compare heads; freeze writes **and** publication; v1 recovery is
operator-driven, no automatic re-import. Re-import of a pure rollback (replica
strictly extends the file) stays an open question for a later version.

### Spec

With `(R, alhR)` from the replica and `(F, alhF)` from the file, in one read
transaction:

| Case | Test | Action |
| --- | --- | --- |
| Fresh replica | `R = 0` | Ship from 1, unless `_immu_states` holds a state with the same anchor and `tx_id > 0` (the replica lost data it had acknowledged): then stop with an error, **do not freeze the file** |
| In sync or behind | `R <= F` and `immu_tx_alh(R) = alhR` | Ship `R+1 .. F` |
| Fork | `R <= F` and `immu_tx_alh(R) != alhR` | Freeze, reason `fork at tx R: file <alh>, replica <alh>` |
| File rolled back | `R > F` | Freeze, reason `file at tx F is behind replica at tx R` |
| Replica behind a recorded state | `R <` max `tx_id` in `_immu_states` for this anchor | Stop with an error (replica lost data); do not freeze |
| Recorded state contradicted | some `_immu_states` row has `alh != immu_tx_alh(tx_id)` | Freeze, reason names the row |

Freeze is `immu_freeze(reason)`: one write transaction setting
`_immu_meta.frozen = 1`, `frozen_reason`, `frozen_at` (unix seconds). The
existing check in `immu_record()` (`src/immu.c`, "the ledger is frozen") then
fails every ledgered write; every publication function gains the same check.
If the write is blocked by the application's writer, the shipper retries
until it succeeds and ships nothing meanwhile.

A rolled-back file carries `frozen = 0` from the backup; the shipper re-freezes
it on its first comparison, so the freeze does not depend on the flag
surviving the rollback. Between the restore and the shipper's first check
the application can write; those writes create exactly the fork case above
and are caught by it. This window is inherent (the plan's "rollback window")
and should be stated in the plan.

**Who may unfreeze.** Anyone who can write the file can clear the flag; the
flag is an interlock, not a security control, and the plan's threat model
already says so. To make it a deliberate act, `immu_unfreeze(tx_id, alh)` only
succeeds when its arguments equal the file's current head, and
`immu-ship unfreeze --accept tx:alh` prints the replica's head next to the
file's before calling it. Unfreezing alone does not help: the next comparison
re-freezes unless the cause was removed.

**v1 recovery procedures** (documented, not automated):

1. *File rolled back, replica consistent* (`R > F`, replica's `Alh` at `F`
   equals the file's): restore a newer copy of the file whose head is at least
   `R` and agrees with the replica, unfreeze, the shipper resumes. If no such
   copy exists, the transactions `F+1..R` exist only on the replica: v1
   offers no import; the operator either promotes the replica (the plan's
   migration path) or accepts a fork (procedure 2).
2. *Fork* (or accepting a rollback without a newer copy): the operator keeps
   the replica database as evidence, moves it aside on the server (immudb
   admin tools), creates a fresh replica database with the same name,
   unfreezes, and the shipper replays the file from tx 1. Verifiers that
   trusted a state from the old history will reject the new one, which is
   correct: the fork must be visible.

Exit test for Phase 3 (proposal): writers on several connections commit a few
thousand transactions of mixed sizes into ledgered tables while `immu-ship`
follows a local immudb at the pinned commit; at the end the replica's
`CurrentState` equals `immu_head()` (tx id and `Alh`) and `VerifyRow` passes on
sampled rows. Then (a) copy of the file taken mid-run is restored, `immu-ship`
restarted: frozen with "behind", ledgered write fails, `immu_state()` fails;
(b) the same restore followed by new writes before the shipper runs: frozen
with "fork". (c) Two shippers started at once: no freeze, replica equal at the
end. (d) Kill the shipper mid-transfer, restart: resumes, no freeze.

### Evidence

- `embedded/store/immustore.go:1738, 1791`: a duplicate tx id is refused
  without an `Alh` comparison.
- `pkg/database/database.go:1424-1440` (`AllowCommitUpto`): immudb itself
  detects divergence by comparing `Alh` at a tx id ("replica commit state
  diverged from primary's"); `pkg/replication/replicator.go` around line 430
  stops on it (`ErrReplicaDivergedFromPrimary`) and discards only
  *precommitted, not committed* transactions, and only when explicitly
  allowed. immudb does not auto-repair committed divergence either.
- `src/immu.c` around line 782: `immu_record()` already refuses writes when
  `frozen != 0`; around line 348: the protection trigger on `_immu_meta`
  allows changing only `frozen` (and `catalog_version`), so `frozen_reason`
  and `frozen_at` need the exception list extended.
- Plan, "Rollback, savepoints and crashes", last row; "Open questions",
  "Recovery after divergence".

---

## 4. `_immu_states`: when and how the shipper records states

### Options

- Record every replicated transaction's state.
- Record the replica's acknowledged head periodically and on events.
- Do not record (the replica is the record).

### Arguments

- Every transaction: one extra SQLite write transaction per shipped
  transaction, competing with the application for the write lock. Pointless,
  because `Alh` chains: a state at tx N vouches for 1..N.
- Not recording loses a cheap local cross-check: `immu_audit` can compare
  every recorded `alh` with the recomputed one, and the shipper can tell "the
  replica lost data" from "the file lost data". `_immu_states` rolls back with
  the file, so it does not detect a rollback on its own; the replica does.
- Publication functions must not write (plan); recording is therefore the
  shipper's write, through a write function, in its own transaction.

### Decision

The shipper records the replica's acknowledged head after a catch-up batch, at
most once per `--record-every` (default 10 s), and always on clean shutdown and
just before a freeze.

### Spec

- `immu_record_state(tx_id, alh, signature, anchor)`, one short write
  transaction, `INSERT` (or no-op if the same row exists). It refuses when
  `alh` differs from the file's `Alh` at `tx_id`, or when a row for `tx_id`
  exists with another `alh`; the shipper treats that refusal as "recorded
  state contradicted" (decision 3).
- `tx_id`, `alh`: the replica's `CurrentState` (already checked equal to the
  file's). `signature`: the DER signature from that `ImmutableState` if the
  server signs, else NULL. `anchor`: `immudb://host:port/db`, plus
  `#key=<first 16 hex of sha256(public key)>` when signed, so an auditor
  knows which key to check against.
- A state the application hands out itself (`immu_state()`) is not recorded
  automatically, because publication never writes; a host that wants it
  recorded calls `immu_record_state` with anchor `app:<label>`.
- Writing `_immu_states` touches no ledgered table, so it never creates an
  immudb transaction. The existing protection rule ("setting `anchor` once")
  stays; rows are never updated by the shipper.

### Evidence

- Plan, `_immu_states` comment "recorded by the shipper"; "Publication"
  rules; protection exception list.
- Plan, "Hash" table: `Alh = sha256(tx id ‖ PrevAlh ‖ inner hash)` chains
  history.

---

## 5. Carrying the index root in the transaction metadata (`extra`)

### Options

| | Encoding | Size of `extra` |
| --- | --- | --- |
| a | Raw: `0x01 ‖ root` | 33 bytes |
| b | One `schema.Metadata` entry: key `immu.idx`, value the tagged root, hex | 76 bytes |
| b' | Same, raw bytes as value | 43 bytes |
| c | Root as an ordinary entry under a reserved key | 0 bytes of `extra`, one extra entry per transaction |

### Arguments

- **What immudb does with `extra`.** The store treats it as opaque bytes
  (attribute code `01`, 2-byte length, at most 256 bytes) and includes it in
  the header and so in `Alh`. The database layer additionally treats it as
  `schema.Metadata` when it writes request metadata (`usr`, `ip`) and when the
  SQL engine renders the `_tx_metadata` column. With (a) every query that
  selects `_tx_metadata` fails on those transactions (Gate B finding). (b)
  parses cleanly (exploratory `-gate bmeta` passed all seven steps and
  returned `{"immu.idx": ...}`). (b') renders lossily because the SQL engine
  turns the value into a JSON string (invalid UTF-8 becomes U+FFFD, seen in
  the bmeta output); hex costs 33 bytes and renders exactly, so an operator
  can read the root with `SELECT _tx_metadata FROM t` on the replica.
- **Coexistence with server request metadata.** The server adds its `usr`/`ip`
  metadata only to transactions it creates itself (`txWithMetadata` in the
  normal write path, and the SQL path in `sql.go`). `ReplicateTx` stores the
  shipped metadata verbatim and never adds to it. So on a replica every
  immu-sqlite transaction carries exactly our one entry; after promotion the
  server's own transactions carry the server's metadata and no index root,
  which is correct: the index is an immu-sqlite feature and ends at
  promotion. Because `schema.Metadata` is a key/value list, our key could also
  coexist with server keys in one `extra` if that ever mattered.
- **(c)** changes `Eh`, the entry count and the 1,024-entry budget, puts a
  non-SQL key into the replica's key space, and lengthens index proofs by an
  inclusion proof. It was the plan's fallback "if a replica rejects `extra`";
  Gate B showed it does not. Rejected.
- **Determinism.** immudb's `Metadata.Marshal` iterates a Go map, so with
  several keys its byte order is not deterministic. With one key it is. We
  write the bytes ourselves; immudb only parses them, and parsing is
  order-independent.
- **Parsing ambiguity.** immudb's `Unmarshal` lets a duplicate key silently
  overwrite the earlier one. Our verifier must therefore be stricter than
  immudb: exactly one entry, key `immu.idx`.

### Decision

**(b) with a hex value.** One `schema.Metadata` entry, key `immu.idx`, value
the lowercase hex of `tag ‖ root`.

### Spec

```
value      = lowercase_hex(0x01 ‖ root)                 66 ASCII bytes
             tag 0x01 = sparse Merkle tree v1 (decision 6)
extra      = (len(key)-1)(1) ‖ (len(value)-1)(1) ‖ key ‖ value
           = 07 41 "immu.idx" value                     76 bytes
tx md      = 01 ‖ 004c ‖ extra                          79 bytes
header     = 128 + 79 = 207 bytes; inner hash and Alh include the 79 bytes
```

Computed with a short script for `root = sha256("example")`: value 66, extra
76, md 79, header 207 bytes; extra starts `07 41 69 6d 6d 75 2e 69 64 78 30 31`
(`"immu.idx"` then `"01"`), md starts `01 00 4c 07 41`.

Rules:

- Written into every transaction finalized while the index is enabled,
  including transactions with only catalog entries. Never written when the
  index is off (then `tx md` stays empty, exactly as today's vectors).
- The extension and the C verifier reject on read: any attribute other than
  `extra`; an `extra` that is not exactly one `Metadata` entry; a key other
  than `immu.idx`; a value that is not 66 lowercase hex characters; a tag
  other than `01`.
- `_immu_tx` gains `index_root BLOB` (NULL when the index is off), set once
  at finalizing together with `eh` and `alh` (protection exception extended).

**Vector (required before Phase 4 code, per `CLAUDE.md`).** Add
`spike/vectors/index_extra.go`, modelled on `keyorder_extra.go`, but driving
immudb's `pkg/database` layer (not only the store) so the SQL engine can be
asked too:

1. For each transaction of `transactions.json`, in key order, build `extra`
   with immudb's own `schema.Metadata{"immu.idx": hex}.Marshal()` and commit
   it through immudb with `store.NewTxMetadata().WithExtra(extra)`; the root is
   taken from the Go reference SMT of decision 6 applied to the entries so
   far (so the vector is also an end-to-end index vector), with a fixed
   timestamp.
2. Record per transaction: `index_root`, `extra`, `tx_md`, `header_bytes`,
   `inner_hash`, `alh`, `export_tx`, and the result of
   `SELECT _tx_metadata ...` through immudb's SQL engine (must be
   `{"immu.idx":"01…"}`).
3. Write `tests/vectors/index_extra.json`, add it to the `vectors-check`
   determinism loop in the `Makefile`, and add a Gate-A style replication run
   (`cmd/drive -gate idx`) that replicates the hand-built equivalents to a
   real replica, restarts, promotes, runs `VerifyRow`/`VerifiedTxByID`, and
   selects `_tx_metadata`. Also run it once against a server started with
   request-metadata logging on, to close the Gate B open point.

The `extra` bytes and `Alh` are then pinned by immudb; the SMT root inside is
pinned by our own spec and reference (decision 6).

### Evidence

- `embedded/store/tx_metadata.go:39` (`maxExtraLen = 256`), `Bytes()` at
  line 145: attribute code, 2-byte length, bytes.
- `pkg/api/schema/metadata.go:8` (`maxMetadataLen = 256`), `Marshal` at 24
  (map iteration), `Unmarshal` at 66 (`lenK-1 ‖ lenV-1 ‖ k ‖ v`, later
  duplicates overwrite).
- `pkg/database/database.go:273-285` (`parseTxMetadata`), `:501-516`
  (`txWithMetadata` adds request metadata on the server's own write path);
  `pkg/database/sql.go:330-338` (same for SQL).
- `pkg/database/database.go:1415` → `embedded/store/immustore.go:2884`:
  replicated metadata stored verbatim.
- `embedded/sql/row_reader.go:725-741`: `_tx_metadata` parses `extra` and
  fails with `ErrInvalidTxMetadata` on a parse error, else a JSON value.
- `embedded/document/engine.go:150` and others: immudb's own document engine
  writes a raw username into `extra`, so raw `extra` is legal at the store
  level; the conflict is only with the SQL engine's view.
- Gate B and the exploratory `-gate bmeta` run, `docs/phase0-results.md`
  lines 482-587; plan-changes item 7.

---

## 6. Sparse Merkle tree design

### Options

- Full-depth 256-level SMT with precomputed empty hashes: every update
  touches 256 levels (256 hashes, and 256 node rows unless compressed).
- Compact SMT ("shortcut leaves"): a subtree that holds one key is
  represented by that leaf, placed at the shallowest depth where it is alone;
  empty subtrees hash to a constant. Depth ≈ log2(n) + 1.
- Patricia/Merkle-Patricia trie with explicit path compression in the hash.
- Tree updated at finalizing (plan) vs. in the write path (`immu_record()`).

### Arguments

- Cost: the plan budgets "about log2(n) hashes and node writes per changed
  row, around 20 at a million rows". Only the compact form meets it; the
  full-depth form needs 256 hashes per row in CPU even if storage is
  compressed, against a measured ledger cost of about 7 µs per row.
- Simplicity: the compact SMT has one rule per node and one proof shape. It
  never removes leaves, because an immudb delete is an entry: a deleted row
  stays in the tree with its flag set. So there is no collapse-on-delete
  logic at all; the tree only grows or updates leaves. (Rollback removes
  nodes, but SQLite does that, not our code.)
- **Where to update.** If the tree were updated at finalizing, the root of
  the last committed but unfinalized transaction would not exist in the file,
  and publication (which never writes) would have to compute it in memory.
  Updating in `immu_record()` instead puts every node change into the same
  SQLite transaction as the row: `ROLLBACK` and savepoints undo it for free,
  the tree in any committed snapshot is exactly the tree after the last
  committed transaction, and finalizing only copies the current root into
  `_immu_tx.index_root`. Finalizing transaction T happens on the first
  `immu_record()` call of the next transaction, *before* that call touches the
  tree, so the copied root is the root after T. This keeps the contract
  without new mechanisms; it is a small change to the plan's wording.
- History independence: the compact SMT's root depends only on the set of
  (key, value) pairs, not on insertion order, so the audit rebuild and any
  second implementation agree.

### Decision

Compact SMT over SHA-256 key hashes, maintained in the write path, opt-in per
database.

### Spec

Hashing (all SHA-256; prefixes chosen disjoint from immudb's `0x00`/`0x01`
tree prefixes so an index node can never be mistaken for an htree node):

```
K           = SHA-256(immudb key)                      immudb key = the R. or CTL. key as hashed in Eh
leaf_value  = SHA-256(tx_id(8, BE) ‖ hvalue(32) ‖ deleted(1))
              tx_id = transaction of the key's latest entry; hvalue = SHA-256(value);
              deleted = 1 if that entry carries the deleted attribute (md 00), else 0
leaf_hash   = SHA-256(0x02 ‖ K ‖ leaf_value)
node_hash   = SHA-256(0x03 ‖ left ‖ right)
empty       = 32 zero bytes
subtree(S)  = empty if S holds no key; leaf_hash of k if S holds exactly one key k;
              else node_hash(subtree(left half), subtree(right half))
root        = subtree(all keys); empty tree root = 32 zero bytes
bit order   = bit i of K is bit (7 - i%8) of byte i/8 (MSB first); 0 = left
```

Every key of every entry is indexed: row keys and catalog keys alike. One
rule, nothing to configure, and "is this column definition still current?"
becomes provable for free.

Storage (replaces the plan's three-column `_immu_index`):

```sql
CREATE TABLE _immu_index (
  depth      INTEGER NOT NULL,   -- 0 = root, at most 256
  path       BLOB NOT NULL,      -- first `depth` bits of K, MSB first, ceil(depth/8) bytes, unused bits 0
  hash       BLOB NOT NULL,      -- subtree hash of this node
  key_hash   BLOB,               -- leaf only: K
  leaf_value BLOB,               -- leaf only
  PRIMARY KEY (depth, path)
) WITHOUT ROWID;
```

Only non-empty nodes are stored. An internal node always has two non-empty
children or one internal child (never a single leaf child; that leaf would sit
one level higher).

Update of key K with new `leaf_value` (called from `immu_record()` after the
entry upsert):

1. Walk from the root following K's bits, reading one row per level, until an
   absent position (place the new leaf there), a leaf with `key_hash = K`
   (replace its value), or a leaf with another key K' (create internal nodes
   along the common prefix of K and K', put both leaves one level below it).
2. Recompute hashes bottom-up along the path, reading each sibling's hash
   (absent = empty) and writing each node on the path.

Cost per changed row ≈ d reads + d sibling reads + d writes + d SHA-256 with
d ≈ log2(n) + 1 (about 21 at a million keys); a second change of the same row
in the same transaction repeats it. To be measured (Phase 4 exit test); if it
is too slow, a later optimisation stores both child hashes in each internal
row to halve the reads.

Enabling: `immu_init(db, '{"index": true}')` for new files, and
`immu_index_enable()` for an existing ledger. The latter, in one write
transaction, first finalizes the last transaction **without** a root (its
header may already have been published on the fly), then builds the tree from
the latest entry of every key, sets `_immu_meta.index = 1`. The first
transaction after that carries a root. Disabling is not offered in v1: a
missing root later would be indistinguishable from a prover withholding it.

Proof (`ImmuIndexProof`, an immu-sqlite message, not immudb's):

```
1 kind            enum: 1 MEMBER, 2 ABSENT_EMPTY, 3 ABSENT_OTHER_LEAF
2 siblings        repeated bytes(32); siblings[i] = hash of the child of the
                  depth-i node on K's path that is not on the path; len = d <= 256
3 leaf_tx         uint64   (MEMBER)
4 leaf_hvalue     bytes    (MEMBER)
5 leaf_deleted    bool     (MEMBER)
6 other_key_hash  bytes    (ABSENT_OTHER_LEAF)
7 other_value     bytes    (ABSENT_OTHER_LEAF)
```

Verification against a root taken from the `extra` of the state header S:
start with `h` = `leaf_hash(K, leaf_value(leaf_tx, leaf_hvalue, leaf_deleted))`
(MEMBER), `empty` (ABSENT_EMPTY), or `leaf_hash(other_key_hash, other_value)`
with `other_key_hash != K` and equal to K on the first d bits
(ABSENT_OTHER_LEAF); for i = d-1 down to 0, `h = node_hash(h, siblings[i])` if
bit i of K is 0, else `node_hash(siblings[i], h)`; accept iff `h = root`.
Soundness rests on SHA-256 collision resistance and the disjoint prefixes; K
is computed by the verifier from the `R.` key it rebuilt from the expected
table id and primary key (verifier contract step 4), never taken from the
message.

Reference implementations: C in `src/immu.c` / `src/immu_verify.c`, and an
independent Go reference in `spike/vectors` (used for the vector in decision
5) plus known-answer vectors `tests/vectors/smt.json` (empty tree, one key,
two keys sharing a long prefix, update, delete flag, 1,000 keys, membership
and both absence proofs). These are our format, not immudb's, so they are
pinned by two implementations agreeing, which the README must say plainly.

`immu_audit`: rebuilds the tree by replaying entries transaction by
transaction from the enabling point and compares every `index_root` and the
final `_immu_index` contents.

Effect on immudb: `Alh` changes because `extra` is in the inner hash; immudb's
verifiers check `Alh` from the header bytes they receive, so `VerifyRow` and
`VerifiedTxByID` stay valid (Gate B and bmeta, step 7). The replica stores
`extra` verbatim, so a verifier can take the root from a header served by the
replica (`DualProof.targetTxHeader.metadata.extra`) and the index proof from
the file: the replica vouches for the root, the file only supplies paths.
After promotion the server's transactions have no root; index proofs are only
available up to the last immu-sqlite transaction.

### Evidence

- Plan, "Current-value index" (budget, opt-in, `_immu_index`, audit rebuild).
- Plan, "Write path" step 3: finalizing happens on the first change of the
  next transaction; "Publication": computes the last header on the fly.
- `docs/bench-results.md` / plan: about 7 µs CPU per ledgered row today.
- Gate B, step 7 (`docs/phase0-results.md` lines 465-475, 571-579): immudb
  verification unaffected by `extra`.

---

## 7. Signed latest claims, the index, and one "latest" API

### Options

- Keep three separate functions (`immu_verifiable_sql_get`,
  `immu_latest_claim`, `immu_index_proof`) and let callers combine them.
- One function that returns the strongest available answer, with the
  strength stated in the result.
- Drop claims once the index exists.

### Arguments

- Overlap: with the index on, a claim adds nothing a verifier can check
  cryptographically. Without the index (the default, because of its write
  cost), the claim is the only cheap statement about "latest" and is already
  implemented (`fn_latest_claim`). Keep both mechanisms; hide the choice.
- Simplicity: a caller asks one question, "what is the current value of this
  row, as of a state I can trust?", and should make one call and one verify.
  Combining three blobs correctly (same state S for all three, entry tx ≤ S,
  root from S's header) is exactly the kind of composition callers get wrong.
- Honesty: the result must say whether "latest" was proven (index) or only
  claimed (signature), and neither proves that S is the newest state. The
  verifier lets the caller require proof.

### Decision

One publication function and one verifier call. Claims stay as the fallback
when the index is off; `immu_index_proof` is not exposed separately
(`immu_latest_claim` stays, it exists).

### Spec

SQL: `immu_verifiable_latest(table, pk, trusted_tx)` returns
`ImmuVerifiableLatest` (immu-sqlite message):

```
1 state         ImmutableState  S = last committed state, signed if a signer is set
2 state_header  TxHeader        header of S (immudb message), always present
3 consistency   DualProof       trusted_tx -> S (immudb message); absent if trusted_tx = S
4 entry         VerifiableSQLEntry  latest entry of the key, built with prove_since_tx = S,
                                so its dual proof runs T -> S; absent if never written
5 index         ImmuIndexProof  present iff the index is enabled
6 claim         ImmuLatestClaim present iff the index is off (requires a signer)
```

C: `int immu_verify_latest(const uint8_t *msg, size_t n, const immu_expect
*expect, unsigned flags, const immu_state *trusted, immu_state *next,
immu_latest_result *out)`, `flags & IMMU_REQUIRE_PROOF` rejects a claim-only
answer. `out` gives `status` (PRESENT, DELETED, ABSENT) and `strength`
(PROVEN, CLAIMED). Checks in order: decode strictly; S names the database and
its signature verifies; `Alh(state_header) = S.txHash` and ids match;
`trusted.tx <= S.tx` and the dual proof links them (equal `Alh` if equal ids);
if `entry`: the full `immu_verify_sql_entry` contract with S as its target,
and `expect->row` compared (NULL `row` means the caller expects absence and a
present entry fails); then either the index proof against the root in
`state_header.metadata.extra` (MEMBER must match `T`, `sha256(value)` and the
deleted flag of `entry`; ABSENT requires no `entry`) or the claim (signed by
the pinned signer, same db, key, S, and tx = `T` or 0). Only then write
`next = S`.

What it establishes is stated in the API docs: "as of S", with S's freshness
coming from elsewhere (for example, require `S.tx >=` the replica's
`CurrentState` tx, fetched by the caller). The plan's "What a proof
establishes" table gets two rows: latest-as-of-S (proven with the index,
claimed without), absent-as-of-S (same).

### Evidence

- `src/immu.c` around lines 1774-1870: `claim_digest` (domain-separated,
  `"immu-sqlite/latest-claim/v1"`) and `fn_latest_claim` already implement
  the claim; `docs/phase1-progress.md` still lists it as "not started", which
  is out of date.
- Plan, "Proving the current value" and "What a proof establishes".
- immudb's `VerifiableSQLGet` builds the dual proof between the entry's tx and
  `prove_since_tx` (target = the larger), which is why the entry is built with
  `prove_since_tx = S` (plan "SQL API"; Phase 1 implementation follows it).

---

## Changes to `docs/plan.md` that follow (for `docs/plan-changes.md`)

1. Transport: name `immu-ship` (Go sidecar, no immudb imports) as the
   shipper; `replicateTx` framing, session, replica and permission
   requirements; add `immu_head`, `immu_tx_alh`, `immu_record_state`,
   `immu_freeze`, `immu_unfreeze` to the API table.
2. Frozen ledger: publication also fails while frozen; `_immu_meta` gains
   `frozen_reason`, `frozen_at` (protection exception list); state the window
   between a restore and the shipper's first check.
3. Recovery after divergence: v1 = operator procedures above; re-import stays
   open for a pure rollback only.
4. `extra` = one `schema.Metadata` entry `immu.idx` with hex value; drop the
   reserved-key fallback; strict parsing rules.
5. Index maintained in `immu_record()`, root copied at finalizing into
   `_immu_tx.index_root`; `_immu_index` gains `key_hash`, `leaf_value`;
   hashing spec above; `immu_index_enable()` for existing ledgers.
6. API: `immu_verifiable_latest` and the new `immu_verify_latest` signature
   replace `immu_index_proof` and the three-argument `immu_verify_latest`.

## Needs the owner (legal and licensing first)

1. **Licence of `schema.proto` and `schema.pb.go`.** Both carry an Apache-2.0
   header from Codenotary, while the repository `LICENSE` is BUSL-1.1 for the
   "Licensed Work". Whether the per-file header governs is a legal question.
   The decision above does not depend on it (we write our own minimal proto
   from wire facts and import nothing), but confirm that this is acceptable,
   and that a test-only dependency on the BUSL Go module (already the case in
   `tests/immudb-verify`) is fine.
2. **Implementing immudb's replication protocol in an Apache-2.0 tool.** A
   clean-room client of a published gRPC API is normally unproblematic, but
   whether shipping a tool that feeds immudb replicas touches the BUSL
   "competitive offering" grant is part of the plan's open "Relicensing"
   question and should be asked of Codenotary together with it.
3. **A new deliverable.** `CLAUDE.md` lists only `src/` files and forbids
   external libraries for them. `immu-ship` is a separate Go binary with
   Go-module dependencies (grpc-go Apache-2.0, protobuf-go BSD-3-Clause) and
   cgo. Approve the tool, its location (`ship/`), and that the
   no-external-libraries rule does not apply to it. `make test` needs Go and
   the module cache (no network after fetching), as Phase 0 already does.
4. **Freeze also blocks publication** (decision 3): a behaviour change beyond
   the plan's "ledgered writes fail".
5. **Recovery:** confirm v1 = freeze plus documented operator procedures, no
   re-import.
