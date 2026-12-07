/* SPDX-License-Identifier: AGPL-3.0-only */
/* WebAssembly build of SQLite with immu-sqlite compiled in (wasm/README.md).

   SQLite is built with SQLITE_OS_OTHER=1: it has no operating system. This
   file is its operating-system layer. Every VFS method is a function the
   host imports into the module ("immu" import module, wasm/immu-sqlite.mjs),
   so the host decides where the pages go: memory in the tests, a Durable
   Object's storage in a Cloudflare Worker.

   One connection per file at a time is assumed (the host is single-threaded
   and owns the file), so the lock methods do nothing and every connection
   runs in exclusive locking mode. xSync is passed to the host;
   whether a commit is durable is the host's statement, not this file's. */
#include "sqlite3.h"
#include "immu.h"

#include <stdint.h>
#include <string.h>

#define IMMU_IMPORT(n) __attribute__((import_module("immu"), import_name(#n)))
#define IMMU_EXPORT(n) __attribute__((export_name(#n)))

/* Host functions. Offsets and sizes are doubles (exact to 2^53). Functions
   that return int return an SQLite result code unless noted. */
IMMU_IMPORT(vfs_open) int immu_js_open(const char *name, int flags);            /* file id > 0, or 0: cannot open */
IMMU_IMPORT(vfs_close) int immu_js_close(int id);
IMMU_IMPORT(vfs_read) int immu_js_read(int id, void *buf, int n, double off);   /* bytes read, or -1 */
IMMU_IMPORT(vfs_write) int immu_js_write(int id, const void *buf, int n, double off);
IMMU_IMPORT(vfs_truncate) int immu_js_truncate(int id, double size);
IMMU_IMPORT(vfs_sync) int immu_js_sync(int id, int flags);
IMMU_IMPORT(vfs_size) double immu_js_size(int id);                              /* bytes, or -1 */
IMMU_IMPORT(vfs_delete) int immu_js_delete(const char *name, int sync_dir);
IMMU_IMPORT(vfs_access) int immu_js_access(const char *name);                   /* 1 exists, 0 not, -1 error */
IMMU_IMPORT(vfs_now) double immu_js_now(void);                                  /* milliseconds since 1970 */
IMMU_IMPORT(vfs_random) void immu_js_random(void *buf, int n);

typedef struct {
  sqlite3_file base;
  int id;
} immu_wasm_file;

static int g_iocap = 0;

static int w_close(sqlite3_file *f) {
  immu_wasm_file *p = (immu_wasm_file *)f;
  int rc = p->id ? immu_js_close(p->id) : SQLITE_OK;
  p->id = 0;
  return rc;
}

static int w_read(sqlite3_file *f, void *buf, int n, sqlite3_int64 off) {
  int got = immu_js_read(((immu_wasm_file *)f)->id, buf, n, (double)off);
  if (got < 0 || got > n) return SQLITE_IOERR_READ;
  if (got < n) {
    memset((char *)buf + got, 0, (size_t)(n - got));
    return SQLITE_IOERR_SHORT_READ;
  }
  return SQLITE_OK;
}

static int w_write(sqlite3_file *f, const void *buf, int n, sqlite3_int64 off) {
  return immu_js_write(((immu_wasm_file *)f)->id, buf, n, (double)off) == SQLITE_OK ? SQLITE_OK : SQLITE_IOERR_WRITE;
}

static int w_truncate(sqlite3_file *f, sqlite3_int64 size) {
  return immu_js_truncate(((immu_wasm_file *)f)->id, (double)size) == SQLITE_OK ? SQLITE_OK : SQLITE_IOERR_TRUNCATE;
}

static int w_sync(sqlite3_file *f, int flags) {
  return immu_js_sync(((immu_wasm_file *)f)->id, flags) == SQLITE_OK ? SQLITE_OK : SQLITE_IOERR_FSYNC;
}

static int w_size(sqlite3_file *f, sqlite3_int64 *size) {
  double s = immu_js_size(((immu_wasm_file *)f)->id);
  if (s < 0) return SQLITE_IOERR_FSTAT;
  *size = (sqlite3_int64)s;
  return SQLITE_OK;
}

static int w_lock(sqlite3_file *f, int level) {
  (void)f;
  (void)level;
  return SQLITE_OK;
}

static int w_check_reserved(sqlite3_file *f, int *out) {
  (void)f;
  *out = 0;
  return SQLITE_OK;
}

static int w_file_control(sqlite3_file *f, int op, void *arg) {
  (void)f;
  (void)op;
  (void)arg;
  return SQLITE_NOTFOUND;
}

static int w_sector_size(sqlite3_file *f) {
  (void)f;
  return 4096;
}

static int w_device_characteristics(sqlite3_file *f) {
  (void)f;
  return g_iocap;
}

/* iVersion 1: no shared memory. WAL works because immu_wasm_open puts every
   connection in exclusive locking mode. */
static const sqlite3_io_methods w_methods = {
    1,       w_close,          w_read,           w_write,       w_truncate,
    w_sync,  w_size,           w_lock,           w_lock,        w_check_reserved,
    w_file_control, w_sector_size, w_device_characteristics,
    0, 0, 0, 0, 0, 0};

static int w_open(sqlite3_vfs *vfs, sqlite3_filename name, sqlite3_file *f, int flags, int *out_flags) {
  immu_wasm_file *p = (immu_wasm_file *)f;
  (void)vfs;
  p->base.pMethods = 0;
  p->id = 0;
  /* Temporary files have no name. The build keeps them in memory
     (SQLITE_TEMP_STORE=3), so SQLite does not ask for one. */
  if (!name) return SQLITE_CANTOPEN;
  p->id = immu_js_open(name, flags);
  if (p->id <= 0) {
    p->id = 0;
    return SQLITE_CANTOPEN;
  }
  p->base.pMethods = &w_methods;
  if (out_flags) *out_flags = flags;
  return SQLITE_OK;
}

static int w_delete(sqlite3_vfs *vfs, const char *name, int sync_dir) {
  (void)vfs;
  return immu_js_delete(name, sync_dir) == SQLITE_OK ? SQLITE_OK : SQLITE_IOERR_DELETE;
}

static int w_access(sqlite3_vfs *vfs, const char *name, int flags, int *out) {
  int r = immu_js_access(name);
  (void)vfs;
  (void)flags;
  if (r < 0) return SQLITE_IOERR_ACCESS;
  *out = r;
  return SQLITE_OK;
}

static int w_full_pathname(sqlite3_vfs *vfs, const char *name, int n, char *out) {
  (void)vfs;
  sqlite3_snprintf(n, out, "%s", name);
  return SQLITE_OK;
}

static int w_randomness(sqlite3_vfs *vfs, int n, char *out) {
  (void)vfs;
  immu_js_random(out, n);
  return n;
}

static int w_sleep(sqlite3_vfs *vfs, int micros) {
  (void)vfs;
  return micros;
}

static int w_current_time_int64(sqlite3_vfs *vfs, sqlite3_int64 *out) {
  (void)vfs;
  /* Julian day number in milliseconds; 1970-01-01 is day 2440587.5. */
  *out = (sqlite3_int64)immu_js_now() + (sqlite3_int64)210866760000000;
  return SQLITE_OK;
}

static int w_current_time(sqlite3_vfs *vfs, double *out) {
  sqlite3_int64 t;
  w_current_time_int64(vfs, &t);
  *out = (double)t / 86400000.0;
  return SQLITE_OK;
}

static int w_last_error(sqlite3_vfs *vfs, int n, char *out) {
  (void)vfs;
  (void)n;
  (void)out;
  return 0;
}

static sqlite3_vfs w_vfs = {
    2, sizeof(immu_wasm_file), 512, 0, "immu-host", 0,
    w_open, w_delete, w_access, w_full_pathname,
    0, 0, 0, 0, /* no dlopen */
    w_randomness, w_sleep, w_current_time, w_last_error, w_current_time_int64,
    0, 0, 0};

int sqlite3_os_init(void) { return sqlite3_vfs_register(&w_vfs, 1); }
int sqlite3_os_end(void) { return SQLITE_OK; }

static int64_t w_clock(void *ctx) {
  (void)ctx;
  return (int64_t)(immu_js_now() / 1000.0);
}

/* Open name through the host VFS and register the extension on the
   connection, with the host's clock for transaction timestamps (there is no
   operating-system clock). The connection is returned in *out even on
   failure, as sqlite3_open_v2 does, so the caller can read the message and
   must close it. */
IMMU_EXPORT(immu_wasm_open) int immu_wasm_open(const char *name, int flags, sqlite3 **out) {
  int rc = sqlite3_open_v2(name, out, flags, 0);
  if (rc == SQLITE_OK) rc = sqlite3_extended_result_codes(*out, 1);
  /* Before anything reads the file: this VFS has no locks and no shared
     memory, so the connection owns the file. Exclusive mode says so to
     SQLite, and it is what makes WAL possible here (the WAL index is then
     kept on the heap). */
  if (rc == SQLITE_OK) rc = sqlite3_exec(*out, "PRAGMA locking_mode = EXCLUSIVE", 0, 0, 0);
  if (rc == SQLITE_OK) rc = immu_register(*out);
  if (rc == SQLITE_OK) rc = immu_set_clock(*out, w_clock, 0);
  return rc;
}

/* What xDeviceCharacteristics reports (SQLITE_IOCAP_* bits). 0 by default:
   the host claims nothing about its storage. */
IMMU_EXPORT(immu_wasm_set_iocap) void immu_wasm_set_iocap(int bits) { g_iocap = bits; }

/* SQLITE_TRANSIENT cannot be written by the host as a function pointer. */
IMMU_EXPORT(immu_wasm_bind_text) int immu_wasm_bind_text(sqlite3_stmt *st, int i, const char *z, int n) {
  return sqlite3_bind_text(st, i, z, n, SQLITE_TRANSIENT);
}

IMMU_EXPORT(immu_wasm_bind_blob) int immu_wasm_bind_blob(sqlite3_stmt *st, int i, const void *p, int n) {
  return sqlite3_bind_blob(st, i, n ? p : "", n, SQLITE_TRANSIENT);
}
