// SPDX-License-Identifier: AGPL-3.0-only

// Package shipper follows an immu-sqlite file and replicates every committed
// transaction to an immudb replica database, one replicateTx call per
// transaction (docs/decisions/phase3-4.md sections 1 to 4), with up to
// Config.Window calls in flight for consecutive transactions.
package shipper

import (
	"bytes"
	"context"
	"crypto/ecdsa"
	"crypto/sha256"
	"errors"
	"fmt"
	"math/rand/v2"
	"os"
	"strings"
	"syscall"
	"time"

	"immu-sqlite/ship/wire"
)

type Config struct {
	DB          string // SQLite file
	Addr        string // host:port
	Database    string // immudb replica database
	User        string
	Password    string
	TLS         bool
	CA          string
	ServerKey   *ecdsa.PublicKey // nil: signatures not checked
	Poll        time.Duration
	Batch       int
	BatchTime   time.Duration // the read transaction ends after this, with at least one transaction exported
	Window      int           // concurrent replicateTx calls, 1..MaxWindow
	RecordEvery time.Duration
	LockPath    string // default <DB>.immu-ship.lock
	Logf        func(format string, a ...any)

	// dial replaces the gRPC connection in tests (nil: dialWire).
	dial func(ctx context.Context, cfg *Config) (conn, error)
}

// MaxWindow bounds Config.Window. The replica refuses a transaction whose
// id is more than its maxActiveTransactions (immudb default 1000) above
// its last precommitted one, so the window must not exceed that setting.
const MaxWindow = 1000

// DefaultBatchTime bounds the read transaction of one batch. While it is
// open SQLite cannot restart the WAL: reads of 300 ms with 50 ms between
// them made most RESTART checkpoints give up and let the WAL grow to 2 GB
// under sustained writes; reads of 30 ms did not (plan-change 54,
// docs/bench-results.md).
const DefaultBatchTime = 25 * time.Millisecond

// SummaryEvery is the interval of the steady-state progress log line.
const SummaryEvery = 10 * time.Second

func (c *Config) defaults() {
	if c.Poll <= 0 {
		c.Poll = 10 * time.Millisecond
	}
	if c.Window <= 0 {
		c.Window = 10
	}
	if c.Window > MaxWindow {
		c.Window = MaxWindow
	}
	if c.Batch <= 0 {
		c.Batch = 256
	}
	if c.BatchTime <= 0 {
		c.BatchTime = DefaultBatchTime
	}
	if c.RecordEvery <= 0 {
		c.RecordEvery = 10 * time.Second
	}
	if c.LockPath == "" {
		c.LockPath = c.DB + ".immu-ship.lock"
	}
	if c.Logf == nil {
		c.Logf = func(string, ...any) {}
	}
}

// Anchor names the replica in _immu_states.
func (c *Config) Anchor() string { return "immudb://" + c.Addr + "/" + c.Database }

// FatalError stops the shipper; everything else is retried with back-off.
type FatalError struct{ Msg string }

func (e *FatalError) Error() string { return e.Msg }

func fatalf(format string, a ...any) error { return &FatalError{fmt.Sprintf(format, a...)} }

// state is a replica head that was compared equal to the file.
type state struct {
	tx  uint64
	alh []byte
	sig []byte
	key []byte // signer's public key, if signed
}

// conn is what the shipper needs from one replica session (wire.Client).
// Its methods may be called concurrently, except Close and CloseSession.
type conn interface {
	CurrentState(ctx context.Context) (*wire.ImmutableState, error)
	DatabaseSettings(ctx context.Context) (*wire.DatabaseSettingsResponse, error)
	ReplicateTx(ctx context.Context, export []byte) (*wire.TxHeader, error)
	KeepAlive(ctx context.Context) error
	CloseSession(ctx context.Context) error
	Close() error
}

type shipper struct {
	cfg  Config
	f    *file
	c    conn
	stop chan struct{}

	checked     uint64 // _immu_states rows up to this tx id were checked
	confirmed   state  // last replica head equal to the file
	recorded    uint64 // last tx id this process recorded
	lastRecord  time.Time
	frozenShown bool

	// Progress log: one summary line at most every SummaryEvery.
	fresh       bool   // connected, first comparison not logged yet
	shipped     uint64 // transactions confirmed by this process
	sumShipped  uint64 // s.shipped at the last summary
	sumAt       time.Time
	replicaHead uint64 // last replica head seen or confirmed
	fileHead    uint64 // file head at the last comparison

	// Races with another sender (library use with separate lock files):
	// raced is set by step when the replica answered "tx already committed",
	// raceHead is the replica head at the previous race, races counts them.
	raced    bool
	raceHead uint64
	races    uint64
	stalled  int // races in a row without the replica head advancing
	stepped  int // transactions confirmed by the last step, even if it failed
}

// maxStalledRaces is how many races in a row without visible progress are
// retried after a short pause before the full back-off applies.
const maxStalledRaces = 5

// errAlreadyCommitted reports immudb's ErrTxAlreadyCommitted ("tx already
// committed", embedded/store/immustore.go): the replica already has that
// transaction, committed by another sender. Not a failure: the next
// comparison checks the replica's head against the file's Alh.
func errAlreadyCommitted(err error) bool {
	return err != nil && strings.Contains(err.Error(), "tx already committed")
}

// retryDelay is the next back-off: doubled from 1 s up to 30 s, reset to
// 1 s when the failed step still confirmed transactions, and drawn at
// random from [d/2, d] so that senders that failed together do not wake
// together (the ship-e2e livelock, docs/phase3-results.md).
func retryDelay(prev time.Duration, progressed bool) (next, sleep time.Duration) {
	if progressed {
		prev = 0
	}
	next = min(max(2*prev, time.Second), 30*time.Second)
	return next, next/2 + rand.N(next/2+1)
}

// Lock takes the advisory one-shipper-per-file lock.
func Lock(path string) (*os.File, error) {
	lf, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR, 0o600)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(lf.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		lf.Close()
		return nil, fmt.Errorf("another immu-ship holds %s: %w", path, err)
	}
	return lf, nil
}

// Run ships until ctx is cancelled (clean shutdown: returns nil) or a
// FatalError.
func Run(ctx context.Context, cfg Config) error {
	cfg.defaults()
	lf, err := Lock(cfg.LockPath)
	if err != nil {
		return &FatalError{err.Error()}
	}
	defer lf.Close()

	f, err := openFile(ctx, cfg.DB)
	if err != nil {
		return &FatalError{err.Error()}
	}
	defer f.close()
	s := &shipper{cfg: cfg, f: f, stop: make(chan struct{}), sumAt: time.Now()}
	stop := s.stop // s.stop is replaced at shutdown
	go func() { <-ctx.Done(); close(stop) }()

	// The first connection must succeed with valid settings, so a wrong
	// address, password or replica is reported at once.
	if err := s.connect(ctx); err != nil {
		var fe *FatalError
		if errors.As(err, &fe) {
			return err
		}
		return fatalf("connect to %s: %v", cfg.Addr, err)
	}
	defer s.disconnect()

	backoff := time.Duration(0)
	lastDV := int64(-1)
	more := true // run a step at start
	for {
		if more {
			var err error
			more, err = s.step(ctx)
			if ctx.Err() != nil {
				break
			}
			if err != nil {
				var fe *FatalError
				if errors.As(err, &fe) {
					s.recordConfirmed()
					return err
				}
				var d time.Duration
				backoff, d = retryDelay(backoff, s.stepped > 0)
				cfg.Logf("error: %v (retry in %s)", err, d.Round(time.Millisecond))
				s.disconnect()
				if !sleep(ctx, d) {
					break
				}
				more = true
				continue
			}
			if s.raced {
				// Another sender is ahead: compare again at once while the
				// replica's head keeps advancing. The replica may answer
				// "already committed" before CurrentState shows that commit,
				// so a race without visible progress first waits a short
				// random pause; only after maxStalledRaces of those in a row
				// does it count as a failure with the full back-off.
				s.raced = false
				if s.replicaHead > s.raceHead {
					s.raceHead, s.stalled = s.replicaHead, 0
					backoff = 0
					more = true
					continue
				}
				if s.stalled++; s.stalled <= maxStalledRaces {
					if !sleep(ctx, 10*time.Millisecond+rand.N(40*time.Millisecond)) {
						break
					}
					more = true
					continue
				}
				s.stalled = 0
				var d time.Duration
				backoff, d = retryDelay(backoff, false)
				cfg.Logf("error: replica reports tx already committed but stayed at tx %d (retry in %s)", s.replicaHead, d.Round(time.Millisecond))
				s.disconnect()
				if !sleep(ctx, d) {
					break
				}
				more = true
				continue
			}
			backoff = 0
			s.summary(false)
			if more {
				continue
			}
		}
		if !sleep(ctx, cfg.Poll) {
			break
		}
		dv, err := f.db.DataVersion()
		if err != nil {
			return fatalf("data_version: %v", err)
		}
		if dv != lastDV {
			lastDV, more = dv, true
		}
		if s.confirmed.tx > s.recorded && time.Since(s.lastRecord) >= cfg.RecordEvery {
			s.recordConfirmed()
		}
	}
	// Clean shutdown: record the last acknowledged head; a fresh channel, closed
	// after 10 s so a file that stays busy cannot hold the shutdown.
	last := make(chan struct{})
	s.stop = last
	defer time.AfterFunc(10*time.Second, func() { close(last) }).Stop()
	s.recordConfirmed()
	s.summary(true)
	return nil
}

func sleep(ctx context.Context, d time.Duration) bool {
	t := time.NewTimer(d)
	defer t.Stop()
	select {
	case <-ctx.Done():
		return false
	case <-t.C:
		return true
	}
}

func (s *shipper) connect(ctx context.Context) error {
	if s.c != nil {
		return nil
	}
	dial := s.cfg.dial
	if dial == nil {
		dial = dialWire
	}
	cctx, cancel := context.WithTimeout(ctx, 30*time.Second)
	defer cancel()
	c, err := dial(cctx, &s.cfg)
	if err != nil {
		return err
	}
	if err := s.checkSettings(cctx, c); err != nil {
		c.CloseSession(cctx)
		c.Close()
		return err
	}
	s.c = c
	s.fresh = true
	go keepAlive(ctx, c, s.cfg.Logf)
	return nil
}

// dialWire opens a gRPC connection and an immudb session.
func dialWire(ctx context.Context, cfg *Config) (conn, error) {
	c, err := wire.Dial(cfg.Addr, cfg.TLS, cfg.CA)
	if err != nil {
		return nil, err
	}
	if err := c.OpenSession(ctx, []byte(cfg.User), []byte(cfg.Password), cfg.Database); err != nil {
		c.Close()
		return nil, err
	}
	return c, nil
}

func keepAlive(ctx context.Context, c conn, logf func(string, ...any)) {
	t := time.NewTicker(60 * time.Second)
	defer t.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-t.C:
			if err := c.KeepAlive(ctx); err != nil {
				logf("keepalive: %v", err)
				return // the connection is closed or replaced
			}
		}
	}
}

func (s *shipper) disconnect() {
	if s.c == nil {
		return
	}
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	s.c.CloseSession(ctx)
	s.c.Close()
	s.c = nil
}

func (s *shipper) checkSettings(ctx context.Context, c conn) error {
	st, err := c.DatabaseSettings(ctx)
	if err != nil {
		return err
	}
	if st.Replica == nil || !*st.Replica {
		return fatalf("database %q is not a replica (create it with replica=true)", s.cfg.Database)
	}
	if st.PrimaryHost != nil && *st.PrimaryHost != "" {
		return fatalf("database %q replicates from %s; immu-ship needs a replica without primaryHost", s.cfg.Database, *st.PrimaryHost)
	}
	for _, l := range []struct {
		name, meta string
		have       *uint32
	}{
		{"maxTxEntries", "max_entries", st.MaxTxEntries},
		{"maxKeyLen", "max_key_len", st.MaxKeyLen},
		{"maxValueLen", "max_value_len", st.MaxValueLen},
	} {
		want, err := s.f.metaInt(l.meta)
		if err != nil {
			return fatalf("_immu_meta %s: %v", l.meta, err)
		}
		if l.have == nil {
			return fatalf("server did not report setting %s", l.name)
		}
		if int64(*l.have) < want {
			return fatalf("replica setting %s = %d is below the file's %s = %d", l.name, *l.have, l.meta, want)
		}
	}
	return nil
}

// step is one comparison and at most one batch. more is true when there is
// (probably) more to ship right away.
func (s *shipper) step(ctx context.Context) (more bool, err error) {
	s.stepped = 0
	if frozen, reason, err := s.f.frozen(); err != nil {
		return false, err
	} else if frozen {
		if !s.frozenShown {
			s.cfg.Logf("file is frozen: %s; nothing is shipped (see immu-ship status / unfreeze)", reason)
			s.frozenShown = true
		}
		return false, nil
	}
	if s.frozenShown {
		s.cfg.Logf("file is no longer frozen; shipping resumes")
		s.frozenShown = false
	}
	if err := s.connect(ctx); err != nil {
		return false, err
	}
	st, err := s.c.CurrentState(ctx)
	if err != nil {
		return false, err
	}
	var key []byte
	if s.cfg.ServerKey != nil {
		if err := wire.VerifyState(st, s.cfg.Database, s.cfg.ServerKey); err != nil {
			return false, fatalf("replica state at tx %d: %v", st.TxID, err)
		}
	}
	if st.Signature != nil {
		key = st.Signature.PublicKey
	}

	var act Action
	var batch []item
	var F uint64
	var alhF []byte
	err = s.f.readTx(func() error {
		var err error
		if F, alhF, err = s.f.head(); err != nil {
			return err
		}
		fx := Facts{R: st.TxID, AlhR: st.TxHash, F: F}
		if fx.Contradicted, s.checked, err = s.f.contradicted(s.checked, F); err != nil {
			return err
		}
		if fx.MaxRecorded, err = s.f.maxRecorded(s.cfg.Anchor()); err != nil {
			return err
		}
		if fx.R > 0 && fx.R <= F {
			if fx.R == F {
				fx.FileAlhR = alhF
			} else if fx.FileAlhR, err = s.f.txAlh(fx.R); err != nil {
				return err
			}
		}
		act = Decide(fx)
		if act.Kind != Ship {
			return nil
		}
		began := time.Now()
		for t := act.From; t <= F && t < act.From+uint64(s.cfg.Batch); t++ {
			if len(batch) > 0 && time.Since(began) >= s.cfg.BatchTime {
				break // the rest goes in the next batch, after the read transaction ended
			}
			alh := alhF
			if t != F {
				if alh, err = s.f.txAlh(t); err != nil {
					return err
				}
			}
			ex, err := s.f.exportTx(t)
			if err != nil {
				return err
			}
			batch = append(batch, item{t, alh, ex})
		}
		return nil
	})
	if err != nil {
		return false, err
	}
	s.fileHead = F
	if st.TxID > s.replicaHead || s.fresh {
		s.replicaHead = st.TxID
	}
	if s.fresh {
		s.fresh = false
		s.cfg.Logf("connected to %s: replica at tx %d, file head tx %d", s.cfg.Anchor(), st.TxID, F)
	}

	switch act.Kind {
	case Stop:
		return false, &FatalError{act.Reason}
	case Freeze:
		s.recordConfirmed()
		// The reason carries the head that unfreeze --accept needs;
		// ledgered writes fail from now on, so it stays current.
		reason := fmt.Sprintf("%s [file head tx %d alh %x]", act.Reason, F, alhF)
		s.cfg.Logf("FREEZE: %s", reason)
		if err := s.f.freeze(s.stop, reason); err != nil {
			return false, fmt.Errorf("freeze: %w", err)
		}
		return false, nil
	}

	if st.TxID > 0 {
		s.confirmed = state{tx: st.TxID, alh: st.TxHash, key: key}
		if st.Signature != nil {
			s.confirmed.sig = st.Signature.Signature
		}
	}
	if len(batch) == 0 {
		// In sync: record now if this is the first state or the interval passed.
		if s.confirmed.tx > s.recorded && time.Since(s.lastRecord) >= s.cfg.RecordEvery {
			s.recordConfirmed()
		}
		return false, nil
	}
	n, top, err := replicate(ctx, s.c, batch, s.cfg.Window)
	s.stepped = n
	s.shipped += uint64(n)
	if top > s.replicaHead {
		s.replicaHead = top
	}
	if errAlreadyCommitted(err) {
		// Another sender committed part of this batch. The batch ended
		// after every call in flight returned; the next comparison (from
		// CurrentState, with the Alh check) decides what to send.
		s.raced = true
		s.races++
		return true, nil
	}
	if err != nil {
		// Any other error ends the batch after every call in flight has
		// returned; the next comparison decides.
		return false, err
	}
	return true, nil // compare again: records the state, or ships the next batch
}

// item is one exported transaction and the file's Alh for it.
type item struct {
	tx     uint64
	alh    []byte
	export []byte
}

// replicate sends batch (consecutive transactions, in order) with at most
// window replicateTx calls in flight; calls are started in tx order and the
// replica commits them in tx order (it waits for hdr.ID-1 to precommit), but
// they may return in any order. Every returned header is checked against
// the file's Alh for its tx. On the first error no further call is started,
// the calls in flight are cancelled, and replicate returns only after all
// of them have returned. n is the number of transactions confirmed, top the
// highest of them; with a nil error n = len(batch).
func replicate(ctx context.Context, c conn, batch []item, window int) (n int, top uint64, err error) {
	if window < 1 {
		window = 1
	}
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	type result struct {
		tx  uint64
		err error
	}
	res := make(chan result, len(batch)) // never blocks a sender
	next, inflight := 0, 0
	for next < len(batch) || inflight > 0 {
		for err == nil && next < len(batch) && inflight < window {
			it := batch[next]
			go func() { res <- result{it.tx, replicateOne(ctx, c, it)} }()
			next++
			inflight++
		}
		if inflight == 0 {
			break // stopped by an error, nothing left to drain
		}
		r := <-res
		inflight--
		if r.err != nil {
			if err == nil {
				err = r.err // the first error is the cause; later ones are mostly "context canceled"
				cancel()
			}
			continue
		}
		n++
		top = max(top, r.tx)
	}
	return n, top, err
}

func replicateOne(ctx context.Context, c conn, it item) error {
	h, err := c.ReplicateTx(ctx, it.export)
	if err != nil {
		return fmt.Errorf("replicateTx %d: %w", it.tx, err)
	}
	alh, err := wire.Alh(h)
	if err != nil {
		return fmt.Errorf("replicateTx %d: %w", it.tx, err)
	}
	if h.ID != it.tx || !bytes.Equal(alh[:], it.alh) {
		return fmt.Errorf("replicateTx %d: replica committed tx %d with Alh %x, file has %x", it.tx, h.ID, alh, it.alh)
	}
	return nil
}

// summary logs progress at most every SummaryEvery, and only when something
// was shipped since the last line (final: at shutdown, if anything was).
func (s *shipper) summary(final bool) {
	d := time.Since(s.sumAt)
	k := s.shipped - s.sumShipped
	if k == 0 || (!final && d < SummaryEvery) {
		return
	}
	lag := uint64(0)
	if s.fileHead > s.replicaHead {
		lag = s.fileHead - s.replicaHead
	}
	raced := ""
	if s.races > 0 {
		raced = fmt.Sprintf("; %d races with another sender", s.races)
	}
	s.cfg.Logf("shipped %d tx in %.1fs (%.1f tx/s, %d total); replica head tx %d, file head tx %d, lag %d tx%s",
		k, d.Seconds(), float64(k)/d.Seconds(), s.shipped, s.replicaHead, s.fileHead, lag, raced)
	s.sumShipped, s.sumAt = s.shipped, time.Now()
}

// recordConfirmed writes the last confirmed replica head to _immu_states.
// It was compared equal to the file, so a refusal means the file changed
// under the shipper; it is logged and the next comparison decides.
func (s *shipper) recordConfirmed() {
	c := s.confirmed
	if c.tx == 0 || c.tx <= s.recorded {
		return
	}
	anchor := s.cfg.Anchor()
	if len(c.sig) > 0 && len(c.key) > 0 {
		h := sha256.Sum256(c.key)
		anchor += fmt.Sprintf("#key=%x", h[:8])
	}
	if err := s.f.recordState(s.stop, c, anchor); err != nil {
		s.cfg.Logf("record state tx %d: %v", c.tx, err)
		return
	}
	s.recorded, s.lastRecord = c.tx, time.Now()
}
