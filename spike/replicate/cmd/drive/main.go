// SPDX-License-Identifier: AGPL-3.0-only
//
// Gate A steps 2 to 7. Builds the transactions with txbuild (no immudb code),
// then talks to a real immudb server built from the pinned commit, using the
// unmodified immudb Go client for transport, queries and verification.
//
//	go run ./cmd/drive -immudb ../../build/bin/immudb -data ../../build/gateA-data
package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"syscall"
	"time"

	"github.com/codenotary/immudb/pkg/api/schema"
	immuclient "github.com/codenotary/immudb/pkg/client"
	"github.com/codenotary/immudb/pkg/stream"
	"google.golang.org/grpc/metadata"

	"immu-sqlite/spike/replicate/script"
	tb "immu-sqlite/spike/replicate/txbuild"
)

const (
	dbName  = "ledger"
	fixedTs = 1763164800
)

var (
	immudbBin = flag.String("immudb", "../../build/bin/immudb", "immudb server binary (pinned commit)")
	dataDir   = flag.String("data", "../../build/gateA-data", "server data dir (wiped first)")
	port      = flag.Int("port", 3323, "server gRPC port")
	gate      = flag.String("gate", "a", "a: immudb entry order, no tx metadata; b: key order + 33-byte extra; bmeta; idx: key order + index root in extra")
	reqMeta   = flag.Bool("reqmeta", false, "start the server with --log-request-metadata (request metadata in its own transactions)")
	keyDir    = flag.String("keys", "../vectors", "dir with test-signing-key.pem and .pub.pem")
)

var failures int

func step(n int, title string)   { fmt.Printf("\n== step %d: %s\n", n, title) }
func ok(format string, a ...any) { fmt.Printf("   ok   "+format+"\n", a...) }
func fail(format string, a ...any) {
	failures++
	fmt.Printf("   FAIL "+format+"\n", a...)
}
func fatal(what string, err error) {
	fmt.Printf("   FATAL %s: %v\n", what, err)
	stopServer()
	os.Exit(1)
}

var server *exec.Cmd

func startServer() {
	abs, _ := filepath.Abs(*keyDir)
	server = exec.Command(*immudbBin,
		"--dir", *dataDir, "--address", "127.0.0.1", "--port", strconv.Itoa(*port),
		"--pgsql-server=false", "--web-server=false", "--metrics-server=false",
		"--signingKey", filepath.Join(abs, "test-signing-key.pem"),
	)
	if *reqMeta {
		server.Args = append(server.Args, "--log-request-metadata")
	}
	logName := "gateA-immudb.log"
	if *gate == "idx" {
		logName = "gateIdx-immudb.log"
	}
	logPath, _ := filepath.Abs(filepath.Join(*dataDir, "..", logName))
	logf, err := os.OpenFile(logPath, os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o644)
	if err != nil {
		fatal("server log", err)
	}
	server.Stdout, server.Stderr = logf, logf
	if err := server.Start(); err != nil {
		fatal("start server", err)
	}
	for i := 0; i < 100; i++ {
		c, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", *port), 200*time.Millisecond)
		if err == nil {
			c.Close()
			fmt.Printf("   server pid %d listening on %d\n", server.Process.Pid, *port)
			return
		}
		time.Sleep(100 * time.Millisecond)
	}
	fatal("server", fmt.Errorf("did not start listening"))
}

func stopServer() {
	if server == nil || server.Process == nil {
		return
	}
	_ = server.Process.Signal(syscall.SIGTERM)
	done := make(chan error, 1)
	go func() { done <- server.Wait() }()
	select {
	case <-done:
	case <-time.After(20 * time.Second):
		_ = server.Process.Kill()
		<-done
	}
	fmt.Printf("   server pid %d stopped\n", server.Process.Pid)
	server = nil
}

func newClient(ctx context.Context, db string, stateDir string) immuclient.ImmuClient {
	abs, _ := filepath.Abs(*keyDir)
	if err := os.MkdirAll(stateDir, 0o755); err != nil {
		fatal("client state dir", err)
	}
	opts := immuclient.DefaultOptions().
		WithAddress("127.0.0.1").WithPort(*port).WithDir(stateDir).
		WithServerSigningPubKey(filepath.Join(abs, "test-signing-key.pub.pem"))
	c := immuclient.NewClient().WithOptions(opts)
	if err := c.OpenSession(ctx, []byte("immudb"), []byte("immudb"), db); err != nil {
		fatal("open session on "+db, err)
	}
	return c
}

type row = []any

func queryRows(ctx context.Context, c immuclient.ImmuClient, q string) ([]row, *schema.SQLQueryResult) {
	res, err := c.SQLQuery(ctx, q, nil, true)
	if err != nil {
		fail("query %q: %v", q, err)
		return nil, nil
	}
	var out []row
	for _, r := range res.Rows {
		var vals row
		for _, v := range r.Values {
			switch x := v.Value.(type) {
			case *schema.SQLValue_N:
				vals = append(vals, x.N)
			case *schema.SQLValue_S:
				vals = append(vals, x.S)
			case *schema.SQLValue_F:
				vals = append(vals, x.F)
			case *schema.SQLValue_Bs:
				vals = append(vals, hex.EncodeToString(x.Bs))
			case *schema.SQLValue_Null:
				vals = append(vals, nil)
			default:
				vals = append(vals, fmt.Sprintf("%T", x))
			}
		}
		out = append(out, vals)
	}
	return out, res
}

func expectRows(ctx context.Context, c immuclient.ImmuClient, q string, want []row) {
	got, res := queryRows(ctx, c, q)
	if res == nil {
		return
	}
	if fmt.Sprint(got) != fmt.Sprint(want) {
		fail("%s\n          columns %v\n          got  %v\n          want %v", q, colNames(res), got, want)
		return
	}
	ok("%s -> %v %v", q, colNames(res), got)
}

func colNames(res *schema.SQLQueryResult) []string {
	var n []string
	for _, c := range res.Columns {
		n = append(n, c.Name)
	}
	return n
}

func checkState(ctx context.Context, c immuclient.ImmuClient, wantID uint64, wantAlh tb.Hash) {
	st, err := c.CurrentState(ctx)
	if err != nil {
		fail("CurrentState: %v", err)
		return
	}
	if st.TxId != wantID || !bytes.Equal(st.TxHash, wantAlh[:]) {
		fail("state: got tx %d alh %x, want tx %d alh %x", st.TxId, st.TxHash, wantID, wantAlh)
		return
	}
	ok("server state = tx %d, alh %x (equals hand-built Alh)", st.TxId, st.TxHash)
}

// The state the replica reports must match what we built; the expected rows
// are the logical result of the script.
var wantOrders = []row{
	{int64(-5), "neg", 0.0},
	{int64(1), "acme", 130.25},
	{int64(3), "initech", -0.5},
	{int64(4), "umbrella", 2.5},
}

const ordersQ = "SELECT id, client, total FROM orders ORDER BY id"

// probeTxMetadata selects immudb's _tx_metadata system column, which makes
// the SQL engine parse the extra field as schema.Metadata. Not one of the
// seven gate steps: reported as a finding, not counted as a failure.
func probeTxMetadata(ctx context.Context, c immuclient.ImmuClient) {
	q := "SELECT id, _tx_metadata FROM orders ORDER BY id"
	res, err := c.SQLQuery(ctx, q, nil, true)
	if err != nil {
		fmt.Printf("   PROBE %s -> error: %v\n", q, err)
		return
	}
	fmt.Printf("   PROBE %s -> %d rows, first: %v\n", q, len(res.Rows), res.Rows[0].Values)
}

func main() {
	flag.Parse()
	ctx := context.Background()

	opts := script.Options{}
	switch *gate {
	case "b":
		opts = script.GateB
	case "bmeta":
		opts = script.GateBMeta
	case "idx":
		opts = script.GateIdx
	}
	fmt.Printf("gate %s (server --log-request-metadata=%v, port %d)\n", *gate, *reqMeta, *port)
	steps, ledger, err := script.BuildWith(fixedTs, opts)
	if err != nil {
		fatal("build", err)
	}
	last := steps[len(steps)-1].Tx

	step(1, "hand-built transactions (see make replicate-check for the byte comparison)")
	for _, s := range steps {
		fmt.Printf("   tx %2d %-20s %d entries, %d export bytes\n", s.Tx.Header.ID, s.Name, len(s.Tx.Entries), len(s.Tx.Export))
	}

	step(2, "start immudb at the pinned commit and create a replica database")
	if err := os.RemoveAll(*dataDir); err != nil {
		fatal("wipe data", err)
	}
	if err := os.MkdirAll(*dataDir, 0o755); err != nil {
		fatal("mkdir", err)
	}
	stateRoot, _ := os.MkdirTemp("", "gateA-client-")
	defer os.RemoveAll(stateRoot)
	startServer()
	defer stopServer()

	admin := newClient(ctx, "defaultdb", filepath.Join(stateRoot, "admin"))
	_, err = admin.CreateDatabaseV2(ctx, dbName, &schema.DatabaseNullableSettings{
		ReplicationSettings: &schema.ReplicationNullableSettings{Replica: &schema.NullableBool{Value: true}},
	})
	if err != nil {
		fatal("CreateDatabaseV2 replica", err)
	}
	ok("database %q created with replica=true and no primary configured", dbName)
	admin.CloseSession(ctx)

	step(3, "send the hand-built transactions through replicateTx (integrity checks on)")
	rc := newClient(ctx, dbName, filepath.Join(stateRoot, "replica"))
	rctx := metadata.NewOutgoingContext(ctx, metadata.Pairs(
		"skip-integrity-check", "false",
		"wait-for-indexing", "true",
	))
	for _, s := range steps {
		st, err := rc.ReplicateTx(rctx)
		if err != nil {
			fatal("ReplicateTx stream", err)
		}
		sender := stream.NewMsgSender(st, make([]byte, 64*1024))
		if err := sender.Send(bytes.NewReader(s.Tx.Export), len(s.Tx.Export), nil); err != nil {
			fail("tx %d send: %v", s.Tx.Header.ID, err)
			continue
		}
		hdr, err := st.CloseAndRecv()
		if err != nil {
			fail("tx %d %s rejected: %v", s.Tx.Header.ID, s.Name, err)
			continue
		}
		var gotEh tb.Hash
		copy(gotEh[:], hdr.EH)
		var gotExtra []byte
		if hdr.Metadata != nil {
			gotExtra = hdr.Metadata.Extra
		}
		var wantExtra []byte
		if md := s.Tx.Header.TxMd; len(md) > 0 {
			wantExtra = md[3:] // 01 || len(2) || extra
		}
		if !bytes.Equal(gotExtra, wantExtra) {
			fail("tx %d: server header extra %x, want %x", s.Tx.Header.ID, gotExtra, wantExtra)
			continue
		}
		if hdr.Id != s.Tx.Header.ID || gotEh != s.Tx.Header.Eh || hdr.Ts != s.Tx.Header.Ts ||
			hdr.BlTxId != s.Tx.Header.BlTxID || !bytes.Equal(hdr.PrevAlh, s.Tx.Header.PrevAlh[:]) {
			fail("tx %d: server header differs: %+v", s.Tx.Header.ID, hdr)
			continue
		}
		ok("tx %2d %-20s accepted, server header id/ts/Eh/BlTxID/PrevAlh match", hdr.Id, s.Name)
	}
	checkState(ctx, rc, last.Header.ID, last.Alh)

	step(4, "query the replica with SQL")
	expectRows(ctx, rc, ordersQ, wantOrders)
	expectRows(ctx, rc, "SELECT name FROM tags", nil)
	probeTxMetadata(ctx, rc)
	if *gate == "idx" {
		checkIdxMetadata(ctx, rc, steps)
	}
	// Time travel to before the delete in tx 7: row 2 must be visible.
	expectRows(ctx, rc, "SELECT id, client, total FROM orders BEFORE TX 7 ORDER BY id", []row{
		{int64(-5), "neg", 0.0}, {int64(1), "acme", 130.25}, {int64(2), "globex", nil}, {int64(3), "initech", -0.5},
	})
	rc.CloseSession(ctx)

	step(5, "restart the server and query again")
	stopServer()
	startServer()
	rc = newClient(ctx, dbName, filepath.Join(stateRoot, "replica"))
	checkState(ctx, rc, last.Header.ID, last.Alh)
	expectRows(ctx, rc, ordersQ, wantOrders)
	if *gate == "idx" {
		checkIdxMetadata(ctx, rc, steps)
	}
	rc.CloseSession(ctx)

	step(6, "promote the replica to primary, then write through normal SQL")
	admin = newClient(ctx, "defaultdb", filepath.Join(stateRoot, "admin"))
	_, err = admin.UpdateDatabaseV2(ctx, dbName, &schema.DatabaseNullableSettings{
		ReplicationSettings: &schema.ReplicationNullableSettings{Replica: &schema.NullableBool{Value: false}},
	})
	if err != nil {
		fatal("UpdateDatabaseV2 replica=false", err)
	}
	ok("database %q promoted (replica=false)", dbName)
	admin.CloseSession(ctx)

	pc := newClient(ctx, dbName, filepath.Join(stateRoot, "primary"))
	res, err := pc.SQLExec(ctx, "INSERT INTO orders (id, client, total) VALUES (5, 'after-promotion', 9.0)", nil)
	if err != nil {
		fail("insert after promotion: %v", err)
	} else {
		h := res.Txs[0].Header
		ok("insert committed as tx %d (BlTxID %d, PrevAlh %x)", h.Id, h.BlTxId, h.PrevAlh)
		if h.Id != last.Header.ID+1 || !bytes.Equal(h.PrevAlh, last.Alh[:]) {
			fail("new tx does not chain onto the hand-built history")
		} else {
			ok("new tx chains onto hand-built tx %d (PrevAlh = its Alh)", last.Header.ID)
		}
		// Recompute the BlRoot the server used from our own Alh list.
		if h.BlTxId > 0 && h.BlTxId <= uint64(len(ledger.Alhs)) {
			r := tb.MerkleRoot(ledger.Alhs[:h.BlTxId])
			if !bytes.Equal(h.BlRoot, r[:]) {
				fail("server BlRoot %x != hand-built tree root %x over tx 1..%d", h.BlRoot, r, h.BlTxId)
			} else {
				ok("server BlRoot equals hand-built tree root over tx 1..%d", h.BlTxId)
			}
		}
		if *gate == "idx" {
			checkPromotedMetadata(ctx, pc, h)
		}
	}
	expectRows(ctx, pc, ordersQ, append(append([]row{}, wantOrders...), row{int64(5), "after-promotion", 9.0}))
	pc.CloseSession(ctx)

	step(7, "verify rows with the unmodified immudb Go client (VerifyRow), signed state checked")
	vc := newClient(ctx, dbName, filepath.Join(stateRoot, "verifier"))
	for _, pk := range []int64{1, -5, 4, 3, 5} {
		q := fmt.Sprintf("SELECT id, client, total FROM orders WHERE id = %d", pk)
		res, err := vc.SQLQuery(ctx, q, nil, true)
		if err != nil || len(res.Rows) != 1 {
			fail("select id=%d: %v", pk, err)
			continue
		}
		r := res.Rows[0]
		err = vc.VerifyRow(ctx, r, "orders", []*schema.SQLValue{r.Values[0]})
		if err != nil {
			fail("VerifyRow orders id=%d: %v", pk, err)
			continue
		}
		origin := "hand-built"
		if pk == 5 {
			origin = "written by the server after promotion"
		}
		ok("VerifyRow orders id=%d (%s)", pk, origin)
	}
	vtxIDs := []uint64{1, 7, last.Header.ID}
	if *gate == "idx" {
		vtxIDs = nil
		for _, s := range steps {
			vtxIDs = append(vtxIDs, s.Tx.Header.ID)
		}
	}
	for i, id := range vtxIDs {
		tx, err := vc.VerifiedTxByID(ctx, id)
		if err != nil {
			fail("VerifiedTxByID %d: %v", id, err)
			continue
		}
		if *gate == "idx" {
			var got []byte
			if tx.Header.Metadata != nil {
				got = tx.Header.Metadata.Extra
			}
			if want := script.IndexExtra(steps[i].IndexRoot); !bytes.Equal(got, want) {
				fail("VerifiedTxByID %d: header extra %q, want %q", id, got, want)
				continue
			}
			ok("VerifiedTxByID %d (%d entries), verified header extra = immu.idx 01%x", id, len(tx.Entries), steps[i].IndexRoot)
			continue
		}
		ok("VerifiedTxByID %d (%d entries)", id, len(tx.Entries))
	}
	vc.CloseSession(ctx)

	fmt.Println()
	if failures > 0 {
		fmt.Printf("gate %s: %d failures\n", *gate, failures)
		stopServer()
		os.Exit(1)
	}
	_ = sha256.New
	fmt.Printf("gate %s: all steps passed\n", *gate)
}

// checkIdxMetadata asks the replica's SQL engine for _tx_metadata of every
// row revision and compares it with the index root of the transaction that
// wrote the revision. The engine has no _tx_id column: revision n of a row
// is the n-th write of its key in the hand-built script.
func checkIdxMetadata(ctx context.Context, c immuclient.ImmuClient, steps []script.Step) {
	writes := map[string][]int{} // key -> step indexes
	rowTx := map[int]bool{}
	for i, s := range steps {
		for _, e := range s.Tx.Entries {
			writes[string(e.Key)] = append(writes[string(e.Key)], i)
			if bytes.HasPrefix(e.Key, []byte("\x02R.")) {
				rowTx[i] = true
			}
		}
	}
	idCol := tb.Column{ID: 1, Name: "id", Type: tb.Integer}
	nameCol := tb.Column{ID: 1, Name: "name", Type: tb.Varchar, MaxLen: 32}
	seen := map[int]bool{}
	revs := 0
	for _, q := range []struct {
		sql   string
		table uint32
		col   tb.Column
	}{
		{"SELECT id, _rev, _tx_metadata FROM (HISTORY OF orders)", 1, idCol},
		{"SELECT name, _rev, _tx_metadata FROM (HISTORY OF tags)", 2, nameCol},
	} {
		rows, res := queryRows(ctx, c, q.sql)
		if res == nil {
			return
		}
		for _, r := range rows {
			key, err := tb.RowKey(q.table, []tb.Column{q.col}, []tb.Value{r[0]})
			if err != nil {
				fail("row key %v: %v", r[0], err)
				continue
			}
			rev, _ := r[1].(int64)
			w := writes[string(key)]
			if rev < 1 || int(rev) > len(w) {
				fail("%s: row %v rev %d, %d writes", q.sql, r[0], rev, len(w))
				continue
			}
			si := w[rev-1]
			js, _ := r[2].(string)
			var md map[string]string
			if err := json.Unmarshal([]byte(js), &md); err != nil {
				fail("row %v rev %d: _tx_metadata %q: %v", r[0], rev, js, err)
				continue
			}
			want := "01" + hex.EncodeToString(steps[si].IndexRoot[:])
			if len(md) != 1 || md["immu.idx"] != want {
				fail("row %v rev %d (tx %d): _tx_metadata %s, want {\"immu.idx\":%q}", r[0], rev, si+1, js, want)
				continue
			}
			seen[si] = true
			revs++
		}
	}
	for i := range rowTx {
		if !seen[i] {
			fail("tx %d writes a row but no revision showed its _tx_metadata", i+1)
		}
	}
	ok("_tx_metadata of %d row revisions = {\"immu.idx\": \"01\" + hand-built index root of the writing tx}; %d of %d txs covered (the rest are catalog-only)",
		revs, len(seen), len(steps))
	expectRowsFn(ctx, c, "SELECT id, _tx_metadata FROM orders ORDER BY id")
}

func expectRowsFn(ctx context.Context, c immuclient.ImmuClient, q string) {
	rows, res := queryRows(ctx, c, q)
	if res != nil {
		ok("%s -> %d rows, first %v", q, len(rows), rows[0])
	}
}

// checkPromotedMetadata: the server's own transaction after promotion
// carries no index root; with --log-request-metadata it carries the
// server's usr/ip entries, and _tx_metadata still parses for all rows.
func checkPromotedMetadata(ctx context.Context, c immuclient.ImmuClient, h *schema.TxHeader) {
	var extra []byte
	if h.Metadata != nil {
		extra = h.Metadata.Extra
	}
	if bytes.Contains(extra, []byte("immu.idx")) {
		fail("server-written tx %d carries an index root: %q", h.Id, extra)
	}
	if *reqMeta && !bytes.Contains(extra, []byte("usr")) {
		fail("server-written tx %d: expected request metadata, extra %q", h.Id, extra)
	}
	if !*reqMeta && len(extra) != 0 {
		fail("server-written tx %d: unexpected extra %q", h.Id, extra)
	}
	ok("server-written tx %d extra = %q (no immu.idx)", h.Id, extra)
	rows, res := queryRows(ctx, c, "SELECT id, _tx_metadata FROM orders ORDER BY id")
	if res != nil {
		ok("SELECT id, _tx_metadata FROM orders ORDER BY id -> %v", rows)
	}
}
