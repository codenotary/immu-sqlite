// SPDX-License-Identifier: AGPL-3.0-only

// Command oracle is the independent checker of a soak run (docs/phase6-soak.md,
// section 10). It copies immu.db with the SQLite backup API, runs the audit
// and immu_check on the copy, matches every immudb transaction with the
// writers' oracle lines, and with -replica compares the replica.
//
// Build (from the repository root):
//
//	cd bench/soak/oracle && GOPROXY=off go build -o ../../../build/soak/oracle .
//
// Usage:
//
//	oracle -dir DIR [-checkpoint N] [-replica immudb://user@127.0.0.1:PORT/db -password-file F] [-full]
//
// Output: DIR/checkpoints/N.json (also printed as one summary line). Exit
// status: 0 clean, 1 at least one violation, 2 the checker itself failed.
package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"
)

type output struct {
	Dir             string                 `json:"dir"`
	Checkpoint      string                 `json:"checkpoint"`
	Snapshot        string                 `json:"snapshot"`
	SnapshotStartNs int64                  `json:"snapshot_start_ns"`
	Events          string                 `json:"events"`
	Restarts        int                    `json:"restarts"`
	ImmudbTxs       int                    `json:"immudb_txs"`
	CatalogTxs      int                    `json:"catalog_txs"`
	EmptyTxs        int                    `json:"empty_txs"`
	WriterTxs       int                    `json:"writer_txs"`
	OracleLines     int                    `json:"oracle_lines"`
	Writers         map[string]writerStats `json:"writers"`
	UnloggedAllowed []allowedRec           `json:"unlogged_allowed"`
	AuditColumns    []string               `json:"audit_columns"`
	Audit           [][]any                `json:"audit"`
	CheckColumns    []string               `json:"check_columns"`
	Check           [][]any                `json:"check"`
	Replica         *replicaReport         `json:"replica,omitempty"`
	DurationsMs     map[string]float64     `json:"duration_ms"`
	ViolationCount  int                    `json:"violation_count"`
	Violations      []violation            `json:"violations"`
	Exit            int                    `json:"exit"`
}

type options struct {
	dir, replica, pwFile string
	ck                   int64
	full, createReplica  bool
}

func main() {
	var o options
	flag.StringVar(&o.dir, "dir", "", "run directory (build/soak/<run>)")
	flag.Int64Var(&o.ck, "checkpoint", -1, "checkpoint number N: writes DIR/checkpoints/N.db and N.json (default: adhoc-<unix time>)")
	flag.StringVar(&o.replica, "replica", "", "replica to compare, immudb://user@127.0.0.1:PORT/db")
	flag.StringVar(&o.pwFile, "password-file", "", "file with the replica password (with -replica)")
	flag.BoolVar(&o.full, "full", false, "with -replica: 10,000 VerifyRow samples instead of 1,000")
	flag.BoolVar(&o.createReplica, "create-replica", false, "with -replica: create the database with replica=true (if missing) and exit")
	flag.Parse()
	if o.dir == "" || flag.NArg() > 0 {
		fmt.Fprintln(os.Stderr, "usage: oracle -dir DIR [-checkpoint N] [-replica immudb://user@host:port/db -password-file F] [-full]")
		os.Exit(2)
	}
	if o.replica != "" && o.pwFile == "" {
		fmt.Fprintln(os.Stderr, "oracle: -replica needs -password-file")
		os.Exit(2)
	}
	if o.createReplica {
		if o.replica == "" {
			fmt.Fprintln(os.Stderr, "oracle: -create-replica needs -replica")
			os.Exit(2)
		}
		if err := createReplicaDB(o.dir, o.replica, o.pwFile); err != nil {
			fmt.Fprintf(os.Stderr, "oracle: create replica: %v\n", err)
			os.Exit(2)
		}
		return
	}
	out, err := run(o)
	if err != nil {
		fmt.Fprintf(os.Stderr, "oracle: harness failed: %v\n", err)
		os.Exit(2)
	}
	b, _ := json.MarshalIndent(out, "", "  ")
	path := filepath.Join(o.dir, "checkpoints", out.Checkpoint+".json")
	if err := writeAtomic(path, append(b, '\n')); err != nil {
		fmt.Fprintf(os.Stderr, "oracle: harness failed: write %s: %v\n", path, err)
		os.Exit(2)
	}
	fmt.Printf("oracle: checkpoint %s: %d violations, %d immudb txs (%d catalog), %d oracle lines, exit %d (%s)\n",
		out.Checkpoint, out.ViolationCount, out.ImmudbTxs, out.CatalogTxs, out.OracleLines, out.Exit, path)
	os.Exit(out.Exit)
}

func writeAtomic(path string, b []byte) error {
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, b, 0o644); err != nil {
		return err
	}
	return os.Rename(tmp, path)
}

// nonNil keeps an empty result as [] in the JSON, not null.
func nonNil(rows [][]any) [][]any {
	if rows == nil {
		return [][]any{}
	}
	return rows
}

func ms(d time.Duration) float64 { return float64(d.Microseconds()) / 1000 }

// rowText renders an audit or check row as name=value pairs.
func rowText(names []string, row []any) string {
	var b strings.Builder
	for i, v := range row {
		if i > 0 {
			b.WriteString(" ")
		}
		fmt.Fprintf(&b, "%s=%v", names[i], v)
	}
	return b.String()
}

func run(o options) (*output, error) {
	start := time.Now()
	out := &output{Dir: o.dir, DurationsMs: map[string]float64{}, Writers: map[string]writerStats{}}
	ckName := fmt.Sprintf("adhoc-%d", time.Now().Unix())
	if o.ck >= 0 {
		ckName = fmt.Sprint(o.ck)
	}
	out.Checkpoint = ckName
	ckDir := filepath.Join(o.dir, "checkpoints")
	if err := os.MkdirAll(ckDir, 0o755); err != nil {
		return nil, err
	}
	snap := filepath.Join(ckDir, ckName+".db")
	out.Snapshot = snap
	if _, err := os.Stat(snap); err == nil {
		return nil, fmt.Errorf("%s exists; a checkpoint is never overwritten", snap)
	}

	// The replica state is read before the snapshot, so the snapshot holds
	// every transaction the replica has.
	var rs *replicaSession
	if o.replica != "" {
		t := time.Now()
		var err error
		rs, err = openReplica(o.dir, ckName, o.replica, o.pwFile, time.Now().UnixNano())
		if err != nil {
			return nil, err
		}
		defer rs.close()
		out.DurationsMs["replica_state"] = ms(time.Since(t))
	}

	// 1. Snapshot with the backup API; everything below reads the copy only.
	t := time.Now()
	out.SnapshotStartNs = t.UnixNano()
	src, err := openDB(filepath.Join(o.dir, "immu.db"), true, false, false)
	if err != nil {
		return nil, err
	}
	dst, err := openDB(snap, false, true, false)
	if err != nil {
		src.Close()
		return nil, err
	}
	if err := dst.Backup(src); err != nil {
		dst.Close()
		src.Close()
		return nil, err
	}
	dst.Close()
	src.Close()
	out.DurationsMs["copy"] = ms(time.Since(t))

	db, err := openDB(snap, false, false, true)
	if err != nil {
		return nil, err
	}
	defer db.Close()
	cat, err := loadCatalog(db)
	if err != nil {
		return nil, fmt.Errorf("catalog: %v", err)
	}

	// 2. immu_audit and immu_check must be empty.
	t = time.Now()
	names, rows, err := db.Rows("SELECT * FROM immu_audit")
	if err != nil {
		return nil, err
	}
	out.AuditColumns, out.Audit = names, nonNil(rows)
	for _, r := range rows {
		out.Violations = append(out.Violations, violation{Kind: "audit", Writer: -1, Detail: rowText(names, r)})
	}
	out.DurationsMs["audit"] = ms(time.Since(t))

	t = time.Now()
	names, rows, err = db.Rows("SELECT * FROM immu_check")
	if err != nil {
		return nil, err
	}
	out.CheckColumns, out.Check = names, nonNil(rows)
	for _, r := range rows {
		out.Violations = append(out.Violations, violation{Kind: "check", Writer: -1, Detail: rowText(names, r)})
	}
	out.DurationsMs["check"] = ms(time.Since(t))

	// 3. Contract: every logged commit is one immudb transaction and back.
	t = time.Now()
	c := newChecker(o.dir, cat, out.SnapshotStartNs)
	present, err := c.readEvents()
	if err != nil {
		return nil, err
	}
	if present {
		out.Events = "present"
	} else {
		out.Events = "absent: zero tolerance for unlogged commits"
	}
	out.Restarts = len(c.restarts)
	if err := c.openWriters(); err != nil {
		return nil, err
	}
	if err := c.streamTxs(db); err != nil {
		return nil, err
	}
	if err := c.finish(); err != nil {
		return nil, err
	}
	out.DurationsMs["contract"] = ms(time.Since(t))

	// 4. Replica: Alh per transaction and VerifyRow on sampled rows.
	if rs != nil {
		t = time.Now()
		samples := 1000
		if o.full {
			samples = 10000
		}
		rep, err := rs.check(db, cat, c, samples)
		if err != nil {
			return nil, err
		}
		out.Replica = rep
		out.DurationsMs["replica"] = ms(time.Since(t))
	}

	// Assemble the report.
	out.ImmudbTxs = c.txTotal
	out.CatalogTxs = c.catalogTx
	out.EmptyTxs = c.emptyTx
	out.UnloggedAllowed = c.allowed
	for id, w := range c.writers {
		out.Writers[fmt.Sprint(id)] = w.stats
		out.WriterTxs += w.stats.ImmudbTxs
		out.OracleLines += w.stats.OracleLines
	}
	out.Violations = append(out.Violations, c.viol...)
	sort.SliceStable(out.Violations, func(i, j int) bool {
		a, b := out.Violations[i], out.Violations[j]
		if a.Writer != b.Writer {
			return a.Writer < b.Writer
		}
		if a.TxID != b.TxID {
			return a.TxID < b.TxID
		}
		return a.Seq < b.Seq
	})
	out.ViolationCount = len(out.Violations)
	out.Exit = 0
	if out.ViolationCount > 0 {
		out.Exit = 1
	}
	out.DurationsMs["total"] = ms(time.Since(start))
	return out, nil
}
