// SPDX-License-Identifier: AGPL-3.0-only
//
// Phase 2 vectors: a second SQL script run through immudb's pkg/database
// exactly like main.go, covering multi-column primary keys, NOT NULL and
// max-length columns, BLOB[n], DROP TABLE followed by CREATE TABLE with the
// same name, ALTER on a multi-column-key table with a NOT NULL column, and a
// transaction that mixes DDL and DML. Writes sql2.json, sql2_keyorder.json
// and proofs2.json.
package main

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"time"

	"github.com/codenotary/immudb/embedded/logger"
	"github.com/codenotary/immudb/embedded/sql"
	"github.com/codenotary/immudb/embedded/store"
	"github.com/codenotary/immudb/pkg/api/schema"
	"github.com/codenotary/immudb/pkg/database"
)

const dbName2 = "vectors2"

var script2 = []struct {
	Name string
	SQL  string
}{
	// Table 1: key (INTEGER, VARCHAR[16]).
	{"create_pairs", "CREATE TABLE pairs (n INTEGER, code VARCHAR[16], label VARCHAR, PRIMARY KEY (n, code))"},
	// Table 2: key (VARCHAR[8], INTEGER), a NOT NULL non-key column.
	{"create_regions", "CREATE TABLE regions (region VARCHAR[8], id INTEGER, qty INTEGER NOT NULL, note VARCHAR, PRIMARY KEY (region, id))"},
	// Table 3: NOT NULL non-key columns, VARCHAR[100], BLOB[64], FLOAT.
	{"create_wide", "CREATE TABLE wide (id INTEGER, name VARCHAR[100] NOT NULL, data BLOB[64], score FLOAT, flag INTEGER NOT NULL, note VARCHAR, PRIMARY KEY id)"},
	{"insert_pairs", "INSERT INTO pairs (n, code, label) VALUES (1, 'a', 'x'), (1, 'b', NULL), (-2, 'zz', 'y')"},
	{"insert_regions", "INSERT INTO regions (region, id, qty, note) VALUES ('eu', 1, 10, 'n'), ('us', 1, 20, NULL), ('eu', 2, 30, NULL)"},
	{"update_pairs", "UPDATE pairs SET label = 'z' WHERE n = 1 AND code = 'b'"},
	{"update_regions", "UPDATE regions SET qty = 11 WHERE region = 'eu' AND id = 1"},
	{"delete_pairs", "DELETE FROM pairs WHERE n = -2 AND code = 'zz'"},
	{"delete_regions", "DELETE FROM regions WHERE region = 'us' AND id = 1"},
	{"insert_wide", "INSERT INTO wide (id, name, data, score, flag, note) VALUES " +
		"(1, 'alice', x'0001ff', 1.5, 1, NULL), (2, 'bob', NULL, NULL, 0, 'n2')"},
	{"update_wide", "UPDATE wide SET score = -2.25, data = x'' WHERE id = 2"},
	{"alter_add", "ALTER TABLE regions ADD COLUMN extra VARCHAR"},
	{"alter_rename", "ALTER TABLE regions RENAME COLUMN qty TO amount"},
	{"alter_drop", "ALTER TABLE regions DROP COLUMN note"},
	{"insert_after_alter", "INSERT INTO regions (region, id, amount, extra) VALUES ('ap', 3, 5, 'e')"},
	// Table 4: dropped while it holds rows.
	{"create_scratch", "CREATE TABLE scratch (id INTEGER, v VARCHAR[10] NOT NULL, PRIMARY KEY id)"},
	{"insert_scratch", "INSERT INTO scratch (id, v) VALUES (1, 'a'), (2, 'b')"},
	{"drop_scratch", "DROP TABLE scratch"},
	// Table 5: same name, new id, different columns.
	{"recreate_scratch", "CREATE TABLE scratch (id INTEGER, w FLOAT, PRIMARY KEY id)"},
	{"insert_scratch_again", "INSERT INTO scratch (id, w) VALUES (1, 0.5)"},
	// Table 6, created in the same transaction as rows of three tables.
	{"mixed_ddl_dml", "BEGIN TRANSACTION; " +
		"INSERT INTO pairs (n, code, label) VALUES (3, 'c', 'w'); " +
		"CREATE TABLE late (k VARCHAR[8], v INTEGER NOT NULL, PRIMARY KEY k); " +
		"INSERT INTO regions (region, id, amount) VALUES ('eu', 9, 99); " +
		"INSERT INTO wide (id, name, flag) VALUES (3, 'carol', 2); " +
		"INSERT INTO late (k, v) VALUES ('k1', 7); " +
		"COMMIT;"},
}

type sqlProofReq struct {
	name, desc, table string
	pk                []any // int64 or string, in primary-key order
	atTx, since       uint64
}

func sqlValue(v any) *schema.SQLValue {
	switch x := v.(type) {
	case int64:
		return &schema.SQLValue{Value: &schema.SQLValue_N{N: x}}
	case string:
		return &schema.SQLValue{Value: &schema.SQLValue_S{S: x}}
	}
	panic(fmt.Sprintf("unsupported pk value %T", v))
}

// maxDropAttempts bounds the re-runs below. The drop transaction has two
// column deletions, so each run has a 1/2 chance of ascending order.
const maxDropAttempts = 64

func phase2(outDir, keyPath string) {
	ctx := context.Background()

	// immudb's DROP TABLE deletes the CTL.COLUMN keys while ranging over a
	// Go map (Table.ColumnsByID, stmt.go DropTableStmt.execAt), so the order
	// of those entries inside the transaction, and with it Eh, Alh and every
	// later header, changes from run to run. To keep the vectors
	// deterministic the script is re-run until every DROP TABLE transaction
	// lists its column deletions in ascending column id order. Each accepted
	// run is still immudb's own output, unmodified.
	var (
		dir      string
		db       database.DB
		stepByID map[uint64]stepTx
		txs      []txVec
		headers  map[uint64]*store.TxHeader
		attempt  int
	)
	for attempt = 1; ; attempt++ {
		if attempt > maxDropAttempts {
			must(fmt.Errorf("no run with ascending DROP TABLE column order in %d attempts", maxDropAttempts), "check")
		}
		d, err := os.MkdirTemp("", "immu-vectors2-")
		must(err, "tempdir")
		dir = d
		db, stepByID = runScript2(ctx, dir)
		st, err := db.CurrentState()
		must(err, "CurrentState")
		txs, headers = collectTxs(ctx, db, stepByID, st.TxId)
		if dropOrderAscending(txs) {
			break
		}
		must(db.Close(), "close db")
		must(os.RemoveAll(dir), "remove")
	}
	defer os.RemoveAll(dir)
	fmt.Printf("sql2: accepted run %d (ascending DROP TABLE column order)\n", attempt)

	tx := func(step string) uint64 {
		for id, s := range stepByID {
			if s.step == step {
				return id
			}
		}
		panic(step)
	}

	var proofs []proofVec
	for _, r := range []sqlProofReq{
		{"sql_regions_eu_1_since_1", "Row regions (region='eu', id=1), latest version (written before ALTER; the value still holds dropped column note), dual proof from tx 1",
			"regions", []any{"eu", int64(1)}, 0, 1},
		{"sql_pairs_neg2_zz_deleted", "Row pairs (n=-2, code='zz') at the transaction that deleted it (AtTx); the entry carries the deleted attribute (md 00), dual proof from tx 1",
			"pairs", []any{int64(-2), "zz"}, tx("delete_pairs"), 1},
	} {
		proofs = append(proofs, sqlProof(ctx, db, r))
	}
	for _, r := range []struct{ tx, since uint64 }{{tx("mixed_ddl_dml"), 1}} {
		proofs = append(proofs, txProof(ctx, db, r.tx, r.since))
	}

	must(db.Close(), "close db")
	fillTreeRoots(filepath.Join(dir, dbName2, "aht"), txs, headers)

	out := output{
		Generator:    "spike/vectors phase2.go (go run .)",
		ImmudbCommit: immudbCommit,
		DbName:       dbName2,
		SQLPrefix:    int(database.SQLPrefix),
		FixedTs:      FixedTs,
		Transactions: txs,
	}
	writeJSON(filepath.Join(outDir, "sql2.json"), out)
	ko := keyOrderPlain(txs, "sql2.json")
	writeJSON(filepath.Join(outDir, "sql2_keyorder.json"), ko)
	writeJSON(filepath.Join(outDir, "proofs2.json"), map[string]any{
		"immudb_commit": immudbCommit, "db_name": dbName2, "proofs": proofs,
	})
	fmt.Printf("wrote %d transactions (sql2), %d key-ordered, %d proofs to %s\n",
		len(txs), len(ko.Transactions), len(proofs), outDir)
	_ = keyPath
}

// sqlProof fetches a VerifiableSQLEntry and checks it the way pkg/client
// VerifyRow does: rebuild the R. row key from table id and every primary
// key value, digest it with the entry's metadata and value, check inclusion
// against Eh and the dual proof.
func sqlProof(ctx context.Context, db database.DB, r sqlProofReq) proofVec {
	var pkv []*schema.SQLValue
	for _, v := range r.pk {
		pkv = append(pkv, sqlValue(v))
	}
	ve, err := db.VerifiableSQLGet(ctx, &schema.VerifiableSQLGetRequest{
		SqlGetRequest: &schema.SQLGetRequest{Table: r.table, PkValues: pkv, AtTx: r.atTx},
		ProveSinceTx:  r.since,
	})
	must(err, "VerifiableSQLGet "+r.name)

	if len(ve.PKIDs) != len(r.pk) {
		must(fmt.Errorf("%s: %d pk ids for %d values", r.name, len(ve.PKIDs), len(r.pk)), "check")
	}
	var pkEnc []byte
	for i, id := range ve.PKIDs {
		enc, _, err := sql.EncodeRawValueAsKey(r.pk[i], ve.ColTypesById[id], int(ve.ColLenById[id]))
		must(err, "encode pk")
		pkEnc = append(pkEnc, enc...)
	}
	rowKey := sql.MapKey([]byte{database.SQLPrefix}, sql.RowPrefix,
		sql.EncodeID(ve.DatabaseId), sql.EncodeID(ve.TableId), sql.EncodeID(sql.PKIndexID), pkEnc)

	md := schema.KVMetadataFromProto(ve.SqlEntry.Metadata)
	if r.atTx != 0 {
		if md == nil || !md.Deleted() {
			must(fmt.Errorf("%s: expected a deleted entry", r.name), "check")
		}
		if ve.SqlEntry.Tx != r.atTx {
			must(fmt.Errorf("%s: entry tx %d, want %d", r.name, ve.SqlEntry.Tx, r.atTx), "check")
		}
	}
	ip := schema.InclusionProofFromProto(ve.InclusionProof)
	dp := schema.DualProofFromProto(ve.VerifiableTx.DualProof)
	edig, err := store.EntrySpecDigestFor(int(ve.VerifiableTx.Tx.Header.Version))
	must(err, "digest fn")
	d := edig(&store.EntrySpec{Key: rowKey, Metadata: md, Value: ve.SqlEntry.Value})
	txh := schema.TxHeaderFromProto(ve.VerifiableTx.Tx.Header)
	verified := "store.VerifyInclusion"
	if !store.VerifyInclusion(ip, d, txh.Eh) {
		must(fmt.Errorf("%s: inclusion proof does not verify", r.name), "check")
	}
	// The R. key must also be one of the transaction's entries.
	found := false
	for _, e := range ve.VerifiableTx.Tx.Entries {
		if bytes.Equal(e.Key, rowKey) {
			found = true
		}
	}
	if !found {
		must(fmt.Errorf("%s: row key not in tx entries", r.name), "check")
	}
	srcH, tgtH := dp.SourceTxHeader, dp.TargetTxHeader
	if srcH.ID != tgtH.ID {
		if !store.VerifyDualProof(dp, srcH.ID, tgtH.ID, srcH.Alh(), tgtH.Alh()) {
			must(fmt.Errorf("%s: dual proof does not verify", r.name), "check")
		}
		verified += " + store.VerifyDualProof"
	}
	bs, err := detMarshal.Marshal(ve)
	must(err, "marshal")
	bj, err := encodeJSON(ve)
	must(err, "proto json")
	return proofVec{
		Name: r.name, Description: r.desc, Table: r.table, PKValues: r.pk,
		TxID: ve.SqlEntry.Tx, ProveSinceTx: r.since, AtTx: r.atTx,
		Message: "immudb.schema.VerifiableSQLEntry", Protobuf: bs, JSON: bj,
		VerifiedBy: verified,
	}
}

func txProof(ctx context.Context, db database.DB, id, since uint64) proofVec {
	vtx, err := db.VerifiableTxByID(ctx, &schema.VerifiableTxRequest{Tx: id, ProveSinceTx: since})
	must(err, "VerifiableTxByID")
	dp := schema.DualProofFromProto(vtx.DualProof)
	srcH, tgtH := dp.SourceTxHeader, dp.TargetTxHeader
	verified := "none (source = target)"
	if srcH.ID != tgtH.ID {
		if !store.VerifyDualProof(dp, srcH.ID, tgtH.ID, srcH.Alh(), tgtH.Alh()) {
			must(fmt.Errorf("vtx %d since %d: dual proof does not verify", id, since), "check")
		}
		verified = "store.VerifyDualProof"
	}
	bs, err := detMarshal.Marshal(vtx)
	must(err, "marshal")
	bj, err := encodeJSON(vtx)
	must(err, "proto json")
	return proofVec{
		Name:        fmt.Sprintf("vtx_%d_since_%d", id, since),
		Description: fmt.Sprintf("Transaction %d (DDL and DML of four tables) with dual proof from tx %d", id, since),
		TxID:        id, ProveSinceTx: since,
		Message: "immudb.schema.VerifiableTx", Protobuf: bs, JSON: bj,
		VerifiedBy: verified,
	}
}

func encodeJSON(m any) (json.RawMessage, error) {
	bs, err := json.Marshal(m)
	return bs, err
}

// runScript2 runs script2 in a fresh database under dir; every step must
// commit exactly one transaction.
func runScript2(ctx context.Context, dir string) (database.DB, map[uint64]stepTx) {
	stOpts := store.DefaultOptions().
		WithTimeFunc(func() time.Time { return time.Unix(FixedTs, 0) }).
		WithSynced(true)
	opts := database.DefaultOptions().WithDBRootPath(dir).WithStoreOptions(stOpts)
	db, err := database.NewDB(dbName2, nil, opts, logger.NewMemoryLogger())
	must(err, "NewDB "+dbName2)

	stepByID := map[uint64]stepTx{}
	var lastStepTx uint64
	for _, s := range script2 {
		_, ctxs, err := db.SQLExec(ctx, nil, &schema.SQLExecRequest{Sql: s.SQL})
		must(err, "exec "+s.Name)
		if len(ctxs) != 1 {
			must(fmt.Errorf("step %s committed %d transactions, want 1", s.Name, len(ctxs)), "check")
		}
		id := ctxs[0].TxHeader().ID
		stepByID[id] = stepTx{s.Name, s.SQL, id}
		lastStepTx = id
	}
	st, err := db.CurrentState()
	must(err, "CurrentState")
	if st.TxId != lastStepTx || int(st.TxId) != len(script2) {
		must(fmt.Errorf("db has %d txs, script produced %d", st.TxId, len(script2)), "check")
	}
	return db, stepByID
}

// dropOrderAscending reports whether, in every DROP TABLE transaction, the
// CTL.COLUMN deletions appear in ascending key (= column id) order.
func dropOrderAscending(txs []txVec) bool {
	colPrefix := append([]byte{database.SQLPrefix}, []byte("CTL.COLUMN.")...)
	for _, t := range txs {
		if !strings.HasPrefix(t.Step, "drop_") {
			continue
		}
		var prev []byte
		for _, e := range t.Entries {
			if !bytes.HasPrefix(e.Key, colPrefix) {
				continue
			}
			if prev != nil && bytes.Compare(prev, e.Key) > 0 {
				return false
			}
			prev = e.Key
		}
	}
	return true
}
