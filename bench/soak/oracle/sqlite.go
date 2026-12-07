// SPDX-License-Identifier: AGPL-3.0-only

package main

/*
#cgo CFLAGS: -O2 -DSQLITE_CORE -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_THREADSAFE=1
#cgo CFLAGS: -I${SRCDIR}/../../../src -I${SRCDIR}/../../../build/sqlite-amalgamation-3540100
#cgo CFLAGS: -Wno-unused-parameter
#cgo linux LDFLAGS: -lm -lpthread
#include <stdlib.h>
#include "sqlite3.h"
#include "immu.h"

static int bind_text(sqlite3_stmt *s, int i, const char *p, int n) {
	return sqlite3_bind_text(s, i, p, n, SQLITE_TRANSIENT);
}

// Copies the main database of src into the main database of dst.
static int backup_db(sqlite3 *dst, sqlite3 *src) {
	sqlite3_backup *b = sqlite3_backup_init(dst, "main", src, "main");
	int rc;
	if (!b) return sqlite3_errcode(dst);
	rc = sqlite3_backup_step(b, -1);
	sqlite3_backup_finish(b);
	return rc;
}
*/
import "C"

import (
	"errors"
	"fmt"
	"unsafe"
)

// DB is one SQLite connection. The checker uses it from one goroutine.
type DB struct{ db *C.sqlite3 }

// openDB opens path. register attaches the immu-sqlite functions, which
// the audit and the publication functions need.
func openDB(path string, readonly, create, register bool) (*DB, error) {
	cpath := C.CString(path)
	defer C.free(unsafe.Pointer(cpath))
	flags := C.int(C.SQLITE_OPEN_FULLMUTEX)
	if readonly {
		flags |= C.SQLITE_OPEN_READONLY
	} else {
		flags |= C.SQLITE_OPEN_READWRITE
	}
	if create {
		flags |= C.SQLITE_OPEN_CREATE
	}
	var db *C.sqlite3
	if rc := C.sqlite3_open_v2(cpath, &db, flags, nil); rc != C.SQLITE_OK {
		msg := fmt.Sprintf("open %s: %s", path, C.GoString(C.sqlite3_errstr(rc)))
		C.sqlite3_close(db)
		return nil, errors.New(msg)
	}
	d := &DB{db: db}
	if register {
		if rc := C.immu_register(db); rc != C.SQLITE_OK {
			msg := d.errmsg()
			d.Close()
			return nil, fmt.Errorf("immu_register on %s: %s", path, msg)
		}
	}
	return d, nil
}

func (d *DB) errmsg() string { return C.GoString(C.sqlite3_errmsg(d.db)) }

func (d *DB) Close() error {
	if d.db == nil {
		return nil
	}
	rc := C.sqlite3_close_v2(d.db)
	d.db = nil
	if rc != C.SQLITE_OK {
		return errors.New(C.GoString(C.sqlite3_errstr(rc)))
	}
	return nil
}

// Backup copies the main database of src into this (empty) database.
func (d *DB) Backup(src *DB) error {
	if rc := C.backup_db(d.db, src.db); rc != C.SQLITE_DONE {
		return fmt.Errorf("backup: %s", C.GoString(C.sqlite3_errstr(rc)))
	}
	return nil
}

// Stmt is a prepared statement that is stepped one row at a time.
type Stmt struct {
	d  *DB
	st *C.sqlite3_stmt
}

func (d *DB) Prepare(sql string) (*Stmt, error) {
	csql := C.CString(sql)
	defer C.free(unsafe.Pointer(csql))
	var st *C.sqlite3_stmt
	if rc := C.sqlite3_prepare_v2(d.db, csql, -1, &st, nil); rc != C.SQLITE_OK {
		return nil, fmt.Errorf("prepare %q: %s", sql, d.errmsg())
	}
	return &Stmt{d: d, st: st}, nil
}

func (s *Stmt) BindInt(i int, v int64) error {
	if rc := C.sqlite3_bind_int64(s.st, C.int(i), C.sqlite3_int64(v)); rc != C.SQLITE_OK {
		return errors.New(s.d.errmsg())
	}
	return nil
}

func (s *Stmt) BindText(i int, v string) error {
	cs := C.CString(v)
	defer C.free(unsafe.Pointer(cs))
	if rc := C.bind_text(s.st, C.int(i), cs, C.int(len(v))); rc != C.SQLITE_OK {
		return errors.New(s.d.errmsg())
	}
	return nil
}

// Step returns true when a row is available, false when the statement is done.
func (s *Stmt) Step() (bool, error) {
	switch rc := C.sqlite3_step(s.st); rc {
	case C.SQLITE_ROW:
		return true, nil
	case C.SQLITE_DONE:
		return false, nil
	default:
		return false, fmt.Errorf("step: %s", s.d.errmsg())
	}
}

func (s *Stmt) Columns() int { return int(C.sqlite3_column_count(s.st)) }

func (s *Stmt) ColumnName(i int) string { return C.GoString(C.sqlite3_column_name(s.st, C.int(i))) }

func (s *Stmt) IsNull(i int) bool {
	return C.sqlite3_column_type(s.st, C.int(i)) == C.SQLITE_NULL
}

func (s *Stmt) Int(i int) int64 { return int64(C.sqlite3_column_int64(s.st, C.int(i))) }

func (s *Stmt) Text(i int) string {
	p := C.sqlite3_column_text(s.st, C.int(i))
	if p == nil {
		return ""
	}
	return C.GoStringN((*C.char)(unsafe.Pointer(p)), C.sqlite3_column_bytes(s.st, C.int(i)))
}

// Blob returns a copy of the column; nil for NULL.
func (s *Stmt) Blob(i int) []byte {
	if s.IsNull(i) {
		return nil
	}
	n := int(C.sqlite3_column_bytes(s.st, C.int(i)))
	if n == 0 {
		return []byte{}
	}
	return C.GoBytes(C.sqlite3_column_blob(s.st, C.int(i)), C.int(n))
}

// Value returns the column as int64, float64, string, []byte or nil.
func (s *Stmt) Value(i int) any {
	switch C.sqlite3_column_type(s.st, C.int(i)) {
	case C.SQLITE_INTEGER:
		return s.Int(i)
	case C.SQLITE_FLOAT:
		return float64(C.sqlite3_column_double(s.st, C.int(i)))
	case C.SQLITE_TEXT:
		return s.Text(i)
	case C.SQLITE_BLOB:
		return s.Blob(i)
	default:
		return nil
	}
}

func (s *Stmt) Finalize() {
	if s.st != nil {
		C.sqlite3_finalize(s.st)
		s.st = nil
	}
}

// Rows runs a statement with int64 or string arguments and returns the
// column names and all rows. For small results only.
func (d *DB) Rows(sql string, args ...any) ([]string, [][]any, error) {
	s, err := d.Prepare(sql)
	if err != nil {
		return nil, nil, err
	}
	defer s.Finalize()
	for i, a := range args {
		switch v := a.(type) {
		case int64:
			err = s.BindInt(i+1, v)
		case string:
			err = s.BindText(i+1, v)
		default:
			err = fmt.Errorf("Rows: cannot bind %T", a)
		}
		if err != nil {
			return nil, nil, err
		}
	}
	names := make([]string, s.Columns())
	for i := range names {
		names[i] = s.ColumnName(i)
	}
	var rows [][]any
	for {
		ok, err := s.Step()
		if err != nil {
			return nil, nil, fmt.Errorf("%s: %w", sql, err)
		}
		if !ok {
			return names, rows, nil
		}
		row := make([]any, len(names))
		for i := range row {
			row[i] = s.Value(i)
		}
		rows = append(rows, row)
	}
}

// Reset makes the statement ready to be stepped again with new bindings.
func (s *Stmt) Reset() { C.sqlite3_reset(s.st) }
