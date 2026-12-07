// SPDX-License-Identifier: AGPL-3.0-only

// End-to-end: immu-ship follows an immu-sqlite file written by several
// connections and replicates it to a real immudb server at the pinned
// commit (127.0.0.1 only), then the exit cases of
// docs/decisions/phase3-4.md section 3: (a) restored copy -> frozen
// "behind"; (b) restored copy plus new writes -> frozen "fork"; (c) two
// shippers -> no freeze; (d) shipper killed mid-transfer -> resumes.
//
// Run with: SHIP_E2E_DIR=... IMMUDB_BIN=... SHIP_BIN=... go test -run TestE2E -v
package conformance

import (
	"bytes"
	"context"
	"encoding/binary"
	"fmt"
	"io"
	"math/rand"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"github.com/codenotary/immudb/pkg/api/schema"
	immuclient "github.com/codenotary/immudb/pkg/client"

	"immu-sqlite/ship/ledger"
	"immu-sqlite/ship/shipper"
)

const (
	e2ePort = 3325
	e2eDB   = "ledger"
)

type e2e struct {
	t       *testing.T
	dir     string
	shipBin string
	dbPath  string
	pubKey  string
	server  *exec.Cmd
	nlog    int
}

func abs(t *testing.T, p string) string {
	a, err := filepath.Abs(p)
	if err != nil {
		t.Fatal(err)
	}
	return a
}

func TestE2E(t *testing.T) {
	dir, immudb, ship := os.Getenv("SHIP_E2E_DIR"), os.Getenv("IMMUDB_BIN"), os.Getenv("SHIP_BIN")
	if dir == "" || immudb == "" || ship == "" {
		t.Skip("set SHIP_E2E_DIR, IMMUDB_BIN and SHIP_BIN (make ship-e2e)")
	}
	dir = abs(t, dir)
	os.RemoveAll(dir)
	if err := os.MkdirAll(filepath.Join(dir, "data"), 0o755); err != nil {
		t.Fatal(err)
	}
	e := &e2e{t: t, dir: dir, shipBin: abs(t, ship), dbPath: filepath.Join(dir, "app.sqlite"),
		pubKey: abs(t, "../../spike/vectors/test-signing-key.pub.pem")}
	e.startServer(abs(t, immudb), abs(t, "../../spike/vectors/test-signing-key.pem"))
	defer e.stopServer()
	ctx := context.Background()

	admin := e.client(ctx, "defaultdb", "admin")
	if _, err := admin.CreateDatabaseV2(ctx, e2eDB, &schema.DatabaseNullableSettings{
		ReplicationSettings: &schema.ReplicationNullableSettings{Replica: &schema.NullableBool{Value: true}},
	}); err != nil {
		t.Fatalf("CreateDatabaseV2: %v", err)
	}
	admin.CloseSession(ctx)
	t.Logf("ok   replica database %q created (replica=true, no primary)", e2eDB)

	// ---- main run: 3 writers, shipper following ----
	w := e.open()
	for _, q := range []string{
		"SELECT immu_init('" + e2eDB + "')",
		"CREATE TABLE orders (id INTEGER PRIMARY KEY, client TEXT NOT NULL, total REAL, note BLOB) STRICT",
		"SELECT immu_enable('orders')",
	} {
		e.must(w, q)
	}
	w.Close()

	// Startup check: a database that is not a replica is refused.
	cmd := exec.Command(e.shipBin, "--db", e.dbPath, "--to", fmt.Sprintf("immudb://immudb@127.0.0.1:%d/defaultdb", e2ePort))
	cmd.Env = append(os.Environ(), "IMMU_SHIP_PASSWORD=immudb")
	if out, err := cmd.CombinedOutput(); err == nil || !strings.Contains(string(out), "is not a replica") {
		t.Errorf("shipping to a non-replica: %v\n%s", err, out)
	} else {
		t.Logf("ok   non-replica refused: %s", strings.TrimSpace(tail(string(out), 1)))
	}

	sh := e.startShip()
	copyPath := filepath.Join(dir, "midrun-copy.sqlite")
	const writers, perWriter = 3, 700
	var wg sync.WaitGroup
	var copied sync.Once
	for i := 0; i < writers; i++ {
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			e.write(id, perWriter, func(n int) {
				if id == 0 && n == perWriter/2 {
					copied.Do(func() { e.snapshot(copyPath) })
				}
			})
		}(i)
	}
	wg.Wait()
	F, alhF := e.head()
	t.Logf("ok   %d writers committed; file head tx %d", writers, F)
	e.waitSync(ctx, F, alhF, 5*time.Minute)
	e.checkReplica(ctx)
	e.expectNotFrozen()
	e.expectRecorded()
	e.stopShip(sh, true)

	// ---- (d) kill mid-transfer, restart ----
	e.backlog(800, "d")
	F, alhF = e.head()
	R0 := e.replicaTx(ctx)
	sh = e.startShip()
	for e.replicaTx(ctx) < R0+40 {
		time.Sleep(5 * time.Millisecond)
	}
	sh.kill()
	Rk := e.replicaTx(ctx)
	t.Logf("ok   (d) SIGKILL with replica at tx %d of %d (backlog started at %d)", Rk, F, R0)
	if Rk >= F {
		t.Errorf("(d) shipper finished before the kill; not a mid-transfer kill")
	}
	sh = e.startShip()
	e.waitSync(ctx, F, alhF, 2*time.Minute)
	e.expectNotFrozen()
	e.stopShip(sh, true)
	t.Logf("ok   (d) restarted shipper resumed to tx %d, not frozen", F)

	// ---- (c) two shippers ----
	e.backlog(400, "c1")
	F, alhF = e.head()
	a, b := e.startShip(), e.startShip()
	ea, eb := a.exited(3*time.Second), b.exited(time.Millisecond)
	switch {
	case ea && !eb:
		e.expectLog(a, "another immu-ship holds")
		a = b
	case eb && !ea:
		e.expectLog(b, "another immu-ship holds")
	default:
		t.Fatalf("(c) expected exactly one shipper to stop on the lock: exited %v / %v\n%s\n%s", ea, eb, a.output(), b.output())
	}
	e.waitSync(ctx, F, alhF, 2*time.Minute)
	e.expectNotFrozen()
	e.stopShip(a, true)
	t.Logf("ok   (c) two processes: the second stopped on the lock, replica = file at tx %d, not frozen", F)

	// Two shippers that do not share the lock (library, separate lock files),
	// so both really send: races must not freeze.
	e.backlog(400, "c2")
	F, alhF = e.head()
	var mu sync.Mutex
	var raceErrs []string
	cctx, cancel := context.WithCancel(ctx)
	results := make(chan error, 2)
	for i := 0; i < 2; i++ {
		cfg := shipper.Config{DB: e.dbPath, Addr: fmt.Sprintf("127.0.0.1:%d", e2ePort), Database: e2eDB,
			User: "immudb", Password: "immudb", Poll: 10 * time.Millisecond, Batch: 64, RecordEvery: time.Second,
			LockPath: filepath.Join(dir, fmt.Sprintf("race-%d.lock", i)),
			Logf: func(format string, a ...any) {
				s := fmt.Sprintf(format, a...)
				if strings.HasPrefix(s, "error:") || strings.HasPrefix(s, "FREEZE") {
					mu.Lock()
					raceErrs = append(raceErrs, s)
					mu.Unlock()
				}
			}}
		go func() { results <- shipper.Run(cctx, cfg) }()
	}
	// 30 s, not 2 min: racing senders count "already committed" as the
	// other's progress and catch up in about a second; the old lock-step
	// back-off needed minutes (docs/phase3-results.md, Known issues).
	e.waitSync(ctx, F, alhF, 30*time.Second)
	time.Sleep(500 * time.Millisecond)
	cancel()
	for i := 0; i < 2; i++ {
		if err := <-results; err != nil {
			t.Errorf("(c) racing shipper returned %v", err)
		}
	}
	e.expectNotFrozen()
	t.Logf("ok   (c) two racing shippers (no shared lock): replica = file at tx %d, not frozen; %d retried errors", F, len(raceErrs))
	for i, s := range raceErrs {
		if strings.HasPrefix(s, "FREEZE") {
			t.Errorf("(c) racing shipper froze: %s", s)
		}
		if i < 3 {
			t.Logf("     e.g. %s", s)
		}
	}

	// ---- (a) restore the mid-run copy -> frozen "behind" ----
	R := e.replicaTx(ctx)
	e.restore(copyPath)
	F0, _ := e.head()
	sh = e.startShip()
	reason := e.waitFrozen(30 * time.Second)
	if !strings.Contains(reason, "behind") {
		t.Errorf("(a) frozen with %q, want \"behind\"", reason)
	}
	t.Logf("ok   (a) restored copy at tx %d (replica at %d): frozen: %s", F0, R, reason)
	w = e.open()
	e.mustFail(w, "INSERT INTO orders (id, client) VALUES (999999999, 'after restore')", "frozen")
	e.mustFail(w, "SELECT immu_state()", "frozen")
	w.Close()
	e.status()
	e.stopShip(sh, true)
	if r := e.replicaTx(ctx); r != R {
		t.Errorf("(a) replica moved from %d to %d", R, r)
	}

	// ---- (b) restore + new writes before shipping -> frozen "fork" ----
	e.restore(copyPath)
	e.backlog(int(R-F0)+3, "b")
	F, _ = e.head()
	sh = e.startShip()
	reason = e.waitFrozen(30 * time.Second)
	if !strings.Contains(reason, "fork") {
		t.Errorf("(b) frozen with %q, want \"fork\"", reason)
	}
	t.Logf("ok   (b) restored copy + writes to tx %d (replica at %d): frozen: %s", F, R, reason)
	w = e.open()
	e.mustFail(w, "INSERT INTO orders (id, client) VALUES (999999998, 'after fork')", "frozen")
	w.Close()
	e.stopShip(sh, true)
	if r := e.replicaTx(ctx); r != R {
		t.Errorf("(b) replica moved from %d to %d", R, r)
	}

	// Unfreeze with the head from the freeze reason; the shipper re-freezes
	// because the fork is still there.
	i := strings.LastIndex(reason, "[file head tx ")
	var htx uint64
	var halh string
	if i < 0 {
		t.Fatalf("freeze reason lacks the file head: %q", reason)
	}
	if _, err := fmt.Sscanf(reason[i:], "[file head tx %d alh %64s]", &htx, &halh); err != nil || htx != F {
		t.Fatalf("parse head from %q: %v", reason[i:], err)
	}
	cmd = exec.Command(e.shipBin, "unfreeze", "--db", e.dbPath, "--accept", fmt.Sprintf("%d:%s", htx, halh))
	out, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("immu-ship unfreeze: %v\n%s", err, out)
	}
	t.Logf("ok   immu-ship unfreeze --accept %d:%s\n%s", htx, halh, out)
	if fr, _ := e.frozen(); fr {
		t.Fatal("still frozen after unfreeze")
	}
	if got, gotAlh := e.head(); got != htx || fmt.Sprintf("%x", gotAlh) != halh {
		t.Errorf("head after unfreeze tx %d alh %x, freeze reason said %d %s", got, gotAlh, htx, halh)
	}
	sh = e.startShip()
	reason = e.waitFrozen(30 * time.Second)
	if !strings.Contains(reason, "fork") {
		t.Errorf("after unfreeze: frozen with %q, want \"fork\"", reason)
	}
	t.Logf("ok   after unfreeze the shipper re-froze: %s", reason)
	e.stopShip(sh, true)
}

// ---- server and clients ----

func (e *e2e) startServer(bin, key string) {
	logf, err := os.Create(filepath.Join(e.dir, "immudb.log"))
	if err != nil {
		e.t.Fatal(err)
	}
	e.server = exec.Command(bin, "--dir", filepath.Join(e.dir, "data"), "--address", "127.0.0.1",
		"--port", strconv.Itoa(e2ePort), "--pgsql-server=false", "--web-server=false", "--metrics-server=false",
		"--signingKey", key)
	e.server.Stdout, e.server.Stderr = logf, logf
	if err := e.server.Start(); err != nil {
		e.t.Fatal(err)
	}
	for i := 0; i < 100; i++ {
		if c, err := net.DialTimeout("tcp", fmt.Sprintf("127.0.0.1:%d", e2ePort), 200*time.Millisecond); err == nil {
			c.Close()
			e.t.Logf("ok   immudb pid %d on 127.0.0.1:%d", e.server.Process.Pid, e2ePort)
			return
		}
		time.Sleep(100 * time.Millisecond)
	}
	e.t.Fatal("immudb did not start")
}

func (e *e2e) stopServer() {
	e.server.Process.Signal(syscall.SIGTERM)
	done := make(chan struct{})
	go func() { e.server.Wait(); close(done) }()
	select {
	case <-done:
	case <-time.After(20 * time.Second):
		e.server.Process.Kill()
		<-done
	}
}

func (e *e2e) client(ctx context.Context, db, name string) immuclient.ImmuClient {
	sd := filepath.Join(e.dir, "client-"+name)
	os.MkdirAll(sd, 0o755)
	c := immuclient.NewClient().WithOptions(immuclient.DefaultOptions().WithAddress("127.0.0.1").
		WithPort(e2ePort).WithDir(sd).WithServerSigningPubKey(e.pubKey))
	if err := c.OpenSession(ctx, []byte("immudb"), []byte("immudb"), db); err != nil {
		e.t.Fatalf("open session %s: %v", db, err)
	}
	return c
}

func (e *e2e) replicaState(ctx context.Context) *schema.ImmutableState {
	c := e.client(ctx, e2eDB, "poll")
	defer c.CloseSession(ctx)
	st, err := c.CurrentState(ctx)
	if err != nil {
		e.t.Fatalf("CurrentState: %v", err)
	}
	return st
}

func (e *e2e) replicaTx(ctx context.Context) uint64 { return e.replicaState(ctx).TxId }

func (e *e2e) waitSync(ctx context.Context, F uint64, alh []byte, d time.Duration) {
	start := time.Now()
	for time.Since(start) < d {
		st := e.replicaState(ctx)
		if st.TxId == F {
			if !bytes.Equal(st.TxHash, alh) {
				e.t.Fatalf("replica at tx %d has Alh %x, file %x", F, st.TxHash, alh)
			}
			e.t.Logf("ok   replica CurrentState = immu_head(): tx %d alh %x (%.1fs)", F, alh, time.Since(start).Seconds())
			return
		}
		time.Sleep(50 * time.Millisecond)
	}
	e.t.Fatalf("replica did not reach tx %d in %s (at %d)", F, d, e.replicaTx(ctx))
}

// checkReplica: row count equal, and immudb's VerifyRow on sampled rows
// whose values equal the file's.
func (e *e2e) checkReplica(ctx context.Context) {
	db := e.open()
	defer db.Close()
	rows, err := db.Query("SELECT id, client, total, note FROM orders ORDER BY id")
	if err != nil {
		e.t.Fatal(err)
	}
	c := e.client(ctx, e2eDB, "verifier")
	defer c.CloseSession(ctx)
	res, err := c.SQLQuery(ctx, "SELECT COUNT(*) FROM orders", nil, true)
	if err != nil || res.Rows[0].Values[0].GetN() != int64(len(rows)) {
		e.t.Fatalf("replica row count: %v %v, file %d", res, err, len(rows))
	}
	r := rand.New(rand.NewSource(1))
	n := 0
	for i := 0; i < 25 && len(rows) > 0; i++ {
		row := rows[r.Intn(len(rows))]
		id := row[0].(int64)
		q := fmt.Sprintf("SELECT id, client, total, note FROM orders WHERE id = %d", id)
		res, err := c.SQLQuery(ctx, q, nil, true)
		if err != nil || len(res.Rows) != 1 {
			e.t.Fatalf("%s: %v", q, err)
		}
		v := res.Rows[0].Values
		if v[1].GetS() != row[1].(string) || !sameFloat(v[2], row[2]) || !sameBlob(v[3], row[3]) {
			e.t.Fatalf("row %d differs: replica %v, file %v", id, v, row)
		}
		if err := c.VerifyRow(ctx, res.Rows[0], "orders", []*schema.SQLValue{v[0]}); err != nil {
			e.t.Fatalf("VerifyRow orders id=%d: %v", id, err)
		}
		n++
	}
	e.t.Logf("ok   replica has %d rows like the file; VerifyRow passed on %d sampled rows, values equal", len(rows), n)
}

func sameFloat(v *schema.SQLValue, x any) bool {
	if x == nil {
		_, ok := v.Value.(*schema.SQLValue_Null)
		return ok
	}
	return v.GetF() == x.(float64)
}

func sameBlob(v *schema.SQLValue, x any) bool {
	if x == nil {
		_, ok := v.Value.(*schema.SQLValue_Null)
		return ok
	}
	return bytes.Equal(v.GetBs(), x.([]byte))
}

// ---- file side ----

// open is the test's own (application) connection. ledger.Open sets
// fullfsync for the shipper's durability; the three concurrent writers in
// rollback-journal mode then hold the write lock for several F_FULLFSYNCs
// per commit and one of them can wait past busy_timeout (5 s), so the
// application side keeps SQLite's default (fullfsync off), as before.
func (e *e2e) open() *ledger.DB {
	db, err := ledger.Open(e.dbPath, true)
	if err != nil {
		e.t.Fatal(err)
	}
	// SQLite's busy handling is unfair: where fsync is real, one writer holds the others off past 5 s.
	e.must(db, "PRAGMA busy_timeout = 120000; PRAGMA fullfsync = OFF; PRAGMA checkpoint_fullfsync = OFF")
	return db
}

func (e *e2e) must(db *ledger.DB, q string, args ...any) {
	if err := db.Exec(q, args...); err != nil {
		e.t.Fatalf("%s: %v", q, err)
	}
}

func (e *e2e) mustFail(db *ledger.DB, q, want string) {
	err := db.Exec(q)
	if err == nil || !strings.Contains(err.Error(), want) {
		e.t.Errorf("%s: got %v, want an error containing %q", q, err, want)
		return
	}
	e.t.Logf("ok   %s -> %v", q, err)
}

func (e *e2e) head() (uint64, []byte) {
	db := e.open()
	defer db.Close()
	r, err := db.Row("SELECT immu_head()")
	if err != nil {
		e.t.Fatal(err)
	}
	b := r[0].([]byte)
	return binary.BigEndian.Uint64(b), b[8:]
}

// write commits n transactions of mixed size on its own connection:
// inserts of 1..20 rows, updates and deletes of earlier rows.
func (e *e2e) write(id, n int, after func(int)) {
	db := e.open()
	defer db.Close()
	r := rand.New(rand.NewSource(int64(id) + 100))
	var live []int64
	next := int64(id+1) * 10_000_000
	for i := 0; i < n; i++ {
		e.must(db, "BEGIN IMMEDIATE")
		for k := 0; k <= r.Intn(20); k++ {
			switch op := r.Intn(10); {
			case op < 6 || len(live) == 0:
				next++
				var total, note any
				if r.Intn(3) > 0 {
					total = float64(r.Intn(100000)) / 100
				}
				if r.Intn(4) == 0 {
					note = []byte(fmt.Sprintf("n%d", r.Intn(1000)))
				}
				e.must(db, "INSERT INTO orders (id, client, total, note) VALUES (?1, ?2, ?3, ?4)",
					next, fmt.Sprintf("w%d-c%d", id, r.Intn(50)), total, note)
				live = append(live, next)
			case op < 9:
				e.must(db, "UPDATE orders SET total = ?1, client = ?2 WHERE id = ?3",
					float64(r.Intn(1000)), fmt.Sprintf("w%d-u%d", id, i), live[r.Intn(len(live))])
			default:
				j := r.Intn(len(live))
				e.must(db, "DELETE FROM orders WHERE id = ?1", live[j])
				live = append(live[:j], live[j+1:]...)
			}
		}
		e.must(db, "COMMIT")
		after(i)
	}
}

func (e *e2e) backlog(n int, tag string) {
	db := e.open()
	defer db.Close()
	for i := 0; i < n; i++ {
		e.must(db, "INSERT INTO orders (id, client, total) VALUES (NULL, ?1, ?2)", fmt.Sprintf("%s-%d", tag, i), float64(i))
	}
}

// snapshot copies the file under a read transaction (rollback journal: no
// writer can change the file meanwhile).
func (e *e2e) snapshot(dst string) {
	db := e.open()
	defer db.Close()
	e.must(db, "BEGIN")
	r, err := db.Row("SELECT max(tx_id) FROM _immu_tx")
	if err != nil {
		e.t.Fatal(err)
	}
	copyFile(e.t, e.dbPath, dst)
	e.must(db, "COMMIT")
	e.t.Logf("ok   mid-run copy taken at tx %v", r[0])
}

func (e *e2e) restore(src string) {
	os.Remove(e.dbPath + "-journal")
	copyFile(e.t, src, e.dbPath)
}

func copyFile(t *testing.T, src, dst string) {
	in, err := os.Open(src)
	if err != nil {
		t.Fatal(err)
	}
	defer in.Close()
	out, err := os.Create(dst + ".tmp")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := io.Copy(out, in); err != nil {
		t.Fatal(err)
	}
	out.Close()
	if err := os.Rename(dst+".tmp", dst); err != nil {
		t.Fatal(err)
	}
}

func (e *e2e) frozen() (bool, string) {
	db := e.open()
	defer db.Close()
	r, err := db.Row("SELECT (SELECT value FROM _immu_meta WHERE key = 'frozen'), (SELECT value FROM _immu_meta WHERE key = 'frozen_reason')")
	if err != nil {
		e.t.Fatal(err)
	}
	return r[0].(int64) != 0, fmt.Sprint(r[1])
}

func (e *e2e) expectNotFrozen() {
	if f, reason := e.frozen(); f {
		e.t.Fatalf("file frozen: %s", reason)
	}
}

func (e *e2e) waitFrozen(d time.Duration) string {
	start := time.Now()
	for time.Since(start) < d {
		if f, reason := e.frozen(); f {
			return reason
		}
		time.Sleep(50 * time.Millisecond)
	}
	e.t.Fatal("file not frozen")
	return ""
}

func (e *e2e) expectRecorded() {
	db := e.open()
	defer db.Close()
	rows, err := db.Query("SELECT tx_id, anchor, length(signature) FROM _immu_states ORDER BY tx_id DESC LIMIT 1")
	if err != nil || len(rows) == 0 {
		e.t.Fatalf("no state recorded in _immu_states: %v", err)
	}
	a := fmt.Sprint(rows[0][1])
	if !strings.HasPrefix(a, fmt.Sprintf("immudb://127.0.0.1:%d/%s#key=", e2ePort, e2eDB)) || rows[0][2] == nil {
		e.t.Errorf("recorded state: %v", rows[0])
	}
	e.t.Logf("ok   _immu_states: latest recorded tx %v, anchor %s, signature %v bytes", rows[0][0], a, rows[0][2])
}

// ---- shipper processes ----

type proc struct {
	cmd  *exec.Cmd
	log  string
	done chan struct{}
	err  error // exit error, valid after done
}

func (e *e2e) startShip() *proc {
	e.nlog++
	p := &proc{log: filepath.Join(e.dir, fmt.Sprintf("ship-%d.log", e.nlog)), done: make(chan struct{})}
	logf, err := os.Create(p.log)
	if err != nil {
		e.t.Fatal(err)
	}
	p.cmd = exec.Command(e.shipBin, "--db", e.dbPath,
		"--to", fmt.Sprintf("immudb://immudb@127.0.0.1:%d/%s", e2ePort, e2eDB),
		"--server-key", e.pubKey, "--poll", "20ms", "--record-every", "1s")
	p.cmd.Env = append(os.Environ(), "IMMU_SHIP_PASSWORD=immudb")
	p.cmd.Stdout, p.cmd.Stderr = logf, logf
	if err := p.cmd.Start(); err != nil {
		e.t.Fatal(err)
	}
	go func() { p.err = p.cmd.Wait(); logf.Close(); close(p.done) }()
	return p
}

// exited waits up to d and reports whether the process has exited.
func (p *proc) exited(d time.Duration) bool {
	select {
	case <-p.done:
		return true
	case <-time.After(d):
		return false
	}
}

func (p *proc) kill() { p.cmd.Process.Signal(syscall.SIGKILL); <-p.done }

func (p *proc) output() string {
	b, _ := os.ReadFile(p.log)
	return string(b)
}

func (e *e2e) expectLog(p *proc, want string) {
	if l := p.output(); !strings.Contains(l, want) {
		e.t.Errorf("shipper log lacks %q:\n%s", want, l)
	}
}

// stopShip sends SIGTERM and expects a clean exit (status 0, "stopped").
func (e *e2e) stopShip(p *proc, clean bool) {
	p.cmd.Process.Signal(syscall.SIGTERM)
	if !p.exited(20 * time.Second) {
		p.kill()
		e.t.Errorf("shipper did not stop on SIGTERM")
	}
	l := p.output()
	if clean && (p.err != nil || !strings.HasSuffix(strings.TrimRight(l, "\n"), " stopped")) {
		e.t.Errorf("shipper did not stop cleanly (%v):\n%s", p.err, tail(l, 15))
	}
	if strings.Contains(l, "FREEZE") {
		e.t.Logf("     shipper log:\n%s", tail(l, 6))
	}
}

func (e *e2e) status() {
	cmd := exec.Command(e.shipBin, "status", "--db", e.dbPath,
		"--to", fmt.Sprintf("immudb://immudb@127.0.0.1:%d/%s", e2ePort, e2eDB), "--server-key", e.pubKey)
	cmd.Env = append(os.Environ(), "IMMU_SHIP_PASSWORD=immudb")
	out, err := cmd.CombinedOutput()
	if err != nil {
		e.t.Errorf("immu-ship status: %v\n%s", err, out)
	}
	e.t.Logf("ok   immu-ship status:\n%s", out)
}

func tail(s string, n int) string {
	l := strings.Split(strings.TrimRight(s, "\n"), "\n")
	if len(l) > n {
		l = l[len(l)-n:]
	}
	return strings.Join(l, "\n")
}
