// SPDX-License-Identifier: AGPL-3.0-only

package shipper

import (
	"bytes"
	"context"
	"fmt"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"immu-sqlite/ship/ledger"
)

// The extension functions the shipper uses, on a real file (no network).
func TestFileFunctions(t *testing.T) {
	path := filepath.Join(t.TempDir(), "f.sqlite")
	w, err := ledger.Open(path, true)
	if err != nil {
		t.Fatal(err)
	}
	defer w.Close()
	for _, q := range []string{
		"SELECT immu_init('db')",
		"CREATE TABLE orders (id INTEGER PRIMARY KEY, client TEXT NOT NULL, total REAL) STRICT",
		"SELECT immu_enable('orders')",
		"INSERT INTO orders VALUES (1, 'a', 1.5)",
		"INSERT INTO orders VALUES (2, 'b', NULL)",
	} {
		if err := w.Exec(q); err != nil {
			t.Fatalf("%s: %v", q, err)
		}
	}
	f, err := openFile(context.Background(), path)
	if err != nil {
		t.Fatal(err)
	}
	defer f.close()
	F, alhF, err := f.head()
	if err != nil || F < 2 {
		t.Fatalf("head: %d %v", F, err)
	}
	if a, err := f.txAlh(F); err != nil || !bytes.Equal(a, alhF) {
		t.Fatalf("tx_alh(F) %x %v, head alh %x", a, err, alhF)
	}
	for tx := uint64(1); tx <= F; tx++ {
		if _, err := f.exportTx(tx); err != nil {
			t.Fatalf("export %d: %v", tx, err)
		}
	}
	a1, _ := f.txAlh(1)
	anchor := "immudb://127.0.0.1:1/x"
	if err := f.recordState(nil, state{tx: 1, alh: a1}, anchor+"#key=00"); err != nil {
		t.Fatal(err)
	}
	if err := f.recordState(nil, state{tx: 2, alh: a1}, anchor); err == nil {
		t.Fatal("record_state accepted a wrong alh")
	}
	if n, err := f.maxRecorded(anchor); err != nil || n != 1 {
		t.Fatalf("maxRecorded %d %v", n, err)
	}
	if n, _ := f.maxRecorded("immudb://127.0.0.1:1/xy"); n != 0 {
		t.Fatal("anchor prefix matched another database")
	}
	if c, upto, err := f.contradicted(0, F); err != nil || c != "" || upto != 1 {
		t.Fatalf("contradicted: %q %d %v", c, upto, err)
	}
	if c, _, _ := f.contradicted(0, 0); !strings.Contains(c, "file ends at tx 0") {
		t.Fatalf("state beyond head not reported: %q", c)
	}
	if err := f.freeze(nil, "test reason"); err != nil {
		t.Fatal(err)
	}
	if fr, reason, _ := f.frozen(); !fr || reason != "test reason" {
		t.Fatalf("frozen %v %q", fr, reason)
	}
	// immu_head works while frozen (unfreeze --accept needs the exact head);
	// the other publication functions refuse.
	if h, a, err := f.head(); err != nil || h != F || !bytes.Equal(a, alhF) {
		t.Fatalf("immu_head while frozen: %d %x %v", h, a, err)
	}
	if _, err := f.exportTx(1); err == nil || !strings.Contains(err.Error(), "frozen") {
		t.Fatalf("immu_export_tx while frozen: %v", err)
	}
	if err := w.Exec("INSERT INTO orders VALUES (3, 'c', 0)"); err == nil {
		t.Fatal("ledgered write while frozen succeeded")
	}
	if err := f.db.Exec("SELECT immu_unfreeze(?1, ?2)", F, alhF); err != nil {
		t.Fatal(err)
	}
	if fr, _, _ := f.frozen(); fr {
		t.Fatal("still frozen")
	}
}

// A file with group commit on (plan-changes 52): the writer defers its
// flush, and the shipper's connection reads the head, the Alh and the export
// through the publication functions, which sync before they read. The head
// for display comes from immu_head too, also while frozen.
func TestFileGroupCommit(t *testing.T) {
	path := filepath.Join(t.TempDir(), "g.sqlite")
	w, err := ledger.Open(path, true)
	if err != nil {
		t.Fatal(err)
	}
	defer w.Close()
	for _, q := range []string{
		"PRAGMA journal_mode = WAL",
		"SELECT immu_init('db')",
		"CREATE TABLE orders (id INTEGER PRIMARY KEY, client TEXT NOT NULL) STRICT",
		"SELECT immu_enable('orders')",
		"SELECT immu_group_commit('on')",
		"SELECT immu_defer_flush(1)",
		"INSERT INTO orders VALUES (1, 'a')",
		"INSERT INTO orders VALUES (2, 'b')",
	} {
		if err := w.Exec(q); err != nil {
			t.Fatalf("%s: %v", q, err)
		}
	}
	f, err := openFile(context.Background(), path)
	if err != nil {
		t.Fatal(err)
	}
	defer f.close()
	F, alhF, err := f.head()
	if err != nil || F < 2 {
		t.Fatalf("head: %d %v", F, err)
	}
	if a, err := f.txAlh(F); err != nil || !bytes.Equal(a, alhF) {
		t.Fatalf("tx_alh(F) %x %v, head alh %x", a, err, alhF)
	}
	if _, err := f.exportTx(F); err != nil {
		t.Fatalf("export %d: %v", F, err)
	}
	want := fmt.Sprintf("tx %d alh %x", F, alhF)
	if got := f.displayHead(); got != want {
		t.Fatalf("displayHead %q, want %q", got, want)
	}
	if err := f.freeze(nil, "test reason"); err != nil {
		t.Fatal(err)
	}
	if got := f.displayHead(); got != want {
		t.Fatalf("displayHead while frozen %q, want %q", got, want)
	}
	// The deferring connection cannot publish.
	if err := w.Exec("SELECT immu_head()"); err == nil {
		t.Fatal("immu_head on a deferring connection succeeded")
	}
}

func TestOpenFileWaitsForBusyFile(t *testing.T) {
	path, _ := testFile(t, 1)
	app, err := ledger.Open(path, true)
	if err != nil {
		t.Fatal(err)
	}
	defer app.Close()
	// Rollback-journal mode: an exclusive lock keeps readers out, which WAL would not.
	if err := app.Exec("PRAGMA journal_mode = DELETE; BEGIN EXCLUSIVE"); err != nil {
		t.Fatal(err)
	}
	go func() {
		time.Sleep(5500 * time.Millisecond) // longer than busy_timeout
		app.Exec("COMMIT")
	}()
	f, err := openFile(context.Background(), path)
	if err != nil {
		t.Fatalf("openFile on a file locked for 5.5 s: %v", err)
	}
	f.close()
}

func TestOpenFileStopsWithContext(t *testing.T) {
	path, _ := testFile(t, 1)
	app, err := ledger.Open(path, true)
	if err != nil {
		t.Fatal(err)
	}
	defer app.Close()
	if err := app.Exec("PRAGMA journal_mode = DELETE; BEGIN EXCLUSIVE"); err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	cancel()
	start := time.Now()
	if _, err := openFile(ctx, path); err == nil || !strings.Contains(err.Error(), "stayed locked") {
		t.Fatalf("openFile on a locked file: %v", err)
	}
	if d := time.Since(start); d > 9*time.Second {
		t.Fatalf("openFile kept retrying for %s after the context ended", d)
	}
}
