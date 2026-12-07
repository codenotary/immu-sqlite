// SPDX-License-Identifier: AGPL-3.0-only

// Package ledger is a minimal cgo binding to the pinned SQLite amalgamation
// with the immu-sqlite extension (src/immu.c, src/immu_verify.c) registered
// on every connection. No third-party SQLite driver is used. A DB must be
// used from one goroutine at a time.
package ledger

/*
#cgo CFLAGS: -O2 -DSQLITE_CORE -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_THREADSAFE=1
#cgo CFLAGS: -I${SRCDIR}/../../src -I${SRCDIR}/../../build/sqlite-amalgamation-3540100
#cgo CFLAGS: -Wno-unused-parameter
#cgo linux LDFLAGS: -lm -lpthread
#include <stdlib.h>
#include "sqlite3.h"
#include "immu.h"

static int bind_text(sqlite3_stmt *s, int i, const char *p, int n) {
  return sqlite3_bind_text(s, i, p, n, SQLITE_TRANSIENT);
}
static int bind_blob(sqlite3_stmt *s, int i, const void *p, int n) {
  if (n == 0) return sqlite3_bind_zeroblob(s, i, 0);
  return sqlite3_bind_blob(s, i, p, n, SQLITE_TRANSIENT);
}
*/
import "C"

import (
	"errors"
	"fmt"
	"unsafe"
)

// DB is one SQLite connection with the extension registered.
type DB struct{ db *C.sqlite3 }

// Open opens path read-write (creating it when create is set), registers
// the extension, and sets busy_timeout = 5000, synchronous = FULL, and
// fullfsync and checkpoint_fullfsync (F_FULLFSYNC on macOS, so the
// shipper's own writes, such as recorded states and a freeze, reach stable
// storage; no effect elsewhere).
func Open(path string, create bool) (*DB, error) {
	cpath := C.CString(path)
	defer C.free(unsafe.Pointer(cpath))
	flags := C.int(C.SQLITE_OPEN_READWRITE | C.SQLITE_OPEN_FULLMUTEX)
	if create {
		flags |= C.SQLITE_OPEN_CREATE
	}
	var db *C.sqlite3
	if rc := C.sqlite3_open_v2(cpath, &db, flags, nil); rc != C.SQLITE_OK {
		err := fmt.Errorf("open %s: %s", path, C.GoString(C.sqlite3_errstr(rc)))
		C.sqlite3_close(db)
		return nil, err
	}
	d := &DB{db: db}
	if rc := C.immu_register(db); rc != C.SQLITE_OK {
		d.Close()
		return nil, fmt.Errorf("immu_register: %s", C.GoString(C.sqlite3_errstr(rc)))
	}
	if err := d.Exec("PRAGMA busy_timeout = 5000; PRAGMA synchronous = FULL; PRAGMA fullfsync = ON; PRAGMA checkpoint_fullfsync = ON"); err != nil {
		d.Close()
		return nil, err
	}
	return d, nil
}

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

func (d *DB) err() error { return errors.New(C.GoString(C.sqlite3_errmsg(d.db))) }

// Exec runs sql. Without args it may hold several statements; with args it
// must be one statement.
func (d *DB) Exec(sql string, args ...any) error {
	if len(args) == 0 {
		csql := C.CString(sql)
		defer C.free(unsafe.Pointer(csql))
		if C.sqlite3_exec(d.db, csql, nil, nil, nil) != C.SQLITE_OK {
			return d.err()
		}
		return nil
	}
	_, err := d.Query(sql, args...)
	return err
}

// Query runs one statement and returns all rows. Values are int64, float64,
// string, []byte or nil.
func (d *DB) Query(sql string, args ...any) ([][]any, error) {
	csql := C.CString(sql)
	defer C.free(unsafe.Pointer(csql))
	var st *C.sqlite3_stmt
	if C.sqlite3_prepare_v2(d.db, csql, -1, &st, nil) != C.SQLITE_OK {
		return nil, d.err()
	}
	defer C.sqlite3_finalize(st)
	for i, a := range args {
		if err := d.bind(st, C.int(i+1), a); err != nil {
			return nil, err
		}
	}
	var rows [][]any
	for {
		rc := C.sqlite3_step(st)
		if rc == C.SQLITE_DONE {
			return rows, nil
		}
		if rc != C.SQLITE_ROW {
			return nil, d.err()
		}
		n := int(C.sqlite3_column_count(st))
		row := make([]any, n)
		for i := 0; i < n; i++ {
			ci := C.int(i)
			switch C.sqlite3_column_type(st, ci) {
			case C.SQLITE_INTEGER:
				row[i] = int64(C.sqlite3_column_int64(st, ci))
			case C.SQLITE_FLOAT:
				row[i] = float64(C.sqlite3_column_double(st, ci))
			case C.SQLITE_TEXT:
				p := C.sqlite3_column_text(st, ci)
				row[i] = C.GoStringN((*C.char)(unsafe.Pointer(p)), C.sqlite3_column_bytes(st, ci))
			case C.SQLITE_BLOB:
				p := C.sqlite3_column_blob(st, ci)
				row[i] = C.GoBytes(p, C.sqlite3_column_bytes(st, ci))
			default:
				row[i] = nil
			}
		}
		rows = append(rows, row)
	}
}

func (d *DB) bind(st *C.sqlite3_stmt, i C.int, a any) error {
	var rc C.int
	switch v := a.(type) {
	case nil:
		rc = C.sqlite3_bind_null(st, i)
	case int:
		rc = C.sqlite3_bind_int64(st, i, C.sqlite3_int64(v))
	case int64:
		rc = C.sqlite3_bind_int64(st, i, C.sqlite3_int64(v))
	case uint64:
		rc = C.sqlite3_bind_int64(st, i, C.sqlite3_int64(v))
	case float64:
		rc = C.sqlite3_bind_double(st, i, C.double(v))
	case string:
		cs := C.CString(v)
		defer C.free(unsafe.Pointer(cs))
		rc = C.bind_text(st, i, cs, C.int(len(v)))
	case []byte:
		if v == nil {
			rc = C.sqlite3_bind_null(st, i)
			break
		}
		var p unsafe.Pointer
		if len(v) > 0 {
			p = C.CBytes(v)
			defer C.free(p)
		}
		rc = C.bind_blob(st, i, p, C.int(len(v)))
	default:
		return fmt.Errorf("ledger: cannot bind %T", a)
	}
	if rc != C.SQLITE_OK {
		return d.err()
	}
	return nil
}

// Row runs a query that must return exactly one row.
func (d *DB) Row(sql string, args ...any) ([]any, error) {
	rows, err := d.Query(sql, args...)
	if err != nil {
		return nil, err
	}
	if len(rows) != 1 {
		return nil, fmt.Errorf("%s: %d rows, want 1", sql, len(rows))
	}
	return rows[0], nil
}

// DataVersion is PRAGMA data_version on this connection: it changes when
// another connection commits to the file.
func (d *DB) DataVersion() (int64, error) {
	r, err := d.Row("PRAGMA data_version")
	if err != nil {
		return 0, err
	}
	return r[0].(int64), nil
}
