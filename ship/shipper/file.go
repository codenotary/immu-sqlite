// SPDX-License-Identifier: AGPL-3.0-only

package shipper

import (
	"context"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"time"

	"immu-sqlite/ship/ledger"
)

// file wraps the shipper's connection. Every byte shipped comes from the
// extension's publication functions; the shadow tables are read directly
// only for settings (_immu_meta) and recorded states (_immu_states).
type file struct {
	db  *ledger.DB
	ctx context.Context
}

func openFile(ctx context.Context, path string) (*file, error) {
	f := &file{ctx: ctx}
	opened := false
	err := f.busyRetry(func() (err error) {
		if f.db, err = ledger.Open(path, false); err != nil {
			return
		}
		opened = true
		if _, err = f.db.Row("SELECT value FROM _immu_meta WHERE key = 'db_name'"); err != nil {
			f.db.Close()
		}
		return
	})
	switch {
	case err == nil:
		return f, nil
	case isBusy(err):
		return nil, fmt.Errorf("%s stayed locked by another connection: %w", path, err)
	case opened:
		return nil, fmt.Errorf("%s is not an immu-sqlite file (run immu_init first): %w", path, err)
	}
	return nil, err
}

func (f *file) close() { f.db.Close() }

func (f *file) meta(key string) (any, error) {
	var r []any
	err := f.busyRetry(func() (err error) {
		r, err = f.db.Row("SELECT value FROM _immu_meta WHERE key = ?1", key)
		return
	})
	if err != nil {
		return nil, err
	}
	return r[0], nil
}

func (f *file) metaInt(key string) (int64, error) {
	v, err := f.meta(key)
	if err != nil {
		return 0, err
	}
	n, ok := v.(int64)
	if !ok {
		return 0, fmt.Errorf("_immu_meta %s is %T", key, v)
	}
	return n, nil
}

// frozen reports the flag and its reason. Files made before frozen_reason
// existed have no such row.
func (f *file) frozen() (bool, string, error) {
	n, err := f.metaInt("frozen")
	if err != nil || n == 0 {
		return false, "", err
	}
	reason := ""
	if rows, _ := f.db.Query("SELECT value FROM _immu_meta WHERE key = 'frozen_reason'"); len(rows) == 1 {
		reason = fmt.Sprint(rows[0][0])
	}
	return true, reason, nil
}

func (f *file) head() (uint64, []byte, error) {
	r, err := f.db.Row("SELECT immu_head()")
	if err != nil {
		return 0, nil, err
	}
	b, _ := r[0].([]byte)
	if len(b) != 40 {
		return 0, nil, fmt.Errorf("immu_head returned %d bytes", len(b))
	}
	return binary.BigEndian.Uint64(b), b[8:], nil
}

func (f *file) txAlh(tx uint64) ([]byte, error) {
	r, err := f.db.Row("SELECT immu_tx_alh(?1)", tx)
	if err != nil {
		return nil, err
	}
	b, _ := r[0].([]byte)
	if len(b) != 32 {
		return nil, fmt.Errorf("immu_tx_alh(%d) returned %d bytes", tx, len(b))
	}
	return b, nil
}

func (f *file) exportTx(tx uint64) ([]byte, error) {
	r, err := f.db.Row("SELECT immu_export_tx(?1)", tx)
	if err != nil {
		return nil, err
	}
	b, _ := r[0].([]byte)
	if len(b) == 0 {
		return nil, fmt.Errorf("immu_export_tx(%d) returned nothing", tx)
	}
	return b, nil
}

// readTx runs fn in one read transaction (one snapshot of the file).
func (f *file) readTx(fn func() error) error {
	if err := f.db.Exec("BEGIN"); err != nil {
		return err
	}
	err := fn()
	if cerr := f.db.Exec("COMMIT"); err == nil && cerr != nil {
		err = cerr
	}
	if err != nil {
		f.db.Exec("ROLLBACK")
	}
	return err
}

// maxRecorded is the highest recorded tx id for this anchor, with or
// without a "#key=..." suffix.
func (f *file) maxRecorded(anchor string) (uint64, error) {
	r, err := f.db.Row("SELECT coalesce(max(tx_id), 0) FROM _immu_states"+
		" WHERE anchor = ?1 OR substr(anchor, 1, length(?1) + 1) = ?1 || '#'", anchor)
	if err != nil {
		return 0, err
	}
	return uint64(r[0].(int64)), nil
}

// contradicted checks recorded states with tx_id > after against the file
// whose head is head. It returns a description of the first bad row ("" if
// none) and the highest tx id checked.
func (f *file) contradicted(after, head uint64) (string, uint64, error) {
	rows, err := f.db.Query("SELECT tx_id, alh, anchor FROM _immu_states WHERE tx_id > ?1 ORDER BY tx_id", after)
	if err != nil {
		return "", after, err
	}
	for _, r := range rows {
		tx := uint64(r[0].(int64))
		alh, _ := r[1].([]byte)
		desc := fmt.Sprintf("tx %d (anchor %v) recorded alh %x", tx, r[2], alh)
		if tx > head {
			return desc + fmt.Sprintf(", but the file ends at tx %d", head), after, nil
		}
		fa, err := f.txAlh(tx)
		if err != nil {
			return "", after, err
		}
		if hex.EncodeToString(fa) != hex.EncodeToString(alh) {
			return desc + fmt.Sprintf(", file has %x", fa), after, nil
		}
		after = tx
	}
	return "", after, nil
}

// write retries a write function while the file is busy, without limit
// (busy_timeout already waits 5 s per attempt): a freeze must not be lost
// because the application held the write lock.
func (f *file) write(stop <-chan struct{}, sql string, args ...any) error {
	for {
		err := f.db.Exec(sql, args...)
		if err == nil || !isBusy(err) {
			return err
		}
		select {
		case <-stop:
			return err
		case <-time.After(100 * time.Millisecond):
		}
	}
}

// busyRetry repeats fn for about a minute while the file is busy, or until f.ctx ends: SQLite can starve a reader past busy_timeout.
func (f *file) busyRetry(fn func() error) error {
	err := fn()
	for i := 0; i < 11 && err != nil && isBusy(err) && f.ctx.Err() == nil; i++ {
		err = fn()
	}
	return err
}

func isBusy(err error) bool {
	s := err.Error()
	return s == "database is locked" || s == "database table is locked"
}

func (f *file) recordState(stop <-chan struct{}, s state, anchor string) error {
	var sig any // NULL when unsigned
	if len(s.sig) > 0 {
		sig = s.sig
	}
	return f.write(stop, "SELECT immu_record_state(?1, ?2, ?3, ?4)", s.tx, s.alh, sig, anchor)
}

func (f *file) freeze(stop <-chan struct{}, reason string) error {
	return f.write(stop, "SELECT immu_freeze(?1)", reason)
}
