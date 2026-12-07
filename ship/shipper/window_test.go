// SPDX-License-Identifier: AGPL-3.0-only

package shipper

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"fmt"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"immu-sqlite/ship/ledger"
	"immu-sqlite/ship/wire"
)

// fakeReplica follows the ordering rules of immudb's ImmuStore.ReplicateTx
// (embedded/store/immustore.go, precommit): a tx id at or below the head is
// "already committed"; otherwise the call waits until hdr.ID-1 is committed
// (or its context ends), then checks PrevAlh, commits, and returns the
// header. Unlike immudb it can delay each answer after the commit, so calls
// return out of order, and it can fail chosen transactions once.
type fakeReplica struct {
	mu        sync.Mutex
	cond      *sync.Cond
	head      uint64
	alh       [32]byte
	committed []uint64 // tx ids in commit order

	delay      func(tx uint64) time.Duration // after commit, before answering
	failBefore map[uint64]bool               // fail once, after hdr.ID-1, without committing
	failAfter  map[uint64]bool               // fail once, after committing

	inflight, maxInflight int
	cancelled             int      // calls that ended waiting for hdr.ID-1
	returned              []uint64 // tx ids in the order the calls returned
	inflightAtError       []int    // inflight when the shipper logged an error
}

func newFakeReplica() *fakeReplica {
	// An empty immudb store's Alh is sha256 of nothing (immustore.go, Open).
	r := &fakeReplica{alh: sha256.Sum256(nil), failBefore: map[uint64]bool{}, failAfter: map[uint64]bool{}}
	r.cond = sync.NewCond(&r.mu)
	return r
}

var errInjected = errors.New("injected failure")

func (r *fakeReplica) ReplicateTx(ctx context.Context, export []byte) (*wire.TxHeader, error) {
	h, alh, err := parseExport(export)
	if err != nil {
		return nil, err
	}
	r.mu.Lock()
	r.inflight++
	r.maxInflight = max(r.maxInflight, r.inflight)
	defer func() { r.inflight--; r.returned = append(r.returned, h.ID); r.mu.Unlock() }()

	stop := context.AfterFunc(ctx, func() { r.mu.Lock(); r.cond.Broadcast(); r.mu.Unlock() })
	defer stop()
	for r.head < h.ID-1 {
		if ctx.Err() != nil {
			r.cancelled++
			return nil, ctx.Err()
		}
		r.cond.Wait()
	}
	if r.head >= h.ID {
		return nil, errors.New("tx already committed")
	}
	if r.failBefore[h.ID] {
		// Like a refused blRoot/prevAlh check, after hdr.ID-1 committed; the
		// pause lets the calls behind it start and wait.
		delete(r.failBefore, h.ID)
		r.mu.Unlock()
		time.Sleep(20 * time.Millisecond)
		r.mu.Lock()
		return nil, fmt.Errorf("tx %d: %w", h.ID, errInjected)
	}
	if !bytes.Equal(h.PrevAlh, r.alh[:]) {
		return nil, errors.New("attempt to commit a tx with invalid prevAlh")
	}
	r.head, r.alh = h.ID, alh
	r.committed = append(r.committed, h.ID)
	r.cond.Broadcast()
	if r.failAfter[h.ID] {
		delete(r.failAfter, h.ID)
		return nil, fmt.Errorf("tx %d committed, answer lost: %w", h.ID, errInjected)
	}
	if r.delay != nil {
		if d := r.delay(h.ID); d > 0 {
			r.mu.Unlock()
			time.Sleep(d)
			r.mu.Lock()
		}
	}
	return h, nil
}

func (r *fakeReplica) CurrentState(ctx context.Context) (*wire.ImmutableState, error) {
	r.mu.Lock()
	defer r.mu.Unlock()
	st := &wire.ImmutableState{Db: "fake", TxID: r.head}
	if r.head > 0 {
		st.TxHash = append([]byte(nil), r.alh[:]...)
	}
	return st, nil
}

func (r *fakeReplica) DatabaseSettings(ctx context.Context) (*wire.DatabaseSettingsResponse, error) {
	t, big := true, uint32(1<<30)
	return &wire.DatabaseSettingsResponse{Database: "fake", Replica: &t, MaxKeyLen: &big, MaxValueLen: &big, MaxTxEntries: &big}, nil
}

func (r *fakeReplica) KeepAlive(ctx context.Context) error    { return nil }
func (r *fakeReplica) CloseSession(ctx context.Context) error { return nil }
func (r *fakeReplica) Close() error                           { return nil }

// parseExport reads the header of an exported transaction (immudb's
// TxHeader.Bytes: id ‖ prevAlh ‖ ts ‖ version ‖ (v0: nentries(2) | v1:
// mdLen ‖ md ‖ nentries(4)) ‖ eh ‖ blTxId ‖ blRoot) and its Alh,
// sha256(id ‖ prevAlh ‖ sha256(rest of the header)).
func parseExport(ex []byte) (*wire.TxHeader, [32]byte, error) {
	bad := func(what string) (*wire.TxHeader, [32]byte, error) {
		return nil, [32]byte{}, fmt.Errorf("fake: bad export: %s", what)
	}
	if len(ex) < 4 {
		return bad("short")
	}
	n := int(binary.BigEndian.Uint32(ex))
	if len(ex) < 4+n || n < 8+32+8+2 {
		return bad("header length")
	}
	b := ex[4 : 4+n]
	h := &wire.TxHeader{ID: binary.BigEndian.Uint64(b), PrevAlh: append([]byte(nil), b[8:40]...),
		Ts: int64(binary.BigEndian.Uint64(b[40:])), Version: int32(binary.BigEndian.Uint16(b[48:]))}
	i := 50
	switch h.Version {
	case 0:
		h.NEntries = int32(binary.BigEndian.Uint16(b[i:]))
		i += 2
	case 1:
		ml := int(binary.BigEndian.Uint16(b[i:]))
		i += 2
		md := b[i : i+ml]
		i += ml
		if ml > 0 {
			h.Metadata = &wire.TxMetadata{}
			for j := 0; j < len(md); {
				switch md[j] {
				case 0:
					h.Metadata.TruncatedTxID = binary.BigEndian.Uint64(md[j+1:])
					j += 9
				case 1:
					l := int(binary.BigEndian.Uint16(md[j+1:]))
					h.Metadata.Extra = append([]byte(nil), md[j+3:j+3+l]...)
					j += 3 + l
				default:
					return bad("metadata attribute")
				}
			}
		}
		h.NEntries = int32(binary.BigEndian.Uint32(b[i:]))
		i += 4
	default:
		return bad("version")
	}
	if len(b) != i+32+8+32 {
		return bad("header tail")
	}
	h.EH = append([]byte(nil), b[i:i+32]...)
	h.BlTxID = binary.BigEndian.Uint64(b[i+32:])
	h.BlRoot = append([]byte(nil), b[i+40:]...)
	inner := sha256.Sum256(b[40:])
	alh := sha256.Sum256(append(append(append([]byte(nil), b[:8]...), b[8:40]...), inner[:]...))
	return h, alh, nil
}

// testFile makes an immu-sqlite file with n single-row transactions after
// immu_init/immu_enable and returns its path and head.
func testFile(t *testing.T, n int) (string, uint64) {
	t.Helper()
	path := filepath.Join(t.TempDir(), "f.sqlite")
	w, err := ledger.Open(path, true)
	if err != nil {
		t.Fatal(err)
	}
	defer w.Close()
	for _, q := range []string{
		"PRAGMA journal_mode = WAL", "PRAGMA fullfsync = OFF",
		"SELECT immu_init('db')",
		"CREATE TABLE orders (id INTEGER PRIMARY KEY, client TEXT NOT NULL, total REAL) STRICT",
		"SELECT immu_enable('orders')",
	} {
		if err := w.Exec(q); err != nil {
			t.Fatalf("%s: %v", q, err)
		}
	}
	for i := 1; i <= n; i++ {
		if err := w.Exec("INSERT INTO orders VALUES (?1, ?2, ?3)", i, fmt.Sprintf("c%d", i), float64(i)/2); err != nil {
			t.Fatal(err)
		}
	}
	f, err := openFile(context.Background(), path)
	if err != nil {
		t.Fatal(err)
	}
	defer f.close()
	F, _, err := f.head()
	if err != nil {
		t.Fatal(err)
	}
	return path, F
}

func items(t *testing.T, path string, from, to uint64) []item {
	t.Helper()
	f, err := openFile(context.Background(), path)
	if err != nil {
		t.Fatal(err)
	}
	defer f.close()
	var b []item
	for tx := from; tx <= to; tx++ {
		alh, err := f.txAlh(tx)
		if err != nil {
			t.Fatal(err)
		}
		ex, err := f.exportTx(tx)
		if err != nil {
			t.Fatal(err)
		}
		b = append(b, item{tx, alh, ex})
	}
	return b
}

// reverseDelay makes calls return in reverse order within each group of w.
func reverseDelay(w int) func(uint64) time.Duration {
	return func(tx uint64) time.Duration { return time.Duration(w-int(tx%uint64(w))) * 3 * time.Millisecond }
}

func outOfOrder(ids []uint64) int {
	n := 0
	for i := 1; i < len(ids); i++ {
		if ids[i] < ids[i-1] {
			n++
		}
	}
	return n
}

// The parser above agrees with the file's own Alh, so the fake checks what
// immudb checks.
func TestFakeReplicaParsesExports(t *testing.T) {
	path, F := testFile(t, 3)
	for _, it := range items(t, path, 1, F) {
		h, alh, err := parseExport(it.export)
		if err != nil {
			t.Fatal(err)
		}
		w, err := wire.Alh(h)
		if err != nil || h.ID != it.tx || !bytes.Equal(alh[:], it.alh) || w != alh {
			t.Fatalf("tx %d: parsed id %d alh %x / %x, file %x (%v)", it.tx, h.ID, alh, w, it.alh, err)
		}
	}
}

// Calls overlap (up to the window, never more) and return out of order; all
// are confirmed and the replica committed them in order.
func TestReplicateWindowOutOfOrder(t *testing.T) {
	const window = 8
	path, F := testFile(t, 60)
	batch := items(t, path, 1, F)
	r := newFakeReplica()
	r.delay = reverseDelay(window)
	n, top, err := replicate(context.Background(), r, batch, window)
	if err != nil || n != len(batch) || top != F {
		t.Fatalf("replicate: n %d top %d err %v, want %d %d nil", n, top, err, len(batch), F)
	}
	if r.head != F || !bytes.Equal(r.alh[:], batch[len(batch)-1].alh) {
		t.Fatalf("replica head %d alh %x", r.head, r.alh)
	}
	for i, id := range r.committed {
		if id != uint64(i+1) {
			t.Fatalf("commit order %v", r.committed)
		}
	}
	if r.maxInflight < 2 || r.maxInflight > window {
		t.Fatalf("max calls in flight %d, want 2..%d", r.maxInflight, window)
	}
	if outOfOrder(r.returned) == 0 {
		t.Fatalf("calls returned in order %v; the test did not exercise out-of-order completion", r.returned)
	}
	t.Logf("max in flight %d, %d out-of-order returns", r.maxInflight, outOfOrder(r.returned))
}

// An error mid-window: no call is started after it, the calls in flight are
// cancelled, and replicate returns only when every call has returned.
func TestReplicateErrorDrainsWindow(t *testing.T) {
	const window = 8
	path, F := testFile(t, 40)
	batch := items(t, path, 1, F)
	r := newFakeReplica()
	fail := uint64(12)
	r.failBefore[fail] = true
	r.delay = func(tx uint64) time.Duration { return 2 * time.Millisecond }
	n, top, err := replicate(context.Background(), r, batch, window)
	if !errors.Is(err, errInjected) {
		t.Fatalf("err %v, want the injected failure (the cause, not a cancellation)", err)
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.inflight != 0 {
		t.Fatalf("%d calls still in flight after replicate returned", r.inflight)
	}
	if r.head != fail-1 || top != fail-1 || n != int(fail-1) {
		t.Fatalf("replica head %d, confirmed n %d top %d; want %d", r.head, n, top, fail-1)
	}
	if r.cancelled == 0 {
		t.Fatal("no call waiting behind the failed tx was cancelled")
	}
	if lim := fail - 1 + window; len(r.returned) > int(lim) {
		t.Fatalf("%d calls made; nothing past tx %d may start", len(r.returned), lim)
	}
	t.Logf("%d calls made, %d cancelled behind tx %d", len(r.returned), r.cancelled, fail)
}

// The whole loop against the fake: errors mid-window (one before the
// replica commits, one after it committed but the answer was lost) are
// retried from CurrentState; nothing is frozen, skipped or sent twice, and
// the replica ends equal to the file.
func TestRunErrorMidWindowResyncs(t *testing.T) {
	path, F := testFile(t, 120)
	r := newFakeReplica()
	r.delay = reverseDelay(10)
	r.failBefore[30] = true
	r.failAfter[77] = true

	var mu sync.Mutex
	var logs []string
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	cfg := Config{DB: path, Addr: "fake:1", Database: "fake", Batch: 50, Window: 10, RecordEvery: time.Hour,
		Logf: func(format string, a ...any) {
			s := fmt.Sprintf(format, a...)
			mu.Lock()
			logs = append(logs, s)
			mu.Unlock()
			if strings.HasPrefix(s, "error:") {
				r.mu.Lock()
				r.inflightAtError = append(r.inflightAtError, r.inflight)
				r.mu.Unlock()
			}
		},
		dial: func(context.Context, *Config) (conn, error) { return r, nil }}
	done := make(chan error, 1)
	go func() { done <- Run(ctx, cfg) }()
	deadline := time.Now().Add(30 * time.Second)
	for {
		st, _ := r.CurrentState(ctx)
		if st.TxID == F {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("replica at tx %d of %d after 30s; log:\n%s", st.TxID, F, strings.Join(logs, "\n"))
		}
		time.Sleep(10 * time.Millisecond)
	}
	time.Sleep(300 * time.Millisecond) // the next comparison confirms tx F
	cancel()
	if err := <-done; err != nil {
		t.Fatalf("Run: %v", err)
	}
	mu.Lock()
	all := strings.Join(logs, "\n")
	mu.Unlock()
	if strings.Contains(all, "FREEZE") {
		t.Fatalf("froze:\n%s", all)
	}
	if strings.Count(all, "error:") != 2 || !strings.Contains(all, "replicateTx 30: tx 30: injected") ||
		!strings.Contains(all, "replicateTx 77: tx 77 committed, answer lost") {
		t.Fatalf("want exactly the two injected errors logged:\n%s", all)
	}
	for _, n := range r.inflightAtError {
		if n != 0 {
			t.Fatalf("an error was logged with %d calls still in flight", n)
		}
	}
	if uint64(len(r.committed)) != F {
		t.Fatalf("%d commits for %d transactions: %v", len(r.committed), F, r.committed)
	}
	for i, id := range r.committed {
		if id != uint64(i+1) {
			t.Fatalf("commit order %v", r.committed)
		}
	}
	f, err := openFile(context.Background(), path)
	if err != nil {
		t.Fatal(err)
	}
	defer f.close()
	if fr, reason, _ := f.frozen(); fr {
		t.Fatalf("file frozen: %s", reason)
	}
	_, alhF, _ := f.head()
	if !bytes.Equal(r.alh[:], alhF) {
		t.Fatalf("replica alh %x, file %x", r.alh, alhF)
	}
	if outOfOrder(r.returned) == 0 {
		t.Fatal("no out-of-order returns during Run")
	}
	if n, _ := f.maxRecorded(cfg.Anchor()); n != F {
		t.Fatalf("recorded state at shutdown: tx %d, want %d", n, F)
	}
	t.Logf("log:\n%s", all)
}

// Two senders without a shared lock (library use, separate lock files) on
// one replica: "tx already committed" is the other sender's progress, not a
// failure, so neither backs off and the replica catches up at full speed.
// Before the fix both failed the step together and slept the same doubling
// back-off (1, 2, 4 ... 30 s), committing about one window per round: the
// ship-e2e livelock (docs/phase3-results.md, Known issues).
func TestRunTwoSendersRace(t *testing.T) {
	path, F := testFile(t, 600)
	r := newFakeReplica()
	r.delay = reverseDelay(10)

	var mu sync.Mutex
	var logs []string
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	done := make(chan error, 2)
	for i := 0; i < 2; i++ {
		cfg := Config{DB: path, Addr: "fake:1", Database: "fake", Batch: 64, Window: 10, RecordEvery: time.Hour,
			Poll: 5 * time.Millisecond, LockPath: filepath.Join(t.TempDir(), fmt.Sprintf("race-%d.lock", i)),
			Logf: func(format string, a ...any) {
				mu.Lock()
				logs = append(logs, fmt.Sprintf("[%d] ", i)+fmt.Sprintf(format, a...))
				mu.Unlock()
			},
			dial: func(context.Context, *Config) (conn, error) { return r, nil }}
		go func() { done <- Run(ctx, cfg) }()
	}
	start := time.Now()
	for {
		st, _ := r.CurrentState(ctx)
		if st.TxID == F {
			break
		}
		// One back-off round of the old code is 1 s or more; the whole
		// catch-up takes well under that without one.
		if time.Since(start) > 5*time.Second {
			mu.Lock()
			t.Fatalf("replica at tx %d of %d after 5s; log:\n%s", st.TxID, F, strings.Join(logs, "\n"))
		}
		time.Sleep(5 * time.Millisecond)
	}
	elapsed := time.Since(start)
	time.Sleep(100 * time.Millisecond)
	cancel()
	for i := 0; i < 2; i++ {
		if err := <-done; err != nil {
			t.Fatalf("Run: %v", err)
		}
	}
	mu.Lock()
	all := strings.Join(logs, "\n")
	mu.Unlock()
	if strings.Contains(all, "FREEZE") || strings.Contains(all, "error:") {
		t.Fatalf("a race was treated as a failure:\n%s", all)
	}
	if uint64(len(r.committed)) != F {
		t.Fatalf("%d commits for %d transactions", len(r.committed), F)
	}
	if !strings.Contains(all, "races with another sender") {
		t.Fatalf("no race happened, the test proves nothing:\n%s", all)
	}
	t.Logf("caught up %d tx with two senders in %s", F, elapsed.Round(time.Millisecond))
}

func TestRetryDelay(t *testing.T) {
	want := []time.Duration{1, 2, 4, 8, 16, 30, 30}
	var b time.Duration
	for i, w := range want {
		var d time.Duration
		b, d = retryDelay(b, false)
		if b != w*time.Second || d < b/2 || d > b {
			t.Fatalf("round %d: back-off %s sleep %s, want %ds with sleep in [%s, %s]", i, b, d, w, b/2, b)
		}
	}
	if b, _ = retryDelay(b, true); b != time.Second {
		t.Fatalf("after progress: %s, want 1s", b)
	}
	seen := map[time.Duration]bool{}
	for i := 0; i < 50; i++ {
		_, d := retryDelay(8*time.Second, false)
		seen[d] = true
	}
	if len(seen) < 10 {
		t.Fatalf("sleeps not jittered: %d distinct values in 50", len(seen))
	}
}

// Plan-change 54: the read transaction of a batch ends after BatchTime with
// at least one transaction. With BatchTime 1 ns every batch holds one
// transaction (so at most one call is in flight despite the window), and
// the replica still ends equal to the file, in order, nothing sent twice.
func TestRunBatchTimeCapsBatch(t *testing.T) {
	path, F := testFile(t, 40)
	r := newFakeReplica()
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	cfg := Config{DB: path, Addr: "fake:1", Database: "fake", Batch: 50, BatchTime: time.Nanosecond, Window: 10,
		RecordEvery: time.Hour, dial: func(context.Context, *Config) (conn, error) { return r, nil }}
	done := make(chan error, 1)
	go func() { done <- Run(ctx, cfg) }()
	deadline := time.Now().Add(30 * time.Second)
	for {
		st, _ := r.CurrentState(ctx)
		if st.TxID == F {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("replica at tx %d of %d after 30s", st.TxID, F)
		}
		time.Sleep(10 * time.Millisecond)
	}
	cancel()
	if err := <-done; err != nil {
		t.Fatalf("Run: %v", err)
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.maxInflight != 1 {
		t.Fatalf("max calls in flight %d, want 1 (one transaction per batch)", r.maxInflight)
	}
	if uint64(len(r.committed)) != F {
		t.Fatalf("%d commits for %d transactions", len(r.committed), F)
	}
	for i, id := range r.committed {
		if id != uint64(i+1) {
			t.Fatalf("commit order %v", r.committed)
		}
	}
}
