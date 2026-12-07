// SPDX-License-Identifier: AGPL-3.0-only

package main

import (
	"bufio"
	"bytes"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
)

const (
	// windowLines is how many unmatched oracle lines a writer keeps in
	// memory while it looks for the line of each transaction.
	windowLines = 64
	// graceNs is how long after the snapshot began a commit may still be
	// without its oracle line. soakd writes the line right after COMMIT
	// returns, so a longer gap is a lost line, not a race with the run.
	graceNs = 5_000_000_000
	keySep  = "\x1f" // between table and key in a canonical key
	setSep  = "\x1e" // between the keys of one transaction
)

// violation is one failed rule. Writer is -1 when no writer applies.
type violation struct {
	Kind   string `json:"kind"`
	Writer int64  `json:"writer"`
	TxID   int64  `json:"tx_id,omitempty"`
	Seq    int64  `json:"seq,omitempty"`
	Table  string `json:"table,omitempty"`
	PK     string `json:"pk,omitempty"`
	Detail string `json:"detail"`
}

type logOp struct {
	kind byte   // i, u or d
	hash string // lower-case hex SHA-256 of the rendered row
}

// oline is one parsed oracle line. keys are sorted canonical keys
// (table, key); ops are aligned with them and hold the final op per key.
type oline struct {
	seq, t int64
	keys   []string
	ops    []logOp
	kset   string
}

// txRec is one immudb transaction of one writer, with the rendered hash of
// the final state of each key.
type txRec struct {
	id, ts  int64
	keys    []string
	hashes  []string
	deleted []bool
	kset    string
}

type allowedRec struct {
	Writer  int64 `json:"writer"`
	TxID    int64 `json:"tx_id"`
	TxTs    int64 `json:"tx_ts"`
	Restart int64 `json:"restart_t"`
}

type writerStats struct {
	OracleLines     int `json:"oracle_lines"`
	ImmudbTxs       int `json:"immudb_txs"`
	Matched         int `json:"matched"`
	OrderInverted   int `json:"order_inverted"`
	UnloggedAllowed int `json:"unlogged_allowed"`
	InFlight        int `json:"in_flight"`
	AfterSnapshot   int `json:"after_snapshot"`
	Violations      int `json:"violations"`
}

type writer struct {
	id      int64
	path    string
	f       *os.File
	r       *bufio.Reader
	pending []byte // an incomplete last line, kept until its newline arrives
	lastSeq int64
	win     []*oline
	lost    map[string][]*oline // skipped lines, by key set, not yet matched
	used    map[int]bool        // restarts already charged to this writer
	stats   writerStats
}

type group struct {
	id, ts, n int64
	entries   []entry
}

type entry struct {
	key     []byte
	val     []byte
	deleted bool
}

type checker struct {
	dir       string
	cat       *catalog
	snapStart int64 // ns, taken before the snapshot was copied
	restarts  []int64
	writers   map[int64]*writer
	viol      []violation
	allowed   []allowedRec
	txTotal   int
	catalogTx int
	emptyTx   int
	items     []item
	buf       []byte
}

func newChecker(dir string, cat *catalog, snapStart int64) *checker {
	return &checker{dir: dir, cat: cat, snapStart: snapStart, writers: map[int64]*writer{}}
}

func (c *checker) v(kind string, w int64, tx, seq int64, table, pk, detail string) {
	c.viol = append(c.viol, violation{Kind: kind, Writer: w, TxID: tx, Seq: seq, Table: table, PK: pk, Detail: detail})
	if ws := c.writers[w]; ws != nil {
		ws.stats.Violations++
	}
}

// openWriters opens every oracle-<w>.jsonl in dir. A writer without a file
// has no lines, so each of its transactions is unlogged.
func (c *checker) openWriters() error {
	paths, err := filepath.Glob(filepath.Join(c.dir, "oracle-*.jsonl"))
	if err != nil {
		return err
	}
	for _, p := range paths {
		name := strings.TrimSuffix(strings.TrimPrefix(filepath.Base(p), "oracle-"), ".jsonl")
		w, err := strconv.ParseInt(name, 10, 64)
		if err != nil || w < 0 {
			return fmt.Errorf("oracle file %s: writer id is not a number", p)
		}
		if _, err := c.writerFor(w); err != nil {
			return err
		}
	}
	return nil
}

func (c *checker) writerFor(id int64) (*writer, error) {
	if w := c.writers[id]; w != nil {
		return w, nil
	}
	w := &writer{id: id, path: filepath.Join(c.dir, fmt.Sprintf("oracle-%d.jsonl", id)),
		lost: map[string][]*oline{}, used: map[int]bool{}}
	f, err := os.Open(w.path)
	switch {
	case err == nil:
		w.f = f
		w.r = bufio.NewReaderSize(f, 1<<16)
	case os.IsNotExist(err):
	default:
		return nil, err
	}
	c.writers[id] = w
	return w, nil
}

// readEvents loads the soakd restarts from events.jsonl. An absent file means
// no restarts: zero tolerance for unlogged commits.
func (c *checker) readEvents() (present bool, err error) {
	b, err := os.ReadFile(filepath.Join(c.dir, "events.jsonl"))
	if os.IsNotExist(err) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	lines := bytes.Split(b, []byte("\n"))
	for i, l := range lines {
		if len(bytes.TrimSpace(l)) == 0 {
			continue
		}
		last := i == len(lines)-1 // no newline: possibly still being written
		var ev struct {
			T      json.Number `json:"t"`
			Event  string      `json:"event"`
			Target string      `json:"target"`
		}
		dec := json.NewDecoder(bytes.NewReader(l))
		dec.UseNumber()
		if err := dec.Decode(&ev); err != nil {
			if last {
				continue
			}
			return true, fmt.Errorf("events.jsonl line %d: %v", i+1, err)
		}
		if ev.Event != "restart" || ev.Target != "soakd" {
			continue
		}
		t, err := ev.T.Int64()
		if err != nil {
			return true, fmt.Errorf("events.jsonl line %d: t: %v", i+1, err)
		}
		c.restarts = append(c.restarts, t)
	}
	sort.Slice(c.restarts, func(i, j int) bool { return c.restarts[i] < c.restarts[j] })
	return true, nil
}

// parseLine decodes one oracle line. A key is table + keySep + pk, where pk is
// a decimal integer or a string.
func parseLine(b []byte) (int64, *oline, error) {
	dec := json.NewDecoder(bytes.NewReader(b))
	dec.UseNumber()
	var raw struct {
		Conn json.Number `json:"conn"`
		Seq  json.Number `json:"seq"`
		T    json.Number `json:"t"`
		Ops  [][]any     `json:"ops"`
	}
	if err := dec.Decode(&raw); err != nil {
		return 0, nil, err
	}
	conn, err := raw.Conn.Int64()
	if err != nil {
		return 0, nil, fmt.Errorf("conn: %v", err)
	}
	ln := &oline{}
	if ln.seq, err = raw.Seq.Int64(); err != nil {
		return 0, nil, fmt.Errorf("seq: %v", err)
	}
	if ln.t, err = raw.T.Int64(); err != nil {
		return 0, nil, fmt.Errorf("t: %v", err)
	}
	final := map[string]logOp{}
	for _, op := range raw.Ops {
		if len(op) != 4 {
			return 0, nil, errors.New("op does not have four fields")
		}
		table, ok := op[0].(string)
		if !ok {
			return 0, nil, errors.New("op table is not a string")
		}
		var pk string
		switch v := op[1].(type) {
		case json.Number:
			n, err := v.Int64()
			if err != nil {
				return 0, nil, fmt.Errorf("op pk: %v", err)
			}
			pk = strconv.FormatInt(n, 10)
		case string:
			pk = v
		default:
			return 0, nil, errors.New("op pk is neither a number nor a string")
		}
		kind, ok1 := op[2].(string)
		hash, ok2 := op[3].(string)
		if !ok1 || len(kind) != 1 || !strings.ContainsAny(kind, "iud") {
			return 0, nil, errors.New("op kind must be i, u or d")
		}
		if !ok2 || len(hash) != 64 || strings.ToLower(hash) != hash {
			return 0, nil, errors.New("op hash must be 64 lower-case hex digits")
		}
		if _, err := hex.DecodeString(hash); err != nil {
			return 0, nil, errors.New("op hash is not hex")
		}
		final[table+keySep+pk] = logOp{kind: kind[0], hash: hash}
	}
	for k := range final {
		ln.keys = append(ln.keys, k)
	}
	sort.Strings(ln.keys)
	ln.ops = make([]logOp, len(ln.keys))
	for i, k := range ln.keys {
		ln.ops[i] = final[k]
	}
	ln.kset = strings.Join(ln.keys, setSep)
	return conn, ln, nil
}

// fill reads complete lines until the window holds limit lines or the file
// ends. A partial last line stays in pending: soakd may still be writing it.
func (c *checker) fill(w *writer, limit int) error {
	if w.r == nil {
		return nil
	}
	for len(w.win) < limit {
		chunk, err := w.r.ReadBytes('\n')
		w.pending = append(w.pending, chunk...)
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return err
		}
		raw := w.pending
		w.pending = nil
		line := bytes.TrimSuffix(raw, []byte("\n"))
		if len(bytes.TrimSpace(line)) == 0 {
			continue
		}
		conn, ln, err := parseLine(line)
		if err != nil {
			c.v("malformed_line", w.id, 0, 0, "", "", fmt.Sprintf("%s: %v", w.path, err))
			continue
		}
		w.stats.OracleLines++
		if conn != w.id {
			c.v("conn", w.id, 0, ln.seq, "", "", fmt.Sprintf("line of connection %d in the file of writer %d", conn, w.id))
		}
		if ln.seq != w.lastSeq+1 {
			c.v("seq_gap", w.id, 0, ln.seq, "", "", fmt.Sprintf("expected seq %d, found %d (lines missing or reordered)", w.lastSeq+1, ln.seq))
		}
		w.lastSeq = ln.seq
		w.win = append(w.win, ln)
	}
	return nil
}

// allowUnlogged reports whether an immudb transaction with no oracle line is
// one a soakd crash can explain: a restart at or after its commit, before the
// writer's next logged line, and not already charged to this writer.
func (c *checker) allowUnlogged(w *writer, ts int64, head *oline) (allowedRec, bool) {
	start := ts * 1_000_000_000
	i := sort.Search(len(c.restarts), func(k int) bool { return c.restarts[k] >= start })
	for ; i < len(c.restarts); i++ {
		if w.used[i] {
			continue
		}
		if head != nil && c.restarts[i] >= head.t {
			return allowedRec{}, false
		}
		w.used[i] = true
		return allowedRec{Writer: w.id, TxTs: ts, Restart: c.restarts[i]}, true
	}
	return allowedRec{}, false
}

func splitKey(k string) (string, string) {
	t, pk, _ := strings.Cut(k, keySep)
	return t, pk
}

// compare checks the final state of each key of a matched transaction against
// the logged hash and kind. The key sets are equal, so the slices align.
func (c *checker) compare(w *writer, tx *txRec, ln *oline) {
	for i, k := range ln.keys {
		table, pk := splitKey(k)
		if ln.ops[i].hash != tx.hashes[i] {
			c.v("row_hash", w.id, tx.id, ln.seq, table, pk,
				fmt.Sprintf("logged hash %s, ledger row renders to %s", ln.ops[i].hash, tx.hashes[i]))
		}
		if (ln.ops[i].kind == 'd') != tx.deleted[i] {
			c.v("delete_flag", w.id, tx.id, ln.seq, table, pk,
				fmt.Sprintf("logged op %c, ledger entry deleted=%v", ln.ops[i].kind, tx.deleted[i]))
		}
	}
}

// handle matches one immudb transaction against its writer's oracle lines.
func (c *checker) handle(w *writer, tx *txRec) error {
	w.stats.ImmudbTxs++
	if err := c.fill(w, windowLines); err != nil {
		return err
	}
	idx := -1
	for i, ln := range w.win {
		if ln.kset == tx.kset {
			idx = i
			break
		}
	}
	if idx >= 0 {
		// Lines before idx did not match this transaction. Keep them as
		// lost: if their transaction shows up later it is an order
		// inversion, and if it never does it is a lost commit.
		for _, skipped := range w.win[:idx] {
			w.lost[skipped.kset] = append(w.lost[skipped.kset], skipped)
		}
		ln := w.win[idx]
		w.win = w.win[idx+1:]
		w.stats.Matched++
		c.compare(w, tx, ln)
		return nil
	}
	if pend := w.lost[tx.kset]; len(pend) > 0 {
		ln := pend[0]
		if len(pend) == 1 {
			delete(w.lost, tx.kset)
		} else {
			w.lost[tx.kset] = pend[1:]
		}
		w.stats.OrderInverted++
		c.v("order", w.id, tx.id, ln.seq, "", "", fmt.Sprintf(
			"seq %d was passed over by later transactions and committed after them: the writer's commit order differs from its seq order", ln.seq))
		c.compare(w, tx, ln)
		return nil
	}
	var head *oline
	if len(w.win) > 0 {
		head = w.win[0]
	}
	if rec, ok := c.allowUnlogged(w, tx.ts, head); ok {
		w.stats.UnloggedAllowed++
		c.allowed = append(c.allowed, rec)
		return nil
	}
	if tx.ts*1_000_000_000 >= c.snapStart-graceNs {
		w.stats.InFlight++
		return nil
	}
	c.v("unlogged_tx", w.id, tx.id, 0, "", "", fmt.Sprintf(
		"immudb tx %d (%d keys, ts %d) has no oracle line, and no soakd restart allows it", tx.id, len(tx.keys), tx.ts))
	return nil
}

// finish reads the rest of every oracle file and classifies what is still
// unmatched: a line whose commit is older than the snapshot is a lost commit.
func (c *checker) finish() error {
	for _, w := range c.writers {
		if err := c.fill(w, int(^uint(0)>>1)); err != nil {
			return err
		}
		var rest []*oline
		rest = append(rest, w.win...)
		for _, l := range w.lost {
			rest = append(rest, l...)
		}
		sort.Slice(rest, func(i, j int) bool { return rest[i].seq < rest[j].seq })
		for _, ln := range rest {
			if ln.t <= c.snapStart-graceNs {
				c.v("lost_commit", w.id, 0, ln.seq, "", "", fmt.Sprintf(
					"oracle seq %d (t %d) has no immudb transaction in the snapshot", ln.seq, ln.t))
			} else {
				w.stats.AfterSnapshot++
			}
		}
		w.win, w.lost = nil, nil
	}
	return nil
}

// ownerOf returns the writer that owns an INTEGER key (w+1)<<40 | n, or -1.
func ownerOf(pk int64) int64 {
	if pk < 1<<40 {
		return -1
	}
	return (pk >> 40) - 1
}

// processTx classifies one immudb transaction and routes it to its writer.
func (c *checker) processTx(g *group) error {
	c.txTotal++
	if int64(len(g.entries)) != g.n {
		c.v("tx_entries", -1, g.id, 0, "", "", fmt.Sprintf("_immu_tx.n_entries %d, %d entries stored", g.n, len(g.entries)))
	}
	var nrow, ncat int
	for _, e := range g.entries {
		if isCatalogKey(e.key) {
			ncat++
		} else {
			nrow++
		}
	}
	switch {
	case nrow == 0 && ncat == 0:
		c.emptyTx++
		c.v("empty_tx", -1, g.id, 0, "", "", "immudb transaction with no entries")
		return nil
	case nrow == 0:
		c.catalogTx++
		return nil
	case ncat > 0:
		c.v("mixed_tx", -1, g.id, 0, "", "", "catalog entries and row entries in one transaction")
		return nil
	}
	owner := int64(-2)
	bad := false
	type ent struct {
		key, hash string
		deleted   bool
	}
	ents := make([]ent, 0, len(g.entries))
	for _, e := range g.entries {
		t, pks, err := c.cat.decodeRowKey(e.key)
		if err != nil {
			c.v("entry_decode", -1, g.id, 0, "", "", err.Error())
			bad = true
			continue
		}
		parts := make([]string, len(pks))
		for i, p := range pks {
			parts[i] = p.String()
		}
		pk := strings.Join(parts, keySep)
		w := int64(-1)
		if pks[0].isInt {
			w = ownerOf(pks[0].i)
		}
		if w < 0 {
			c.v("key_owner", -1, g.id, 0, t.name, pk, "key is not in any writer's range (w+1)<<40 .. (w+2)<<40")
			bad = true
			continue
		}
		if owner == -2 {
			owner = w
		} else if w != owner {
			c.v("cross_writer", -1, g.id, 0, t.name, pk,
				fmt.Sprintf("transaction touches keys of writers %d and %d", owner, w))
			bad = true
			continue
		}
		hash, items, buf, err := c.cat.renderRow(t, g.id, e.val, c.items, c.buf)
		c.items, c.buf = items, buf
		if err != nil {
			c.v("value_decode", w, g.id, 0, t.name, pk, err.Error())
			bad = true
			continue
		}
		ents = append(ents, ent{key: t.name + keySep + pk, hash: hash, deleted: e.deleted})
	}
	if bad {
		return nil
	}
	sort.Slice(ents, func(i, j int) bool { return ents[i].key < ents[j].key })
	rec := &txRec{id: g.id, ts: g.ts}
	for _, e := range ents {
		rec.keys = append(rec.keys, e.key)
		rec.hashes = append(rec.hashes, e.hash)
		rec.deleted = append(rec.deleted, e.deleted)
	}
	rec.kset = strings.Join(rec.keys, setSep)
	w, err := c.writerFor(owner)
	if err != nil {
		return err
	}
	return c.handle(w, rec)
}

// streamTxs walks every immudb transaction in tx_id order, with its entries in
// key order, from one statement over the snapshot.
func (c *checker) streamTxs(db *DB) error {
	st, err := db.Prepare(`SELECT t.tx_id, t.ts, t.n_entries, e.key, e.md, e.value
		FROM _immu_tx AS t LEFT JOIN _immu_entries AS e ON e.tx_id = t.tx_id
		ORDER BY t.tx_id, e.key`)
	if err != nil {
		return err
	}
	defer st.Finalize()
	var g group
	flush := func() error {
		if g.id == 0 {
			return nil
		}
		return c.processTx(&g)
	}
	for {
		ok, err := st.Step()
		if err != nil {
			return err
		}
		if !ok {
			break
		}
		if id := st.Int(0); id != g.id {
			if err := flush(); err != nil {
				return err
			}
			g = group{id: id, ts: st.Int(1), n: st.Int(2)}
		}
		if !st.IsNull(3) {
			g.entries = append(g.entries, entry{key: st.Blob(3), deleted: !st.IsNull(4), val: st.Blob(5)})
		}
	}
	return flush()
}
