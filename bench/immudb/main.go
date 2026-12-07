// SPDX-License-Identifier: AGPL-3.0-only
//
// immudb side of the benchmark. Runs the fixed workload (see bench/sqlite for
// the identical C driver) against immudb at the pinned commit
// 2a8917177ffdc3831e7c7ce99e75874a8b216add, in one of two modes, and prints
// one JSON object per workload to stdout (JSONL). Logs go to stderr.
//
// Benchmark code only: it imports immudb (BUSL-1.1) as a Go module and is
// never shipped.
//
//	-mode embedded  immudb's pkg/database in-process (the layer the server
//	                uses, SQL engine embedded/sql over embedded/store).
//	-mode server    build/bin/immudb on 127.0.0.1:3324, Go SDK over gRPC with
//	                a session, database "bench".
//
// immudb defaults relied on (pinned commit, nothing is tuned):
//   - store.Options.Synced = true (server: --synced default true). Commits
//     wait for fsync. Fsync is group commit: a background syncer wakes on the
//     first precommitted tx, sleeps SyncFrequency/4 (20ms/4 = 5ms) slices
//     while more txs keep arriving (up to 4), then flushes and syncs the
//     value log, tx log and commit log. With one client that is one ~5ms
//     sleep plus the fsync per commit. On darwin the sync is os.File.Sync,
//     which Go implements with F_FULLFSYNC.
//   - Indexing is asynchronous: the SQL engine commits with AsyncCommit (no
//     wait for the B-tree index). Statements that read (UPDATE, SELECT) wait
//     for the index to catch up to the tx they need. Index (tbtree) and AHT
//     data are flushed/synced by thresholds (index SyncThld 1,000,000, AHT
//     SyncThld 100,000), not per commit.
//   - MaxTxEntries = 1024 entries per tx. One SQL row with only a PK is one
//     entry, so batch-size above roughly 1000 hits this limit.
//   - MaxActiveTransactions 1000, MVCCReadSetLimit 100,000.
//   - Embedded uses database.DefaultOptions() (store FileSize default,
//     MaxValueLen 4KB); the server's per-database defaults differ only in
//     FileSize (512MB) and MaxValueLen (32MB), irrelevant here.
//
// Phase 2 workloads, after the proof workloads (same order as bench/sqlite):
//
//	alter_add_column  -alters x ALTER TABLE orders ADD COLUMN noteK VARCHAR,
//	                  one SQLExec (one tx) each.
//	enable_existing   bringing an existing -legacy-rows table into immudb:
//	                  CREATE TABLE legacy plus INSERTs of up to 1,000 rows per
//	                  SQLExec (MaxTxEntries is 1,024), timed together; latency
//	                  per SQLExec. The immu-sqlite counterpart is immu_enable
//	                  with chunked backfill of rows already in SQLite.
//	audit             no immudb equivalent; skipped with a log line.
//
// Phase 4 workloads prove_latest, verify_latest and prove_absent (immu-sqlite's
// current-value index) have no immudb equivalent: immudb proves inclusion of
// an entry (VerifiableSQLGet, timed in prove_row), never that it is the
// latest one or that a key is absent. They are accepted and skipped with a
// log line, so both drivers take the same -workloads list.
//
// Proof workloads (after the write and read workloads, same data; see
// proofRun below): state, prove_row, verify_row. All states are signed with an
// ECDSA P-256 key generated per run:
//   - embedded: pkg/database has no signer; the driver signs as the server
//     does: pkg/signer's NewSignerFromPKey (the signer the server builds from
//     --signingKey) over ImmutableState.ToBytes(), the body of the server's
//     stateSigner.Sign (pkg/server/state_signer.go), restated here because
//     importing pkg/server would add its dependencies to go.mod.
//   - server: started with --signingKey <data>/immudb-server-signing/key.pem
//     (a generated P-256 key, SEC 1 PEM). The flag is only passed when a
//     proof workload is selected.
package main

import (
	"context"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"crypto/x509"
	"encoding/binary"
	"encoding/json"
	"encoding/pem"
	"errors"
	"flag"
	"fmt"
	"io/fs"
	"math"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"syscall"
	"time"

	"github.com/codenotary/immudb/embedded/logger"
	"github.com/codenotary/immudb/embedded/sql"
	"github.com/codenotary/immudb/embedded/store"
	"github.com/codenotary/immudb/pkg/api/schema"
	immuclient "github.com/codenotary/immudb/pkg/client"
	"github.com/codenotary/immudb/pkg/database"
	"github.com/codenotary/immudb/pkg/signer"
	"google.golang.org/protobuf/proto"
)

var (
	mode       = flag.String("mode", "embedded", "embedded | server")
	dataRoot   = flag.String("data", "build/bench", "root for data dirs; <data>/immudb-<mode> is wiped and recreated")
	immudbBin  = flag.String("immudb", "build/bin/immudb", "immudb server binary (pinned commit), server mode only")
	port       = flag.Int("port", 3324, "server gRPC port, server mode only")
	n1         = flag.Int("n1", 1000, "rows for insert_single and update_single")
	batches    = flag.Int("batches", 100, "transactions for insert_batch")
	batchSize  = flag.Int("batch-size", 100, "rows per insert_batch transaction")
	reads      = flag.Int("reads", 10000, "point queries for read_point")
	proofs     = flag.Int("proofs", 2000, "calls for state, prove_row and verify_row (server: prove_verify_row)")
	workloads  = flag.String("workloads", "insert_single,insert_batch,update_single,read_point,state,prove_row,verify_row,alter_add_column,enable_existing,audit", "comma-separated workloads, run in order")
	legacyRows = flag.Int("legacy-rows", 20000, "rows for enable_existing")
	alters     = flag.Int("alters", 20, "ADD COLUMNs for alter_add_column")
	check      = flag.Bool("check", true, "sanity check row count and one updated row after the workloads")
)

const createTable = "CREATE TABLE orders (id INTEGER, customer VARCHAR[64], total FLOAT, PRIMARY KEY id)"

// legacyChunk rows per transaction for enable_existing, under MaxTxEntries 1,024.
const legacyChunk = 1000

func logf(format string, a ...any) { fmt.Fprintf(os.Stderr, format+"\n", a...) }

func die(format string, a ...any) {
	logf("FATAL: "+format, a...)
	stopServer()
	os.Exit(1)
}

// engine abstracts the two modes. exec runs one SQLExec (one transaction
// unless the SQL says otherwise) and returns the number of committed txs.
// query runs one SELECT, reads every row fully and returns the rows.
type engine interface {
	name() string
	exec(ctx context.Context, q string) (int, error)
	query(ctx context.Context, q string) ([][]any, error)
	close()
	// dbDir is the directory holding only the bench database.
	dbDir() string
}

// ---- embedded ----

type embedded struct {
	db  database.DB
	dir string
}

func openEmbedded(dir string) *embedded {
	lg := logger.NewSimpleLoggerWithLevel("immudb ", os.Stderr, logger.LogWarn)
	opts := database.DefaultOptions().WithDBRootPath(dir)
	opts.GetStoreOptions().WithLogger(lg)
	db, err := database.NewDB("bench", nil, opts, lg)
	if err != nil {
		die("NewDB: %v", err)
	}
	return &embedded{db: db, dir: dir}
}

func (e *embedded) name() string  { return "immudb-embedded" }
func (e *embedded) dbDir() string { return filepath.Join(e.dir, "bench") }
func (e *embedded) close() {
	if err := e.db.Close(); err != nil {
		logf("close: %v", err)
	}
}

func (e *embedded) exec(ctx context.Context, q string) (int, error) {
	_, ctxs, err := e.db.SQLExec(ctx, nil, &schema.SQLExecRequest{Sql: q})
	return len(ctxs), err
}

func (e *embedded) query(ctx context.Context, q string) ([][]any, error) {
	r, err := e.db.SQLQuery(ctx, nil, &schema.SQLQueryRequest{Sql: q})
	if err != nil {
		return nil, err
	}
	defer r.Close()
	var out [][]any
	for {
		row, err := r.Read(ctx)
		if errors.Is(err, sql.ErrNoMoreRows) {
			return out, nil
		}
		if err != nil {
			return nil, err
		}
		vals := make([]any, len(row.ValuesByPosition))
		for i, v := range row.ValuesByPosition {
			vals[i] = v.RawValue()
		}
		out = append(out, vals)
	}
}

// ---- server ----

var server *exec.Cmd

func startServer(dir, logPath string, extra ...string) {
	args := []string{
		"--dir", dir, "--address", "127.0.0.1", "--port", strconv.Itoa(*port),
		// Only to keep every listener off non-loopback interfaces; these
		// side servers are not on the SQL path.
		"--pgsql-server=false", "--web-server=false", "--metrics-server=false",
	}
	server = exec.Command(*immudbBin, append(args, extra...)...)
	// immudb resolves --logfile under its data dir, so capture output instead.
	lf, err := os.OpenFile(logPath, os.O_CREATE|os.O_TRUNC|os.O_WRONLY, 0o644)
	if err != nil {
		die("server log: %v", err)
	}
	server.Stdout, server.Stderr = lf, lf
	if err := server.Start(); err != nil {
		die("start server: %v", err)
	}
	for i := 0; i < 200; i++ {
		c, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", *port), 200*time.Millisecond)
		if err == nil {
			c.Close()
			logf("server pid %d listening on 127.0.0.1:%d, log %s", server.Process.Pid, *port, logPath)
			return
		}
		time.Sleep(100 * time.Millisecond)
	}
	die("server did not start listening (log %s)", logPath)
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
	logf("server pid %d stopped", server.Process.Pid)
	server = nil
}

func newClient(ctx context.Context, db, stateDir string, pubKeyPath ...string) immuclient.ImmuClient {
	if err := os.MkdirAll(stateDir, 0o755); err != nil {
		die("client state dir: %v", err)
	}
	opts := immuclient.DefaultOptions().WithAddress("127.0.0.1").WithPort(*port).WithDir(stateDir)
	if len(pubKeyPath) > 0 && pubKeyPath[0] != "" {
		opts = opts.WithServerSigningPubKey(pubKeyPath[0])
	}
	c := immuclient.NewClient().WithOptions(opts)
	if err := c.OpenSession(ctx, []byte("immudb"), []byte("immudb"), db); err != nil {
		die("open session on %s: %v", db, err)
	}
	return c
}

type remote struct {
	c   immuclient.ImmuClient
	dir string
}

func (r *remote) name() string  { return "immudb-server" }
func (r *remote) dbDir() string { return filepath.Join(r.dir, "bench") }
func (r *remote) close() {
	if err := r.c.CloseSession(context.Background()); err != nil {
		logf("close session: %v", err)
	}
	stopServer()
}

func (r *remote) exec(ctx context.Context, q string) (int, error) {
	res, err := r.c.SQLExec(ctx, q, nil)
	if err != nil {
		return 0, err
	}
	return len(res.Txs), nil
}

func (r *remote) query(ctx context.Context, q string) ([][]any, error) {
	res, err := r.c.SQLQuery(ctx, q, nil, true)
	if err != nil {
		return nil, err
	}
	var out [][]any
	for _, row := range res.Rows {
		vals := make([]any, len(row.Values))
		for i, v := range row.Values {
			vals[i] = schema.RawValue(v)
		}
		out = append(out, vals)
	}
	return out, nil
}

// ---- measurement ----

type result struct {
	Engine      string  `json:"engine"`
	Workload    string  `json:"workload"`
	Ops         int     `json:"ops"`
	Txs         int     `json:"txs"`
	Seconds     float64 `json:"seconds"`
	OpsPerSec   float64 `json:"ops_per_sec"`
	TxsPerSec   float64 `json:"txs_per_sec"`
	P50Ms       float64 `json:"p50_ms"`
	P99Ms       float64 `json:"p99_ms"`
	BytesOnDisk int64   `json:"bytes_on_disk"`
	Notes       string  `json:"notes"`
}

// percentile uses nearest rank on the sorted latencies.
func percentile(sorted []time.Duration, p float64) float64 {
	if len(sorted) == 0 {
		return 0
	}
	k := int(math.Ceil(p/100*float64(len(sorted)))) - 1
	if k < 0 {
		k = 0
	}
	return float64(sorted[k].Nanoseconds()) / 1e6
}

func dirSize(dir string) int64 {
	var total int64
	_ = filepath.WalkDir(dir, func(_ string, d fs.DirEntry, err error) error {
		if err != nil || d.IsDir() {
			return nil
		}
		if info, err := d.Info(); err == nil {
			total += info.Size()
		}
		return nil
	})
	return total
}

func flt(v float64) string { return strconv.FormatFloat(v, 'f', 1, 64) }

func insertRow(id int) string {
	return fmt.Sprintf("(%d, 'customer-%d', %s)", id, id, flt(float64(id)*1.5))
}

func main() {
	flag.Parse()
	ctx := context.Background()

	if *mode != "embedded" && *mode != "server" {
		die("unknown -mode %q", *mode)
	}
	root, err := filepath.Abs(*dataRoot)
	if err != nil {
		die("data root: %v", err)
	}
	dataDir := filepath.Join(root, "immudb-"+*mode)
	if err := os.RemoveAll(dataDir); err != nil {
		die("wipe %s: %v", dataDir, err)
	}
	if err := os.MkdirAll(dataDir, 0o755); err != nil {
		die("mkdir %s: %v", dataDir, err)
	}

	var eng engine
	var keys *signingKeys
	if wantProofs() {
		keys = newSigningKeys(filepath.Join(root, "immudb-"+*mode+"-signing"))
	}
	if *mode == "embedded" {
		eng = openEmbedded(dataDir)
	} else {
		stateDir := filepath.Join(root, "immudb-server-client")
		_ = os.RemoveAll(stateDir)
		var extra []string
		if keys != nil {
			extra = append(extra, "--signingKey", keys.privPath)
		}
		startServer(dataDir, filepath.Join(root, "immudb-server.log"), extra...)
		admin := newClient(ctx, "defaultdb", filepath.Join(stateDir, "admin"))
		if _, err := admin.CreateDatabaseV2(ctx, "bench", nil); err != nil {
			die("CreateDatabaseV2 bench: %v", err)
		}
		_ = admin.CloseSession(ctx)
		eng = &remote{c: newClient(ctx, "bench", filepath.Join(stateDir, "bench")), dir: dataDir}
	}

	if _, err := eng.exec(ctx, createTable); err != nil {
		die("create table: %v", err)
	}
	logf("%s: data dir %s", eng.name(), dataDir)

	enc := json.NewEncoder(os.Stdout)
	ran := map[string]bool{}
	existing := 0 // rows currently in the table
	legacyDone := false
	var pr *proofRun

	for _, w := range strings.Split(*workloads, ",") {
		w = strings.TrimSpace(w)
		if isProofWorkload(w) {
			if pr == nil {
				pr = newProofRun(ctx, eng, keys, existing, ran, filepath.Join(root, "immudb-server-client"))
			}
			for _, r := range pr.run(w) {
				r.BytesOnDisk = dirSize(dataDir)
				if eng.name() == "immudb-server" {
					r.Notes += fmt.Sprintf("; bytes_on_disk is the whole server dir (systemdb, defaultdb, bench); bench db alone %d", dirSize(eng.dbDir()))
				}
				if err := enc.Encode(r); err != nil {
					die("write output: %v", err)
				}
			}
			continue
		}
		var stmts []string
		var ops int
		var notes string
		isRead := false
		switch w {
		case "audit":
			logf("%s: audit skipped: immudb has no full-audit call (verification is per proof, client side)", eng.name())
			continue
		case "prove_latest", "verify_latest", "prove_absent":
			logf("%s: %s skipped: immudb has no current-value or absence proof (VerifiableSQLGet proves inclusion only; see prove_row)", eng.name(), w)
			continue
		case "alter_add_column":
			for k := 1; k <= *alters; k++ {
				stmts = append(stmts, fmt.Sprintf("ALTER TABLE orders ADD COLUMN note%d VARCHAR", k))
			}
			ops = *alters
			notes = fmt.Sprintf("ALTER TABLE orders ADD COLUMN noteK VARCHAR, K = 1..%d, one SQLExec (one tx) each; orders has %d rows", *alters, existing)
		case "enable_existing":
			stmts = append(stmts, "CREATE TABLE legacy (id INTEGER, customer VARCHAR[64], total FLOAT, PRIMARY KEY id)")
			for start := 1; start <= *legacyRows; start += legacyChunk {
				var sb strings.Builder
				sb.WriteString("INSERT INTO legacy (id, customer, total) VALUES ")
				for id := start; id < start+legacyChunk && id <= *legacyRows; id++ {
					if id > start {
						sb.WriteString(", ")
					}
					sb.WriteString(insertRow(id))
				}
				stmts = append(stmts, sb.String())
			}
			ops = *legacyRows
			notes = fmt.Sprintf("CREATE TABLE legacy + %d multi-row INSERTs of up to %d rows (MaxTxEntries 1,024), one SQLExec (one tx) each, literal values; ops = rows, latency per SQLExec", len(stmts)-1, legacyChunk)
		case "insert_single":
			for id := 1; id <= *n1; id++ {
				stmts = append(stmts, "INSERT INTO orders (id, customer, total) VALUES "+insertRow(id))
			}
			ops = *n1
			notes = "one single-row INSERT per SQLExec (autocommit), literal values"
		case "insert_batch":
			start := *n1 + 1
			for b := 0; b < *batches; b++ {
				var sb strings.Builder
				sb.WriteString("INSERT INTO orders (id, customer, total) VALUES ")
				for j := 0; j < *batchSize; j++ {
					if j > 0 {
						sb.WriteString(", ")
					}
					sb.WriteString(insertRow(start + b**batchSize + j))
				}
				stmts = append(stmts, sb.String())
			}
			ops = *batches * *batchSize
			notes = fmt.Sprintf("one multi-row INSERT ... VALUES of %d rows per SQLExec = one tx, literal values", *batchSize)
		case "update_single":
			for k := 1; k <= *n1; k++ {
				stmts = append(stmts, fmt.Sprintf("UPDATE orders SET total = total + 1.0 WHERE id = %d", k))
			}
			ops = *n1
			notes = "one UPDATE ... WHERE id = k per SQLExec (autocommit), literal values"
		case "read_point":
			if existing == 0 {
				die("read_point needs rows; run an insert workload first")
			}
			for i := 0; i < *reads; i++ {
				stmts = append(stmts, fmt.Sprintf("SELECT customer, total FROM orders WHERE id = %d", i%existing+1))
			}
			ops = *reads
			isRead = true
			notes = "SELECT by PK, no explicit tx, all rows read; ids cycle 1..rows"
		default:
			die("unknown workload %q", w)
		}
		lat := make([]time.Duration, 0, len(stmts))
		txs := 0
		t0 := time.Now()
		for _, q := range stmts {
			s := time.Now()
			if isRead {
				rows, err := eng.query(ctx, q)
				if err != nil {
					die("%s: %q: %v", w, q, err)
				}
				if len(rows) != 1 || len(rows[0]) != 2 {
					die("%s: %q returned %v", w, q, rows)
				}
			} else {
				n, err := eng.exec(ctx, q)
				if err != nil {
					die("%s: %.80q: %v", w, q, err)
				}
				txs += n
			}
			lat = append(lat, time.Since(s))
		}
		wall := time.Since(t0).Seconds()

		if !isRead && txs != len(stmts) {
			die("%s: expected %d committed txs, got %d", w, len(stmts), txs)
		}
		switch w {
		case "insert_single":
			existing += *n1
		case "insert_batch":
			existing += *batches * *batchSize
		case "enable_existing":
			legacyDone = true
		}
		ran[w] = true

		sort.Slice(lat, func(i, j int) bool { return lat[i] < lat[j] })
		r := result{
			Engine: eng.name(), Workload: w, Ops: ops, Txs: txs, Seconds: wall,
			OpsPerSec: float64(ops) / wall,
			P50Ms:     percentile(lat, 50), P99Ms: percentile(lat, 99),
			// Measured right after the workload, without waiting for
			// asynchronous indexing; whole data dir.
			BytesOnDisk: dirSize(dataDir),
			Notes:       notes,
		}
		if txs > 0 {
			r.TxsPerSec = float64(txs) / wall
		}
		if eng.name() == "immudb-server" {
			r.Notes += fmt.Sprintf("; bytes_on_disk is the whole server dir (systemdb, defaultdb, bench); bench db alone %d", dirSize(eng.dbDir()))
		}
		if err := enc.Encode(r); err != nil {
			die("write output: %v", err)
		}
	}

	if *check {
		rows, err := eng.query(ctx, "SELECT COUNT(*) FROM orders")
		if err != nil {
			die("check count: %v", err)
		}
		got := rows[0][0]
		if fmt.Sprint(got) != strconv.Itoa(existing) {
			die("check: COUNT(*) = %v, want %d", got, existing)
		}
		logf("check: COUNT(*) = %v ok", got)
		if legacyDone {
			rows, err := eng.query(ctx, "SELECT COUNT(*) FROM legacy")
			if err != nil || len(rows) != 1 || fmt.Sprint(rows[0][0]) != strconv.Itoa(*legacyRows) {
				die("check legacy: %v %v, want %d", rows, err, *legacyRows)
			}
			logf("check: legacy COUNT(*) = %v ok", rows[0][0])
		}
		if ran["insert_single"] && *n1 > 0 {
			k := *n1
			want := float64(k) * 1.5
			if ran["update_single"] {
				want += 1.0
			}
			rows, err := eng.query(ctx, fmt.Sprintf("SELECT customer, total FROM orders WHERE id = %d", k))
			if err != nil || len(rows) != 1 {
				die("check row %d: %v %v", k, rows, err)
			}
			if rows[0][0] != fmt.Sprintf("customer-%d", k) || rows[0][1] != want {
				die("check row %d: got %v, want [customer-%d %v]", k, rows[0], k, want)
			}
			logf("check: row %d = %v ok", k, rows[0])
		}
	}
	if pr != nil {
		pr.close()
	}
	eng.close()
}

// ---- proof workloads ----
//
// state      -proofs calls fetching the current signed state.
//            embedded: db.CurrentState() + Db name + server.NewStateSigner
//            Sign, as ImmuServer.CurrentState does.
//            server: client CurrentState (gRPC) on the benchmark session,
//            whose client has no server public key configured, so the client
//            does not check the signature (one state is checked afterwards,
//            untimed).
// prove_row  -proofs VerifiableSQLGet of pseudo-random existing ids (splitmix64,
//            fixed seed, the same id sequence as bench/sqlite), ProveSinceTx =
//            the previous proof's target tx (0 for the first).
//            embedded: db.VerifiableSQLGet + signing of the target state as
//            ImmuServer.VerifiableSQLGet does. server: the raw gRPC
//            ServiceClient.VerifiableSQLGet only (no client verification).
// verify_row embedded: verification only, of the prove_row messages in order,
//            the way immudb's client VerifyRow does (row key rebuilt from the
//            pk value, row decoded and compared, inclusion proof against Eh,
//            dual proof from the previous state, signature of the new state),
//            with immudb's store/schema functions; each message is
//            proto.Unmarshal-ed inside the timing, as bench/sqlite's verifier
//            parses bytes.
//            server: cannot be split; client.VerifyRow end to end (state
//            from the client's state cache, VerifiableSQLGet, verification,
//            state saved) reported as prove_verify_row.

const proofSeed uint64 = 20261115

type splitmix struct{ s uint64 }

func (r *splitmix) next() uint64 {
	r.s += 0x9E3779B97F4A7C15
	z := r.s
	z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9
	z = (z ^ (z >> 27)) * 0x94D049BB133111EB
	return z ^ (z >> 31)
}

func isProofWorkload(w string) bool { return w == "state" || w == "prove_row" || w == "verify_row" }

func wantProofs() bool {
	for _, w := range strings.Split(*workloads, ",") {
		if isProofWorkload(strings.TrimSpace(w)) {
			return true
		}
	}
	return false
}

type signingKeys struct {
	key      *ecdsa.PrivateKey
	privPath string // SEC 1 "EC PRIVATE KEY" PEM, what --signingKey reads
	pubPath  string // PKIX "PUBLIC KEY" PEM, what the client's WithServerSigningPubKey reads
}

func newSigningKeys(dir string) *signingKeys {
	_ = os.RemoveAll(dir)
	if err := os.MkdirAll(dir, 0o700); err != nil {
		die("signing key dir: %v", err)
	}
	key, err := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	if err != nil {
		die("generate key: %v", err)
	}
	der, err := x509.MarshalECPrivateKey(key)
	if err != nil {
		die("marshal key: %v", err)
	}
	pub, err := x509.MarshalPKIXPublicKey(&key.PublicKey)
	if err != nil {
		die("marshal public key: %v", err)
	}
	k := &signingKeys{key: key, privPath: filepath.Join(dir, "key.pem"), pubPath: filepath.Join(dir, "pub.pem")}
	if err := os.WriteFile(k.privPath, pem.EncodeToMemory(&pem.Block{Type: "EC PRIVATE KEY", Bytes: der}), 0o600); err != nil {
		die("write key: %v", err)
	}
	if err := os.WriteFile(k.pubPath, pem.EncodeToMemory(&pem.Block{Type: "PUBLIC KEY", Bytes: pub}), 0o644); err != nil {
		die("write public key: %v", err)
	}
	return k
}

// stateSigner does what pkg/server's stateSigner.Sign does at the pinned
// commit: sign state.ToBytes() and attach signature and public key.
type stateSigner struct{ s signer.Signer }

func (sts stateSigner) Sign(state *schema.ImmutableState) error {
	sig, pub, err := sts.s.Sign(state.ToBytes())
	state.Signature = &schema.Signature{Signature: sig, PublicKey: pub}
	return err
}

type proofRun struct {
	ctx         context.Context
	eng         engine
	keys        *signingKeys
	signer      stateSigner // embedded only
	nrows       int
	updatedUpto int // ids 1..updatedUpto had total += 1.0
	clientDir   string

	// prove_row output, consumed by verify_row (embedded)
	ids        []int
	msgs       [][]byte
	lastTarget uint64
	verifyCli  immuclient.ImmuClient
}

func newProofRun(ctx context.Context, eng engine, keys *signingKeys, existing int, ran map[string]bool, clientDir string) *proofRun {
	if keys == nil {
		die("proof workloads need a signing key")
	}
	if existing == 0 {
		die("proof workloads need rows; run the insert workloads first")
	}
	if !ran["insert_single"] {
		die("proof workloads assume ids 1..rows; run insert_single first")
	}
	p := &proofRun{ctx: ctx, eng: eng, keys: keys, nrows: existing, clientDir: clientDir}
	if ran["update_single"] {
		p.updatedUpto = *n1
	}
	// Untimed: make sure every committed tx is indexed (VerifiableSQLGet reads
	// the latest indexed value) and the server has caught up.
	if _, err := eng.query(ctx, "SELECT COUNT(*) FROM orders"); err != nil {
		die("proofs: count: %v", err)
	}
	if e, ok := eng.(*embedded); ok {
		st, err := e.db.CurrentState()
		if err != nil {
			die("CurrentState: %v", err)
		}
		if err := e.db.WaitForIndexingUpto(ctx, st.TxId); err != nil {
			die("WaitForIndexingUpto: %v", err)
		}
		p.signer = stateSigner{signer.NewSignerFromPKey(rand.Reader, keys.key)}
	}
	return p
}

func (p *proofRun) close() {
	if p.verifyCli != nil {
		_ = p.verifyCli.CloseSession(context.Background())
	}
}

func (p *proofRun) total(id int) float64 {
	t := float64(id) * 1.5
	if id <= p.updatedUpto {
		t += 1.0
	}
	return t
}

func pkValue(id int) []*schema.SQLValue {
	return []*schema.SQLValue{{Value: &schema.SQLValue_N{N: int64(id)}}}
}

func sqlGetReq(id int, since uint64) *schema.VerifiableSQLGetRequest {
	return &schema.VerifiableSQLGetRequest{
		SqlGetRequest: &schema.SQLGetRequest{Table: "orders", PkValues: pkValue(id)},
		ProveSinceTx:  since,
	}
}

func durSum(lat []time.Duration) float64 {
	var s time.Duration
	for _, d := range lat {
		s += d
	}
	return s.Seconds()
}

func (p *proofRun) result(w string, lat []time.Duration, seconds float64, notes string) result {
	ops := len(lat)
	sorted := append([]time.Duration(nil), lat...)
	sort.Slice(sorted, func(i, j int) bool { return sorted[i] < sorted[j] })
	r := result{Engine: p.eng.name(), Workload: w, Ops: ops, Seconds: seconds,
		P50Ms: percentile(sorted, 50), P99Ms: percentile(sorted, 99), Notes: notes}
	if seconds > 0 {
		r.OpsPerSec = float64(ops) / seconds
	}
	return r
}

func (p *proofRun) run(w string) []result {
	if *proofs <= 0 {
		return nil
	}
	switch w {
	case "state":
		return []result{p.state()}
	case "prove_row":
		return []result{p.proveRow(true)}
	case "verify_row":
		if _, ok := p.eng.(*remote); ok {
			return []result{p.proveVerifyRowServer()}
		}
		if p.msgs == nil {
			p.proveRow(false)
		}
		return []result{p.verifyRowEmbedded()}
	}
	die("unknown proof workload %q", w)
	return nil
}

func (p *proofRun) state() result {
	lat := make([]time.Duration, 0, *proofs)
	var last *schema.ImmutableState
	bytes := 0
	t0 := time.Now()
	for i := 0; i < *proofs; i++ {
		s := time.Now()
		var st *schema.ImmutableState
		var err error
		switch e := p.eng.(type) {
		case *embedded:
			st, err = e.db.CurrentState()
			if err == nil {
				st.Db = e.db.GetName()
				err = p.signer.Sign(st)
			}
		case *remote:
			st, err = e.c.CurrentState(p.ctx)
		}
		lat = append(lat, time.Since(s))
		if err != nil {
			die("state: %v", err)
		}
		last = st
		bytes += proto.Size(st)
	}
	wall := time.Since(t0).Seconds()
	if err := last.CheckSignature(&p.keys.key.PublicKey); err != nil {
		die("state: signature check: %v", err)
	}
	notes := fmt.Sprintf("db.CurrentState() + pkg/signer ECDSA P-256 Sign of ToBytes(), as ImmuServer.CurrentState; mean %.1f bytes (proto.Size)", float64(bytes)/float64(*proofs))
	if _, ok := p.eng.(*remote); ok {
		notes = fmt.Sprintf("client CurrentState over gRPC, server --signingKey (ECDSA P-256); client has no server public key set, so no client-side signature check (last state checked untimed); mean %.1f bytes (proto.Size)", float64(bytes)/float64(*proofs))
	}
	return p.result("state", lat, wall, notes)
}

// proveRow generates the proofs. Timed per call: the VerifiableSQLGet (and,
// embedded, the signing the server adds). Untimed: proto.Marshal of each
// message (kept for verify_row), whose total is reported in the notes.
func (p *proofRun) proveRow(report bool) result {
	rng := splitmix{s: proofSeed}
	lat := make([]time.Duration, 0, *proofs)
	p.ids = make([]int, 0, *proofs)
	p.msgs = make([][]byte, 0, *proofs)
	var since uint64
	var marshal time.Duration
	bytes := 0
	t0 := time.Now()
	for i := 0; i < *proofs; i++ {
		id := int(rng.next()%uint64(p.nrows)) + 1
		req := sqlGetReq(id, since)
		s := time.Now()
		var ve *schema.VerifiableSQLEntry
		var err error
		switch e := p.eng.(type) {
		case *embedded:
			ve, err = e.db.VerifiableSQLGet(p.ctx, req)
			if err == nil {
				// as ImmuServer.VerifiableSQLGet: sign the target state
				hdr := schema.TxHeaderFromProto(ve.VerifiableTx.DualProof.TargetTxHeader)
				alh := hdr.Alh()
				ns := &schema.ImmutableState{Db: e.db.GetName(), TxId: hdr.ID, TxHash: alh[:]}
				err = p.signer.Sign(ns)
				ve.VerifiableTx.Signature = ns.Signature
			}
		case *remote:
			ve, err = e.c.GetServiceClient().VerifiableSQLGet(p.ctx, req)
		}
		lat = append(lat, time.Since(s))
		if err != nil {
			die("prove_row: id %d since %d: %v", id, since, err)
		}
		m := time.Now()
		b, err := proto.Marshal(ve)
		marshal += time.Since(m)
		if err != nil {
			die("prove_row: marshal: %v", err)
		}
		if ve.VerifiableTx.GetSignature() == nil {
			die("prove_row: unsigned proof")
		}
		p.ids = append(p.ids, id)
		p.msgs = append(p.msgs, b)
		bytes += len(b)
		since = ve.VerifiableTx.DualProof.TargetTxHeader.Id
	}
	wall := time.Since(t0).Seconds()
	p.lastTarget = since
	if !report {
		return result{}
	}
	what := "db.VerifiableSQLGet + signing of the target state (pkg/signer), as ImmuServer.VerifiableSQLGet"
	if _, ok := p.eng.(*remote); ok {
		what = "raw gRPC ServiceClient.VerifiableSQLGet (server signs the target state), no client verification"
	}
	notes := fmt.Sprintf("%s; %d pseudo-random ids of %d (splitmix64 seed %d); since = previous proof's target (first 0), last target tx %d; mean %.1f bytes (proto.Marshal, untimed, %.1f us each); seconds = sum of call latencies (wall incl. untimed marshal %.3f s)",
		what, *proofs, p.nrows, proofSeed, p.lastTarget, float64(bytes)/float64(*proofs),
		float64(marshal.Microseconds())/float64(*proofs), wall)
	return p.result("prove_row", lat, durSum(lat), notes)
}

func (p *proofRun) verifyRowEmbedded() result {
	pub := &p.keys.key.PublicKey
	dbName := p.eng.(*embedded).db.GetName()
	lat := make([]time.Duration, 0, len(p.msgs))
	trusted := &schema.ImmutableState{}
	t0 := time.Now()
	for i, b := range p.msgs {
		id := p.ids[i]
		s := time.Now()
		ve := &schema.VerifiableSQLEntry{}
		err := proto.Unmarshal(b, ve)
		var next *schema.ImmutableState
		if err == nil {
			next, err = verifySQLEntry(ve, id, p.total(id), trusted, dbName, pub)
		}
		lat = append(lat, time.Since(s))
		if err != nil {
			die("verify_row: proof %d (id %d, trusted tx %d): %v", i, id, trusted.TxId, err)
		}
		trusted = next
	}
	wall := time.Since(t0).Seconds()
	if trusted.TxId != p.lastTarget {
		die("verify_row: final state %d, want %d", trusted.TxId, p.lastTarget)
	}
	return p.result("verify_row", lat, wall,
		"proto.Unmarshal + client VerifyRow's checks with immudb functions (EncodeRawValueAsKey/MapKey, row decode and compare, store.VerifyInclusion, store.VerifyDualProof from the previous state (first: none), ImmutableState.CheckSignature, ECDSA P-256); Go crypto/sha256")
}

// verifySQLEntry follows client.VerifyRow (pkg/client/sql.go at the pinned
// commit) step by step, against a trusted state held here instead of the
// client's state service. The linear advance proof is already in the message
// (the store adds it), so no FillMissingLinearAdvanceProof round trip.
func verifySQLEntry(ve *schema.VerifiableSQLEntry, id int, total float64, state *schema.ImmutableState, dbName string, pub *ecdsa.PublicKey) (*schema.ImmutableState, error) {
	if ve.SqlEntry == nil || ve.VerifiableTx == nil || ve.VerifiableTx.Tx == nil || ve.VerifiableTx.DualProof == nil || ve.InclusionProof == nil {
		return nil, errors.New("incomplete message")
	}
	pkVals := pkValue(id)
	if len(ve.PKIDs) < len(pkVals) {
		return nil, errors.New("PKIDs")
	}
	entrySpecDigest, err := store.EntrySpecDigestFor(int(ve.VerifiableTx.Tx.Header.Version))
	if err != nil {
		return nil, err
	}
	inclusionProof := schema.InclusionProofFromProto(ve.InclusionProof)
	dualProof := schema.DualProofFromProto(ve.VerifiableTx.DualProof)

	var valbuf []byte
	for i, pkVal := range pkVals {
		pkID := ve.PKIDs[i]
		pkType, ok := ve.ColTypesById[pkID]
		if !ok {
			return nil, sql.ErrCorruptedData
		}
		pkLen, ok := ve.ColLenById[pkID]
		if !ok {
			return nil, sql.ErrCorruptedData
		}
		enc, _, err := sql.EncodeRawValueAsKey(schema.RawValue(pkVal), pkType, int(pkLen))
		if err != nil {
			return nil, err
		}
		valbuf = append(valbuf, enc...)
	}
	pkKey := sql.MapKey([]byte{immuclient.SQLPrefix}, sql.RowPrefix, sql.EncodeID(ve.DatabaseId),
		sql.EncodeID(ve.TableId), sql.EncodeID(sql.PKIndexID), valbuf)

	decoded, err := decodeRowValues(ve.SqlEntry.Value, ve.ColTypesById, ve.MaxColId)
	if err != nil {
		return nil, err
	}
	want := []struct {
		col string
		val *schema.SQLValue
	}{
		{"(orders.id)", &schema.SQLValue{Value: &schema.SQLValue_N{N: int64(id)}}},
		{"(orders.customer)", &schema.SQLValue{Value: &schema.SQLValue_S{S: fmt.Sprintf("customer-%d", id)}}},
		{"(orders.total)", &schema.SQLValue{Value: &schema.SQLValue_F{F: total}}},
	}
	for _, c := range want {
		colID, ok := ve.ColIdsByName[c.col]
		if !ok {
			return nil, sql.ErrColumnDoesNotExist
		}
		got, ok := decoded[colID]
		if !ok || got == nil || got.Value == nil {
			return nil, sql.ErrCorruptedData
		}
		eq, err := c.val.Value.(schema.SqlValue).Equal(got.Value.(schema.SqlValue))
		if err != nil {
			return nil, err
		}
		if !eq {
			return nil, fmt.Errorf("row mismatch in %s", c.col)
		}
	}

	e := &store.EntrySpec{Key: pkKey, Value: ve.SqlEntry.Value}
	vTx := ve.SqlEntry.Tx
	var eh [sha256.Size]byte
	var sourceID, targetID uint64
	var sourceAlh, targetAlh [sha256.Size]byte
	if state.TxId <= vTx {
		eh = schema.DigestFromProto(ve.VerifiableTx.DualProof.TargetTxHeader.EH)
		sourceID, sourceAlh = state.TxId, schema.DigestFromProto(state.TxHash)
		targetID, targetAlh = vTx, dualProof.TargetTxHeader.Alh()
	} else {
		eh = schema.DigestFromProto(ve.VerifiableTx.DualProof.SourceTxHeader.EH)
		sourceID, sourceAlh = vTx, dualProof.SourceTxHeader.Alh()
		targetID, targetAlh = state.TxId, schema.DigestFromProto(state.TxHash)
	}
	if !store.VerifyInclusion(inclusionProof, entrySpecDigest(e), eh) {
		return nil, errors.New("inclusion proof does not verify")
	}
	if state.TxId > 0 {
		if !store.VerifyDualProof(dualProof, sourceID, targetID, sourceAlh, targetAlh) {
			return nil, errors.New("dual proof does not verify")
		}
	}
	ns := &schema.ImmutableState{Db: dbName, TxId: targetID, TxHash: targetAlh[:], Signature: ve.VerifiableTx.Signature}
	if err := ns.CheckSignature(pub); err != nil {
		return nil, err
	}
	return ns, nil
}

// decodeRowValues decodes an encoded SQL row the way the client's decodeRow
// does: count(4) then (colID(4) value)*, skipping dropped columns.
func decodeRowValues(b []byte, colTypes map[uint32]sql.SQLValueType, maxColID uint32) (map[uint32]*schema.SQLValue, error) {
	if len(b) < sql.EncLenLen {
		return nil, sql.ErrCorruptedData
	}
	n := binary.BigEndian.Uint32(b)
	off := sql.EncLenLen
	out := make(map[uint32]*schema.SQLValue, n)
	for i := 0; i < int(n); i++ {
		if len(b) < off+sql.EncIDLen {
			return nil, sql.ErrCorruptedData
		}
		colID := binary.BigEndian.Uint32(b[off:])
		off += sql.EncIDLen
		colType, ok := colTypes[colID]
		if !ok {
			if colID > maxColID {
				return nil, sql.ErrCorruptedData
			}
			vlen, voff, err := sql.DecodeValueLength(b[off:])
			if err != nil {
				return nil, err
			}
			off += vlen + voff
			continue
		}
		v, k, err := sql.DecodeValue(b[off:], colType)
		if err != nil {
			return nil, err
		}
		out[colID] = schema.TypedValueToRowValue(v)
		off += k
	}
	return out, nil
}

// proveVerifyRowServer: client.VerifyRow end to end on a second session whose
// client has the server's public key (signature checked) and a fresh state
// dir. The first call has no local state, so the client fetches (and checks)
// CurrentState first: every proof is then from the latest state, and the
// dual proof links the entry's tx to it.
func (p *proofRun) proveVerifyRowServer() result {
	dir := filepath.Join(p.clientDir, "verify")
	_ = os.RemoveAll(dir)
	p.verifyCli = newClient(p.ctx, "bench", dir, p.keys.pubPath)
	rng := splitmix{s: proofSeed}
	lat := make([]time.Duration, 0, *proofs)
	t0 := time.Now()
	for i := 0; i < *proofs; i++ {
		id := int(rng.next()%uint64(p.nrows)) + 1
		row := &schema.Row{
			Columns: []string{"(orders.id)", "(orders.customer)", "(orders.total)"},
			Values: []*schema.SQLValue{
				{Value: &schema.SQLValue_N{N: int64(id)}},
				{Value: &schema.SQLValue_S{S: fmt.Sprintf("customer-%d", id)}},
				{Value: &schema.SQLValue_F{F: p.total(id)}},
			},
		}
		s := time.Now()
		err := p.verifyCli.VerifyRow(p.ctx, row, "orders", pkValue(id))
		lat = append(lat, time.Since(s))
		if err != nil {
			die("prove_verify_row: id %d: %v", id, err)
		}
	}
	wall := time.Since(t0).Seconds()
	return p.result("prove_verify_row", lat, wall,
		"client.VerifyRow end to end (client with WithServerSigningPubKey, fresh state dir): local state (file cache, lock per call), gRPC VerifiableSQLGet with ProveSinceTx = local state, row compare, inclusion, dual proof, signature check, state saved to the file cache; the first call also fetches CurrentState; same id sequence as prove_row")
}
