// SPDX-License-Identifier: AGPL-3.0-only
//
// Phase 3 (transport) benchmark: immu-ship against immudb's own replication,
// on 127.0.0.1 with the pinned immudb server (build/bin/immudb), single
// client. Prints one JSON object per (engine, workload) to stdout, in the
// shape of bench/immudb and bench/sqlite; logs go to stderr.
//
// Benchmark code only: imports immudb (BUSL-1.1) as a Go module for its
// client and immu-sqlite/ship for the cgo SQLite binding; never shipped.
//
// Workload (the same logical transactions everywhere, -n 2000 by default):
// 75% single-row INSERTs, 20% single-row UPDATEs (total = total + 1 by key,
// of an already inserted row), 5% transactions of 20 INSERTed rows, in a
// fixed shuffled order (seed 1). With -n 2000: 1,500 + 400 + 100 = 2,000
// transactions, 3,900 rows written.
//
// Workloads (-workloads, run in this order):
//
//	ship_catchup        an immu-sqlite file (per -modes journal mode) holding
//	                    the N transactions, written with synchronous=FULL and
//	                    fullfsync before immu-ship starts; time from starting
//	                    build/bin/immu-ship until the replica's CurrentState
//	                    equals immu_head() (tx id and Alh). p50/p99: replica
//	                    state advances seen by a CurrentState poller (every
//	                    1 ms), gap / txs advanced, per transaction.
//	replicate_tx_direct the same exported transactions sent by this driver
//	                    with one replicateTx call each (immudb Go client,
//	                    sequential, skip-integrity-check=false), once with
//	                    wait-for-indexing=true (what immu-ship sends) and once
//	                    with false (immudb's replicator default); p50/p99 is
//	                    the latency of one call. Isolates the call from the
//	                    shipper's polling, reading and process start.
//	immudb_replication  a primary immudb server with database "bench" holding
//	                    the same transactions (same SQL, literal values as in
//	                    bench/immudb), then on a second server a database
//	                    created with replica=true and no primary, then
//	                    UpdateDatabaseV2 with primaryDatabase/Host/Port/
//	                    Username/Password: the clock starts at that call and
//	                    stops when the replica's CurrentState equals the
//	                    primary's. All other replication settings are immudb's
//	                    defaults at the pinned commit (async, prefetch buffer
//	                    100, commit concurrency 10, skipIntegrityCheck false,
//	                    waitForIndexing false, allowTxDiscarding false).
//	ship_follow         per -modes and -rates: a writer commits the same mix
//	                    at a fixed rate (open-loop schedule) for -follow,
//	                    once without a shipper and once with immu-ship
//	                    following (CLI defaults: --window 10, --poll 10ms,
//	                    --batch 256, --record-every 10s). Reports ship_follow_lag (commit
//	                    returned -> replica CurrentState reaches that tx, by
//	                    the 1 ms poller) and ship_follow_commit (the writer's
//	                    BEGIN..COMMIT latency, with and without the shipper).
//
// Servers: 127.0.0.1 only, ports -port .. -port+3 (default 3330-3333):
// +0 immu-ship replica, +1 immudb primary, +2 immudb replica, +3 direct
// replicateTx. Each server is started fresh with its data under -data and
// stopped after its workload. immudb runs with its defaults (synced, group
// commit), no signing key.
package main

import (
	"context"
	"encoding/binary"
	"encoding/json"
	"flag"
	"fmt"
	"io/fs"
	"math"
	"math/rand"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"github.com/codenotary/immudb/pkg/api/schema"
	immuclient "github.com/codenotary/immudb/pkg/client"
	"google.golang.org/grpc/metadata"

	"immu-sqlite/ship/ledger"
	"immu-sqlite/ship/wire"
)

var (
	dataRoot  = flag.String("data", "build/bench-p3", "root for all data; wiped and recreated")
	immudbBin = flag.String("immudb", "build/bin/immudb", "immudb server binary (pinned commit)")
	shipBin   = flag.String("ship", "build/bin/immu-ship", "immu-ship binary")
	basePort  = flag.Int("port", 3330, "first of four loopback ports")
	nTx       = flag.Int("n", 2000, "transactions in the catch-up workload")
	modes     = flag.String("modes", "wal,delete", "SQLite journal modes for the immu-ship workloads")
	rates     = flag.String("rates", "20,40", "writer rates (tx/s) for ship_follow")
	followDur = flag.Duration("follow", 30*time.Second, "writer duration per ship_follow run")
	workloads = flag.String("workloads", "ship_catchup,replicate_tx_direct,immudb_replication,ship_follow", "comma-separated, run in this order")
	pollEvery = flag.Duration("poll-every", time.Millisecond, "sleep between CurrentState polls of the measuring poller")
)

const (
	user, pass = "immudb", "immudb"
	batchRows  = 20
)

func logf(format string, a ...any) { fmt.Fprintf(os.Stderr, "bench-replication: "+format+"\n", a...) }

var servers []*server

func die(format string, a ...any) {
	logf("FATAL: "+format, a...)
	for _, s := range servers {
		s.stop()
	}
	os.Exit(1)
}

// ---- results ----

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

func emit(r result) {
	if r.Seconds > 0 {
		r.OpsPerSec = float64(r.Ops) / r.Seconds
		r.TxsPerSec = float64(r.Txs) / r.Seconds
	}
	b, _ := json.Marshal(r)
	fmt.Println(string(b))
	logf("%s %s: ops %d txs %d in %.3fs, p50 %.3f ms p99 %.3f ms", r.Engine, r.Workload, r.Ops, r.Txs, r.Seconds, r.P50Ms, r.P99Ms)
}

func percentile(v []float64, p float64) float64 {
	if len(v) == 0 {
		return 0
	}
	s := append([]float64(nil), v...)
	sort.Float64s(s)
	k := int(math.Ceil(p/100*float64(len(s)))) - 1
	if k < 0 {
		k = 0
	}
	return s[k]
}

func ms(d time.Duration) float64 { return float64(d.Nanoseconds()) / 1e6 }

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

// ---- workload ----

const (
	opInsert = iota
	opUpdate
	opBatch
)

type op struct {
	kind int
	ids  []int // inserted ids, or the one updated id
}

func (o op) rows() int { return len(o.ids) }

// genOps builds n transactions: 75% single inserts, 20% updates, 5% 20-row
// batches, shuffled with a fixed seed; ids continue from *next.
func genOps(n int, r *rand.Rand, next *int, inserted *[]int) []op {
	singles, updates := n*3/4, n/5
	kinds := make([]int, 0, n)
	for i := 0; i < n; i++ {
		switch {
		case i < singles:
			kinds = append(kinds, opInsert)
		case i < singles+updates:
			kinds = append(kinds, opUpdate)
		default:
			kinds = append(kinds, opBatch)
		}
	}
	r.Shuffle(len(kinds), func(i, j int) { kinds[i], kinds[j] = kinds[j], kinds[i] })
	ops := make([]op, 0, n)
	for _, k := range kinds {
		if k == opUpdate && len(*inserted) == 0 {
			k = opInsert // only at the very start; keeps updates on existing rows
		}
		var o op
		switch k {
		case opInsert:
			*next++
			o = op{opInsert, []int{*next}}
		case opBatch:
			ids := make([]int, batchRows)
			for j := range ids {
				*next++
				ids[j] = *next
			}
			o = op{opBatch, ids}
		case opUpdate:
			o = op{opUpdate, []int{(*inserted)[r.Intn(len(*inserted))]}}
		}
		if k != opUpdate {
			*inserted = append(*inserted, o.ids...)
		}
		ops = append(ops, o)
	}
	return ops
}

func countRows(ops []op) int {
	n := 0
	for _, o := range ops {
		n += o.rows()
	}
	return n
}

func flt(v float64) string { return strconv.FormatFloat(v, 'f', 1, 64) }

// ---- SQLite side ----

type sqliteFile struct {
	path string
	mode string
	db   *ledger.DB
}

// newFile creates an immu-sqlite file the way an application does: journal
// mode, synchronous=FULL (ledger.Open), fullfsync, table, immu_init,
// immu_enable.
func newFile(path, mode, dbName string) *sqliteFile {
	for _, s := range []string{"", "-wal", "-shm", "-journal", ".immu-ship.lock"} {
		os.Remove(path + s)
	}
	db, err := ledger.Open(path, true)
	if err != nil {
		die("open %s: %v", path, err)
	}
	f := &sqliteFile{path: path, mode: mode, db: db}
	f.must("PRAGMA journal_mode = " + mode)
	f.must("PRAGMA fullfsync = 1; PRAGMA checkpoint_fullfsync = 1")
	f.must("CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT")
	f.must("SELECT immu_init('" + dbName + "')")
	f.must("SELECT immu_enable('orders')")
	return f
}

func (f *sqliteFile) must(q string, args ...any) {
	if err := f.db.Exec(q, args...); err != nil {
		die("%s: %v", q, err)
	}
}

// apply commits one transaction and returns its BEGIN..COMMIT latency.
func (f *sqliteFile) apply(o op) time.Duration {
	t0 := time.Now()
	switch o.kind {
	case opInsert:
		id := o.ids[0]
		f.must("INSERT INTO orders (id, customer, total) VALUES (?1, ?2, ?3)", id, fmt.Sprintf("customer-%d", id), float64(id)*1.5)
	case opUpdate:
		f.must("UPDATE orders SET total = total + 1 WHERE id = ?1", o.ids[0])
	case opBatch:
		f.must("BEGIN IMMEDIATE")
		for _, id := range o.ids {
			f.must("INSERT INTO orders (id, customer, total) VALUES (?1, ?2, ?3)", id, fmt.Sprintf("customer-%d", id), float64(id)*1.5)
		}
		f.must("COMMIT")
	}
	return time.Since(t0)
}

func (f *sqliteFile) head() (uint64, []byte) {
	r, err := f.db.Row("SELECT immu_head()")
	if err != nil {
		die("immu_head: %v", err)
	}
	b := r[0].([]byte)
	return binary.BigEndian.Uint64(b), append([]byte(nil), b[8:]...)
}

func (f *sqliteFile) size() int64 {
	var n int64
	for _, s := range []string{"", "-wal", "-journal"} {
		if st, err := os.Stat(f.path + s); err == nil {
			n += st.Size()
		}
	}
	return n
}

// ---- servers ----

type server struct {
	cmd  *exec.Cmd
	port int
	dir  string
}

func startServer(port int, dir string) *server {
	os.RemoveAll(dir)
	if err := os.MkdirAll(filepath.Join(dir, "data"), 0o755); err != nil {
		die("%v", err)
	}
	lf, err := os.Create(filepath.Join(dir, "immudb.log"))
	if err != nil {
		die("%v", err)
	}
	s := &server{port: port, dir: dir}
	s.cmd = exec.Command(*immudbBin, "--dir", filepath.Join(dir, "data"), "--address", "127.0.0.1",
		"--port", strconv.Itoa(port), "--pgsql-server=false", "--web-server=false", "--metrics-server=false")
	s.cmd.Stdout, s.cmd.Stderr = lf, lf
	if err := s.cmd.Start(); err != nil {
		die("start immudb: %v", err)
	}
	servers = append(servers, s)
	for i := 0; i < 200; i++ {
		if c, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", port), 200*time.Millisecond); err == nil {
			c.Close()
			logf("immudb pid %d on 127.0.0.1:%d, data %s", s.cmd.Process.Pid, port, dir)
			return s
		}
		time.Sleep(100 * time.Millisecond)
	}
	die("immudb on port %d did not start (log %s/immudb.log)", port, dir)
	return nil
}

func (s *server) stop() {
	if s.cmd == nil || s.cmd.Process == nil {
		return
	}
	s.cmd.Process.Signal(syscall.SIGTERM)
	done := make(chan struct{})
	go func() { s.cmd.Wait(); close(done) }()
	select {
	case <-done:
	case <-time.After(20 * time.Second):
		s.cmd.Process.Kill()
		<-done
	}
	s.cmd = nil
}

func (s *server) dbDir(db string) string { return filepath.Join(s.dir, "data", db) }

func (s *server) client(ctx context.Context, db, name string) immuclient.ImmuClient {
	sd := filepath.Join(s.dir, "client-"+name)
	os.MkdirAll(sd, 0o755)
	c := immuclient.NewClient().WithOptions(immuclient.DefaultOptions().WithAddress("127.0.0.1").
		WithPort(s.port).WithDir(sd))
	if err := c.OpenSession(ctx, []byte(user), []byte(pass), db); err != nil {
		die("open session %s on %d: %v", db, s.port, err)
	}
	return c
}

// createReplica makes an empty replica database without a primary (what
// immu-ship needs).
func (s *server) createReplica(ctx context.Context, db string) {
	admin := s.client(ctx, "defaultdb", "admin")
	defer admin.CloseSession(ctx)
	if _, err := admin.CreateDatabaseV2(ctx, db, &schema.DatabaseNullableSettings{
		ReplicationSettings: &schema.ReplicationNullableSettings{Replica: &schema.NullableBool{Value: true}},
	}); err != nil {
		die("CreateDatabaseV2 %s: %v", db, err)
	}
}

// ---- poller: records when the replica's state advances ----

type point struct {
	at time.Time
	tx uint64
}

type poller struct {
	c      immuclient.ImmuClient
	last   atomic.Uint64
	mu     sync.Mutex
	hash   []byte
	points []point
	stop   chan struct{}
	done   chan struct{}
	errs   int
}

func startPoller(ctx context.Context, c immuclient.ImmuClient) *poller {
	p := &poller{c: c, stop: make(chan struct{}), done: make(chan struct{})}
	if st, err := c.CurrentState(ctx); err == nil {
		p.last.Store(st.TxId)
		p.hash = st.TxHash
		p.points = append(p.points, point{time.Now(), st.TxId})
	}
	go func() {
		defer close(p.done)
		for {
			select {
			case <-p.stop:
				return
			default:
			}
			st, err := c.CurrentState(ctx)
			now := time.Now()
			if err != nil {
				p.errs++
			} else if st.TxId > p.last.Load() {
				p.mu.Lock()
				p.points = append(p.points, point{now, st.TxId})
				p.hash = st.TxHash
				p.mu.Unlock()
				p.last.Store(st.TxId)
			}
			time.Sleep(*pollEvery)
		}
	}()
	return p
}

func (p *poller) halt() { close(p.stop); <-p.done }

// waitFor blocks until the replica reaches tx (or timeout) and returns the
// time the poller first saw it and the hash it saw then.
func (p *poller) waitFor(tx uint64, timeout time.Duration) (time.Time, []byte) {
	deadline := time.Now().Add(timeout)
	for p.last.Load() < tx {
		if time.Now().After(deadline) {
			die("replica did not reach tx %d within %s (at %d)", tx, timeout, p.last.Load())
		}
		time.Sleep(time.Millisecond)
	}
	p.mu.Lock()
	defer p.mu.Unlock()
	for _, pt := range p.points {
		if pt.tx >= tx {
			if pt.tx != tx {
				die("replica jumped past tx %d to %d", tx, pt.tx)
			}
			return pt.at, append([]byte(nil), p.hash...)
		}
	}
	die("poller lost tx %d", tx)
	return time.Time{}, nil
}

// seen maps each tx in (from, to] to the time the poller first saw it.
func (p *poller) seen(from, to uint64) map[uint64]time.Time {
	p.mu.Lock()
	defer p.mu.Unlock()
	m := make(map[uint64]time.Time)
	prev := from
	for _, pt := range p.points {
		if pt.tx <= prev {
			continue
		}
		for t := prev + 1; t <= pt.tx && t <= to; t++ {
			m[t] = pt.at
		}
		prev = pt.tx
	}
	return m
}

// perTx: for every state advance after start, (gap since the previous
// advance or start) / txs advanced, assigned to each of those txs; and the
// mean number of txs per advance.
func (p *poller) perTx(from uint64, start time.Time) ([]float64, float64) {
	p.mu.Lock()
	defer p.mu.Unlock()
	var v []float64
	prevT, prevTx, advances := start, from, 0
	for _, pt := range p.points {
		if pt.tx <= prevTx || pt.at.Before(start) {
			continue
		}
		n := pt.tx - prevTx
		per := ms(pt.at.Sub(prevT)) / float64(n)
		for i := uint64(0); i < n; i++ {
			v = append(v, per)
		}
		prevT, prevTx = pt.at, pt.tx
		advances++
	}
	if advances == 0 {
		return v, 0
	}
	return v, float64(len(v)) / float64(advances)
}

// ---- immu-ship process ----

type shipProc struct {
	cmd  *exec.Cmd
	log  string
	done chan struct{}
}

func startShip(dbPath string, port int, db, log string) *shipProc {
	p := &shipProc{log: log, done: make(chan struct{})}
	lf, err := os.Create(log)
	if err != nil {
		die("%v", err)
	}
	// immu-ship CLI defaults: --window 10 --poll 10ms --batch 256 --record-every 10s.
	p.cmd = exec.Command(*shipBin, "--db", dbPath, "--to", fmt.Sprintf("immudb://%s@127.0.0.1:%d/%s", user, port, db))
	p.cmd.Env = append(os.Environ(), "IMMU_SHIP_PASSWORD="+pass)
	p.cmd.Stdout, p.cmd.Stderr = lf, lf
	if err := p.cmd.Start(); err != nil {
		die("start immu-ship: %v", err)
	}
	go func() { p.cmd.Wait(); lf.Close(); close(p.done) }()
	return p
}

func (p *shipProc) stop() string {
	p.cmd.Process.Signal(syscall.SIGTERM)
	select {
	case <-p.done:
	case <-time.After(20 * time.Second):
		p.cmd.Process.Kill()
		<-p.done
		logf("immu-ship did not stop on SIGTERM")
	}
	b, _ := os.ReadFile(p.log)
	s := string(b)
	if strings.Contains(s, "FREEZE") || strings.Contains(s, "error:") {
		logf("immu-ship log %s has errors:\n%s", p.log, s)
	}
	return s
}

func (p *shipProc) exitedEarly() bool {
	select {
	case <-p.done:
		return true
	default:
		return false
	}
}

// ---- workloads ----

func catchupOps() ([]op, int) {
	r := rand.New(rand.NewSource(1))
	next, inserted := 0, []int{}
	ops := genOps(*nTx, r, &next, &inserted)
	return ops, countRows(ops)
}

func mixNote(ops []op) string {
	var a, b, c int
	for _, o := range ops {
		switch o.kind {
		case opInsert:
			a++
		case opUpdate:
			b++
		case opBatch:
			c++
		}
	}
	return fmt.Sprintf("%d single-row INSERTs, %d UPDATEs, %d INSERTs of %d rows, shuffled (seed 1)", a, b, c, batchRows)
}

func runShipCatchup(ctx context.Context, mode string) {
	ops, rows := catchupOps()
	dir := filepath.Join(*dataRoot, "ship-catchup-"+mode)
	os.MkdirAll(dir, 0o755)
	f := newFile(filepath.Join(dir, "app.sqlite"), mode, "bench")
	t0 := time.Now()
	for _, o := range ops {
		f.apply(o)
	}
	logf("immu-sqlite %s: wrote %d transactions in %.1fs", mode, len(ops), time.Since(t0).Seconds())
	F, alhF := f.head()
	f.db.Close()

	srv := startServer(*basePort, filepath.Join(*dataRoot, "srv-ship-"+mode))
	defer srv.stop()
	srv.createReplica(ctx, "bench")
	pc := srv.client(ctx, "bench", "poll")
	defer pc.CloseSession(ctx)
	p := startPoller(ctx, pc)
	start := time.Now()
	sh := startShip(f.path, srv.port, "bench", filepath.Join(dir, "immu-ship.log"))
	seenAt, h := p.waitFor(F, 10*time.Minute)
	if string(h) != string(alhF) {
		die("replica Alh at tx %d %x != file %x", F, h, alhF)
	}
	secs := seenAt.Sub(start).Seconds()
	p.halt()
	per, meanAdv := p.perTx(0, start)
	sh.stop()
	emit(result{
		Engine: "immu-ship-" + mode, Workload: "ship_catchup", Ops: rows, Txs: int(F), Seconds: secs,
		P50Ms: percentile(per, 50), P99Ms: percentile(per, 99), BytesOnDisk: dirSize(srv.dbDir("bench")),
		Notes: fmt.Sprintf("%s; file head tx %d (incl. immu_init/immu_enable), journal_mode=%s, synchronous=FULL, fullfsync=1, "+
			"written before immu-ship starts; clock from process start (incl. connect, settings check) to replica CurrentState = immu_head(); "+
			"immu-ship CLI defaults (window 10, poll 10ms, batch 256, record-every 10s), up to 10 concurrent replicateTx with wait-for-indexing=true; "+
			"p50/p99 = per-tx time from a 1 ms CurrentState poller (gap/txs advanced, mean %.2f txs per advance); "+
			"bytes = replica database dir", mixNote(ops), F, mode, meanAdv),
	})
	if *workloadSet["replicate_tx_direct"] {
		runDirect(ctx, f.path, mode)
	}
}

var workloadSet = map[string]*bool{}

// runDirect sends the file's exports with one replicateTx call each.
func runDirect(ctx context.Context, path, mode string) {
	db, err := ledger.Open(path, false)
	if err != nil {
		die("%v", err)
	}
	r, err := db.Row("SELECT immu_head()")
	if err != nil {
		die("%v", err)
	}
	F := binary.BigEndian.Uint64(r[0].([]byte))
	exports := make([][]byte, 0, F)
	if err := db.Exec("BEGIN"); err != nil {
		die("%v", err)
	}
	for t := uint64(1); t <= F; t++ {
		row, err := db.Row("SELECT immu_export_tx(?1)", t)
		if err != nil {
			die("immu_export_tx(%d): %v", t, err)
		}
		exports = append(exports, row[0].([]byte))
	}
	db.Exec("COMMIT")
	db.Close()
	var bytes int
	for _, e := range exports {
		bytes += len(e)
	}

	srv := startServer(*basePort+3, filepath.Join(*dataRoot, "srv-direct-"+mode))
	defer srv.stop()
	for _, wfi := range []bool{true, false} {
		name := fmt.Sprintf("direct_wfi_%v", wfi)
		srv.createReplica(ctx, name)
		c := srv.client(ctx, name, name)
		lat := make([]float64, 0, len(exports))
		start := time.Now()
		for i, ex := range exports {
			t0 := time.Now()
			mctx := metadata.AppendToOutgoingContext(ctx, "skip-integrity-check", "false", "wait-for-indexing", strconv.FormatBool(wfi))
			st, err := c.ReplicateTx(mctx)
			if err != nil {
				die("replicateTx %d: %v", i+1, err)
			}
			for _, part := range wire.Frame(ex, wire.ChunkSize) {
				if err := st.Send(&schema.Chunk{Content: part}); err != nil {
					break
				}
			}
			hdr, err := st.CloseAndRecv()
			if err != nil {
				die("replicateTx %d: %v", i+1, err)
			}
			if hdr.Id != uint64(i+1) {
				die("replicateTx %d committed tx %d", i+1, hdr.Id)
			}
			lat = append(lat, ms(time.Since(t0)))
		}
		secs := time.Since(start).Seconds()
		c.CloseSession(ctx)
		emit(result{
			Engine: fmt.Sprintf("replicateTx-%s wait-for-indexing=%v", mode, wfi), Workload: "replicate_tx_direct",
			Ops: len(exports), Txs: len(exports), Seconds: secs, P50Ms: percentile(lat, 50), P99Ms: percentile(lat, 99),
			BytesOnDisk: dirSize(srv.dbDir(name)),
			Notes: fmt.Sprintf("the %s file's %d exports (%d bytes, read before timing) sent by the driver, one sequential replicateTx call each "+
				"(immudb Go client, 64 KiB chunks, skip-integrity-check=false, wait-for-indexing=%v); ops = txs; latency per call", mode, len(exports), bytes, wfi),
		})
	}
}

func immudbSQL(o op) string {
	switch o.kind {
	case opInsert:
		id := o.ids[0]
		return fmt.Sprintf("INSERT INTO orders (id, customer, total) VALUES (%d, 'customer-%d', %s)", id, id, flt(float64(id)*1.5))
	case opUpdate:
		return fmt.Sprintf("UPDATE orders SET total = total + 1.0 WHERE id = %d", o.ids[0])
	}
	var sb strings.Builder
	sb.WriteString("INSERT INTO orders (id, customer, total) VALUES ")
	for j, id := range o.ids {
		if j > 0 {
			sb.WriteString(", ")
		}
		fmt.Fprintf(&sb, "(%d, 'customer-%d', %s)", id, id, flt(float64(id)*1.5))
	}
	return sb.String()
}

func runImmudbReplication(ctx context.Context) {
	ops, rows := catchupOps()
	prim := startServer(*basePort+1, filepath.Join(*dataRoot, "srv-primary"))
	defer prim.stop()
	admin := prim.client(ctx, "defaultdb", "admin")
	if _, err := admin.CreateDatabaseV2(ctx, "bench", &schema.DatabaseNullableSettings{}); err != nil {
		die("CreateDatabaseV2 primary bench: %v", err)
	}
	admin.CloseSession(ctx)
	c := prim.client(ctx, "bench", "writer")
	if _, err := c.SQLExec(ctx, "CREATE TABLE orders (id INTEGER, customer VARCHAR[64], total FLOAT, PRIMARY KEY id)", nil); err != nil {
		die("create table: %v", err)
	}
	t0 := time.Now()
	for _, o := range ops {
		if _, err := c.SQLExec(ctx, immudbSQL(o), nil); err != nil {
			die("primary SQLExec: %v", err)
		}
	}
	logf("immudb primary: wrote %d transactions in %.1fs", len(ops), time.Since(t0).Seconds())
	pst, err := c.CurrentState(ctx)
	if err != nil {
		die("primary CurrentState: %v", err)
	}
	c.CloseSession(ctx)

	rep := startServer(*basePort+2, filepath.Join(*dataRoot, "srv-replica"))
	defer rep.stop()
	rep.createReplica(ctx, "bench")
	pc := rep.client(ctx, "bench", "poll")
	defer pc.CloseSession(ctx)
	p := startPoller(ctx, pc)
	radmin := rep.client(ctx, "defaultdb", "admin")
	start := time.Now()
	if _, err := radmin.UpdateDatabaseV2(ctx, "bench", &schema.DatabaseNullableSettings{
		ReplicationSettings: &schema.ReplicationNullableSettings{
			Replica:         &schema.NullableBool{Value: true},
			PrimaryDatabase: &schema.NullableString{Value: "bench"},
			PrimaryHost:     &schema.NullableString{Value: "127.0.0.1"},
			PrimaryPort:     &schema.NullableUint32{Value: uint32(prim.port)},
			PrimaryUsername: &schema.NullableString{Value: user},
			PrimaryPassword: &schema.NullableString{Value: pass},
		},
	}); err != nil {
		die("UpdateDatabaseV2 replica: %v", err)
	}
	seenAt, h := p.waitFor(pst.TxId, 10*time.Minute)
	if string(h) != string(pst.TxHash) {
		die("replica hash at tx %d %x != primary %x", pst.TxId, h, pst.TxHash)
	}
	secs := seenAt.Sub(start).Seconds()
	p.halt()
	per, meanAdv := p.perTx(0, start)
	settings := "?"
	if s, err := pc.GetDatabaseSettingsV2(ctx); err == nil && s.Settings != nil && s.Settings.ReplicationSettings != nil {
		rs := s.Settings.ReplicationSettings
		settings = fmt.Sprintf("replica=%v syncReplication=%v prefetchTxBufferSize=%d replicationCommitConcurrency=%d skipIntegrityCheck=%v waitForIndexing=%v allowTxDiscarding=%v",
			rs.GetReplica().GetValue(), rs.GetSyncReplication().GetValue(), rs.GetPrefetchTxBufferSize().GetValue(),
			rs.GetReplicationCommitConcurrency().GetValue(), rs.GetSkipIntegrityCheck().GetValue(),
			rs.GetWaitForIndexing().GetValue(), rs.GetAllowTxDiscarding().GetValue())
	}
	radmin.CloseSession(ctx)
	emit(result{
		Engine: "immudb-replication", Workload: "immudb_replication", Ops: rows, Txs: int(pst.TxId), Seconds: secs,
		P50Ms: percentile(per, 50), P99Ms: percentile(per, 99), BytesOnDisk: dirSize(rep.dbDir("bench")),
		Notes: fmt.Sprintf("%s via SQLExec on the primary (literal SQL, 20-row batches as one multi-row INSERT); primary head tx %d (incl. CREATE TABLE); "+
			"replica db created with replica=true then UpdateDatabaseV2 with primary host/port/db/user/password, clock from that call to replica CurrentState = primary's; "+
			"replica settings read back: %s; p50/p99 = per-tx time from a 1 ms CurrentState poller (gap/txs advanced, mean %.2f txs per advance); "+
			"bytes = replica database dir", mixNote(ops), pst.TxId, settings, meanAdv),
	})
}

func runFollow(ctx context.Context, mode string, rate int) {
	dir := filepath.Join(*dataRoot, fmt.Sprintf("follow-%s-%d", mode, rate))
	os.MkdirAll(dir, 0o755)
	n := int(followDur.Seconds() * float64(rate))
	r := rand.New(rand.NewSource(2))
	next, inserted := 0, []int{}
	warm := genOps(50, r, &next, &inserted)
	ops := genOps(n, r, &next, &inserted)
	interval := time.Second / time.Duration(rate)

	// writer runs the open-loop schedule and returns commit latencies and
	// the time each commit returned.
	writer := func(f *sqliteFile) ([]float64, []time.Time, time.Duration) {
		lat := make([]float64, 0, n)
		done := make([]time.Time, 0, n)
		start := time.Now()
		for i, o := range ops {
			if d := time.Until(start.Add(time.Duration(i) * interval)); d > 0 {
				time.Sleep(d)
			}
			lat = append(lat, ms(f.apply(o)))
			done = append(done, time.Now())
		}
		return lat, done, time.Since(start)
	}

	// Without a shipper.
	f := newFile(filepath.Join(dir, "noship.sqlite"), mode, "bench")
	for _, o := range warm {
		f.apply(o)
	}
	lat0, _, el0 := writer(f)
	f.db.Close()
	engBase := fmt.Sprintf("immu-sqlite-%s @%dtx/s", mode, rate)
	emit(result{
		Engine: engBase, Workload: "ship_follow_commit", Ops: countRows(ops), Txs: len(ops), Seconds: el0.Seconds(),
		P50Ms: percentile(lat0, 50), P99Ms: percentile(lat0, 99), BytesOnDisk: f.size(),
		Notes: fmt.Sprintf("writer alone, no shipper; %d tx/s open-loop for %s, same mix; journal_mode=%s synchronous=FULL fullfsync=1; latency BEGIN..COMMIT", rate, *followDur, mode),
	})

	// With immu-ship following.
	srv := startServer(*basePort, filepath.Join(*dataRoot, fmt.Sprintf("srv-follow-%s-%d", mode, rate)))
	defer srv.stop()
	srv.createReplica(ctx, "bench")
	f = newFile(filepath.Join(dir, "ship.sqlite"), mode, "bench")
	for _, o := range warm {
		f.apply(o)
	}
	base, _ := f.head()
	pc := srv.client(ctx, "bench", "poll")
	defer pc.CloseSession(ctx)
	p := startPoller(ctx, pc)
	sh := startShip(f.path, srv.port, "bench", filepath.Join(dir, "immu-ship.log"))
	p.waitFor(base, 2*time.Minute)
	time.Sleep(500 * time.Millisecond)
	if sh.exitedEarly() {
		die("immu-ship exited: %s", sh.stop())
	}
	lat1, done, el1 := writer(f)
	F, alhF := f.head()
	if F != base+uint64(len(ops)) {
		die("file head %d, want %d", F, base+uint64(len(ops)))
	}
	_, h := p.waitFor(F, 10*time.Minute)
	if string(h) != string(alhF) {
		die("replica Alh at %d differs from file", F)
	}
	p.halt()
	seen := p.seen(base, F)
	lags := make([]float64, 0, len(ops))
	maxLag := 0.0
	for i := range ops {
		l := ms(seen[base+uint64(i)+1].Sub(done[i]))
		lags = append(lags, l)
		maxLag = math.Max(maxLag, l)
	}
	sh.stop()
	f.db.Close()
	engShip := engBase + " + immu-ship"
	emit(result{
		Engine: engShip, Workload: "ship_follow_commit", Ops: countRows(ops), Txs: len(ops), Seconds: el1.Seconds(),
		P50Ms: percentile(lat1, 50), P99Ms: percentile(lat1, 99), BytesOnDisk: f.size(),
		Notes: fmt.Sprintf("writer with immu-ship (separate process) following; %d tx/s open-loop for %s; latency BEGIN..COMMIT", rate, *followDur),
	})
	emit(result{
		Engine: fmt.Sprintf("immu-ship-%s @%dtx/s", mode, rate), Workload: "ship_follow_lag", Ops: len(ops), Txs: len(ops), Seconds: el1.Seconds(),
		P50Ms: percentile(lags, 50), P99Ms: percentile(lags, 99), BytesOnDisk: dirSize(srv.dbDir("bench")),
		Notes: fmt.Sprintf("lag = commit returned in the writer -> 1 ms CurrentState poller first sees that tx on the replica; max %.1f ms; "+
			"immu-ship CLI defaults (window 10, poll 10ms, batch 256, record-every 10s); journal_mode=%s; ops = txs", maxLag, mode),
	})
}

func main() {
	flag.Parse()
	for _, w := range strings.Split(*workloads, ",") {
		b := true
		workloadSet[strings.TrimSpace(w)] = &b
	}
	for _, w := range []string{"ship_catchup", "replicate_tx_direct", "immudb_replication", "ship_follow"} {
		if workloadSet[w] == nil {
			b := false
			workloadSet[w] = &b
		}
	}
	os.RemoveAll(*dataRoot)
	if err := os.MkdirAll(*dataRoot, 0o755); err != nil {
		die("%v", err)
	}
	ctx := context.Background()
	modeList := strings.Split(*modes, ",")
	if *workloadSet["ship_catchup"] || *workloadSet["replicate_tx_direct"] {
		for _, m := range modeList {
			if *workloadSet["ship_catchup"] {
				runShipCatchup(ctx, m)
			} else {
				// replicate_tx_direct alone still needs the file.
				ops, _ := catchupOps()
				dir := filepath.Join(*dataRoot, "ship-catchup-"+m)
				os.MkdirAll(dir, 0o755)
				f := newFile(filepath.Join(dir, "app.sqlite"), m, "bench")
				for _, o := range ops {
					f.apply(o)
				}
				f.db.Close()
				runDirect(ctx, f.path, m)
			}
		}
	}
	if *workloadSet["immudb_replication"] {
		runImmudbReplication(ctx)
	}
	if *workloadSet["ship_follow"] {
		for _, m := range modeList {
			for _, rs := range strings.Split(*rates, ",") {
				rate, err := strconv.Atoi(strings.TrimSpace(rs))
				if err != nil || rate <= 0 {
					die("-rates: %q", rs)
				}
				runFollow(ctx, m, rate)
			}
		}
	}
}
