/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Gate D tests: transaction boundary detection.
 *
 * Usage: test_boundary <scratch-dir>
 * Runs every case for both mechanisms (hooks = the plan, dataversion = the
 * alternative) in journal_mode DELETE and WAL. Exit status reflects the
 * plan's mechanism only; the alternative is reported separately.
 */
#define _POSIX_C_SOURCE 200809L
#include "boundary.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *g_dir, *g_jmode, *g_mech_name;
static int g_mech;
static int g_pass[3], g_fail[3];

#define CHECK(cond, ...)                                                 \
  do {                                                                   \
    int c_ = (cond);                                                     \
    if (c_) g_pass[g_mech]++; else g_fail[g_mech]++;                     \
    printf("  %s [%s/%s] ", c_ ? "ok  " : "FAIL", g_mech_name, g_jmode); \
    printf(__VA_ARGS__);                                                 \
    printf("\n");                                                        \
  } while (0)


/* ---- Fault-injecting VFS shim (test only) ----
   Wraps the default VFS. When armed with N, the Nth following xWrite fails
   with SQLITE_FULL, or the Nth following xSync with SQLITE_IOERR_FSYNC. Used to make COMMIT fail
   after the commit hook has run. */
static int g_fail_write, g_fail_sync, g_faults_hit;
typedef struct { sqlite3_file base; sqlite3_file *real; } FFile;
static sqlite3_vfs *g_real_vfs;

#define REAL(f) (((FFile *)(f))->real)
static int f_close(sqlite3_file *f) { int rc = REAL(f)->pMethods->xClose(REAL(f)); sqlite3_free(REAL(f)); return rc; }
static int f_read(sqlite3_file *f, void *b, int n, sqlite3_int64 o) { return REAL(f)->pMethods->xRead(REAL(f), b, n, o); }
static int f_write(sqlite3_file *f, const void *b, int n, sqlite3_int64 o) {
  if (g_fail_write && --g_fail_write == 0) { g_faults_hit++; return SQLITE_FULL; }
  return REAL(f)->pMethods->xWrite(REAL(f), b, n, o);
}
static int f_truncate(sqlite3_file *f, sqlite3_int64 s) { return REAL(f)->pMethods->xTruncate(REAL(f), s); }
static int f_sync(sqlite3_file *f, int fl) {
  if (g_fail_sync && --g_fail_sync == 0) { g_faults_hit++; return SQLITE_IOERR_FSYNC; }
  return REAL(f)->pMethods->xSync(REAL(f), fl);
}
static int f_size(sqlite3_file *f, sqlite3_int64 *s) { return REAL(f)->pMethods->xFileSize(REAL(f), s); }
static int f_lock(sqlite3_file *f, int l) { return REAL(f)->pMethods->xLock(REAL(f), l); }
static int f_unlock(sqlite3_file *f, int l) { return REAL(f)->pMethods->xUnlock(REAL(f), l); }
static int f_reserved(sqlite3_file *f, int *r) { return REAL(f)->pMethods->xCheckReservedLock(REAL(f), r); }
static int f_fcntl(sqlite3_file *f, int op, void *a) { return REAL(f)->pMethods->xFileControl(REAL(f), op, a); }
static int f_sector(sqlite3_file *f) { return REAL(f)->pMethods->xSectorSize(REAL(f)); }
static int f_devchar(sqlite3_file *f) { return REAL(f)->pMethods->xDeviceCharacteristics(REAL(f)); }
static int f_shmmap(sqlite3_file *f, int i, int sz, int ext, void volatile **pp) { return REAL(f)->pMethods->xShmMap(REAL(f), i, sz, ext, pp); }
static int f_shmlock(sqlite3_file *f, int o, int n, int fl) { return REAL(f)->pMethods->xShmLock(REAL(f), o, n, fl); }
static void f_shmbarrier(sqlite3_file *f) { REAL(f)->pMethods->xShmBarrier(REAL(f)); }
static int f_shmunmap(sqlite3_file *f, int d) { return REAL(f)->pMethods->xShmUnmap(REAL(f), d); }
static int f_fetch(sqlite3_file *f, sqlite3_int64 o, int n, void **pp) { return REAL(f)->pMethods->xFetch(REAL(f), o, n, pp); }
static int f_unfetch(sqlite3_file *f, sqlite3_int64 o, void *p) { return REAL(f)->pMethods->xUnfetch(REAL(f), o, p); }
static const sqlite3_io_methods f_methods = {
  3, f_close, f_read, f_write, f_truncate, f_sync, f_size, f_lock, f_unlock, f_reserved,
  f_fcntl, f_sector, f_devchar, f_shmmap, f_shmlock, f_shmbarrier, f_shmunmap, f_fetch, f_unfetch};

static int fv_open(sqlite3_vfs *v, const char *name, sqlite3_file *f, int flags, int *out) {
  FFile *ff = (FFile *)f;
  int rc;
  (void)v;
  ff->real = sqlite3_malloc(g_real_vfs->szOsFile);
  if (!ff->real) return SQLITE_NOMEM;
  memset(ff->real, 0, g_real_vfs->szOsFile);
  rc = g_real_vfs->xOpen(g_real_vfs, name, ff->real, flags, out);
  if (rc != SQLITE_OK || !ff->real->pMethods) {
    sqlite3_free(ff->real);
    ff->base.pMethods = 0;
    return rc;
  }
  ff->base.pMethods = &f_methods;
  return SQLITE_OK;
}
static int fv_delete(sqlite3_vfs *v, const char *n, int d) { (void)v; return g_real_vfs->xDelete(g_real_vfs, n, d); }
static int fv_access(sqlite3_vfs *v, const char *n, int fl, int *r) { (void)v; return g_real_vfs->xAccess(g_real_vfs, n, fl, r); }
static int fv_fullpath(sqlite3_vfs *v, const char *n, int nb, char *o) { (void)v; return g_real_vfs->xFullPathname(g_real_vfs, n, nb, o); }
static int fv_random(sqlite3_vfs *v, int n, char *o) { (void)v; return g_real_vfs->xRandomness(g_real_vfs, n, o); }
static int fv_sleep(sqlite3_vfs *v, int us) { (void)v; return g_real_vfs->xSleep(g_real_vfs, us); }
static int fv_time(sqlite3_vfs *v, double *t) { (void)v; return g_real_vfs->xCurrentTime(g_real_vfs, t); }
static int fv_lasterr(sqlite3_vfs *v, int n, char *b) { (void)v; return g_real_vfs->xGetLastError(g_real_vfs, n, b); }
static int fv_time64(sqlite3_vfs *v, sqlite3_int64 *t) { (void)v; return g_real_vfs->xCurrentTimeInt64(g_real_vfs, t); }
static sqlite3_vfs g_faulty = {2, 0, 1024, 0, "faulty", 0, fv_open, fv_delete, fv_access, fv_fullpath,
                               0, 0, 0, 0, fv_random, fv_sleep, fv_time, fv_lasterr, fv_time64, 0, 0, 0};

static void install_faulty_vfs(void) {
  g_real_vfs = sqlite3_vfs_find(0);
  g_faulty.szOsFile = (int)sizeof(FFile);
  g_faulty.mxPathname = g_real_vfs->mxPathname;
  sqlite3_vfs_register(&g_faulty, 1); /* default for every connection in this test */
}

static int is_hooks(void) { return g_mech == BOUNDARY_HOOKS; }

static int run(sqlite3 *db, const char *sql) {
  char *err = 0;
  int rc = sqlite3_exec(db, sql, 0, 0, &err);
  if (rc != SQLITE_OK) {
    printf("    (sql error on \"%.60s\": %s)\n", sql, err ? err : "?");
    sqlite3_free(err);
  }
  return rc;
}

static int run_quiet(sqlite3 *db, const char *sql, char *err, size_t n) {
  char *e = 0;
  int rc = sqlite3_exec(db, sql, 0, 0, &e);
  snprintf(err, n, "%s", e ? e : "");
  sqlite3_free(e);
  return rc;
}

static sqlite3 *open_conn(const char *path) {
  sqlite3 *db;
  char p[200];
  if (sqlite3_open(path, &db) != SQLITE_OK) exit(2);
  bd_register(db, g_mech);
  snprintf(p, sizeof p, "PRAGMA busy_timeout = 2000; PRAGMA journal_mode = %s; PRAGMA synchronous = FULL;",
           g_jmode);
  run(db, p);
  return db;
}

static sqlite3 *fresh(const char *name, char *path, size_t n) {
  sqlite3 *db;
  char b[1100];
  snprintf(path, n, "%s/%s-%s-%s.db", g_dir, name, g_mech_name, g_jmode);
  unlink(path);
  snprintf(b, sizeof b, "%s-journal", path); unlink(b);
  snprintf(b, sizeof b, "%s-wal", path); unlink(b);
  snprintf(b, sizeof b, "%s-shm", path); unlink(b);
  db = open_conn(path);
  bd_init_schema(db);
  run(db,
      "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT NOT NULL UNIQUE) STRICT;"
      "CREATE TRIGGER t_ai AFTER INSERT ON t BEGIN SELECT immu_record(NEW.v); END;");
  return db;
}

/* Ledger as "1:a,b|2:c" (entries only, read directly). */
static void ledger(sqlite3 *db, char *out, size_t n) {
  sqlite3_stmt *st;
  sqlite3_int64 last = -1;
  size_t o = 0;
  out[0] = 0;
  sqlite3_prepare_v2(db, "SELECT tx_id, value FROM _immu_entries ORDER BY tx_id, idx", -1, &st, 0);
  while (sqlite3_step(st) == SQLITE_ROW && o + 64 < n) {
    sqlite3_int64 tx = sqlite3_column_int64(st, 0);
    const char *v = (const char *)sqlite3_column_text(st, 1);
    if (tx != last)
      o += snprintf(out + o, n - o, "%s%lld:%s", last == -1 ? "" : "|", tx, v);
    else
      o += snprintf(out + o, n - o, ",%s", v);
    last = tx;
  }
  sqlite3_finalize(st);
}

static void expect_ledger(sqlite3 *db, const char *want, const char *label) {
  char got[8192];
  ledger(db, got, sizeof got);
  CHECK(strcmp(got, want) == 0, "%s: ledger \"%s\" (want \"%s\")", label, got, want);
}

static sqlite3_int64 scalar(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st;
  sqlite3_int64 v = -1;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
    v = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return v;
}

static int g_host_calls, g_host_veto;
static int host_hook(void *arg) {
  (void)arg;
  g_host_calls++;
  return g_host_veto;
}

/* D1 */
static void d1_consecutive(void) {
  char path[1024], buf[64];
  sqlite3 *db = fresh("d1", path, sizeof path);
  int i;
  printf(" D1 two consecutive transactions are always seen as two\n");
  run(db, "INSERT INTO t (v) VALUES ('a')");
  run(db, "INSERT INTO t (v) VALUES ('b')");
  expect_ledger(db, "1:a|2:b", "two autocommit inserts");
  run(db, "BEGIN; INSERT INTO t (v) VALUES ('c'); COMMIT; BEGIN; INSERT INTO t (v) VALUES ('d'); COMMIT;");
  expect_ledger(db, "1:a|2:b|3:c|4:d", "two explicit transactions back to back");
  for (i = 0; i < 50; i++) {
    snprintf(buf, sizeof buf, "INSERT INTO t (v) VALUES ('n%02d')", i);
    run(db, buf);
  }
  CHECK(scalar(db, "SELECT count(*) FROM _immu_tx") == 54 &&
        scalar(db, "SELECT max(n_entries) FROM _immu_tx") == 1,
        "50 more autocommit inserts: %lld transactions, max %lld entries each (want 54, 1)",
        scalar(db, "SELECT count(*) FROM _immu_tx"), scalar(db, "SELECT max(n_entries) FROM _immu_tx"));
  sqlite3_close(db);
}

/* D2 */
static void d2_one_tx(void) {
  char path[1024];
  sqlite3 *db = fresh("d2", path, sizeof path);
  printf(" D2 several statements in one transaction are seen as one\n");
  run(db, "BEGIN; INSERT INTO t (v) VALUES ('a'); INSERT INTO t (v) VALUES ('b');"
          "INSERT INTO t (v) VALUES ('c'), ('d'); COMMIT;");
  expect_ledger(db, "1:a,b,c,d", "four rows in three statements");
  run(db, "BEGIN; INSERT INTO t (v) VALUES ('e'); SELECT count(*) FROM t; INSERT INTO t (v) VALUES ('f'); COMMIT;");
  expect_ledger(db, "1:a,b,c,d|2:e,f", "reads between writes do not split");
  sqlite3_close(db);
}

/* D3: a host installs its own commit hook with sqlite3_commit_hook. */
static void d3_displaced(void) {
  char path[1024], err[512];
  sqlite3 *db = fresh("d3a", path, sizeof path);
  int rc;
  printf(" D3 a host installs its own commit hook\n");

  run(db, "INSERT INTO t (v) VALUES ('a')");
  g_host_calls = 0;
  g_host_veto = 0;
  sqlite3_commit_hook(db, host_hook, &g_host_calls);
  rc = run_quiet(db, "INSERT INTO t (v) VALUES ('p')", err, sizeof err);
  if (is_hooks())
    CHECK(rc != SQLITE_OK && strstr(err, "hook was replaced"),
          "between transactions: next write detects it and fails: %s", rc ? err : "succeeded");
  else
    CHECK(rc == SQLITE_OK, "between transactions: next write succeeds (no hooks used)%s%s",
          rc ? ": " : "", rc ? err : "");
  rc = run_quiet(db, "INSERT INTO t (v) VALUES ('q')", err, sizeof err);
  CHECK(rc == SQLITE_OK, "the write after that succeeds%s%s", rc ? ": " : "", rc ? err : "");
  expect_ledger(db, is_hooks() ? "1:a|2:q" : "1:a|2:p|3:q", "ledger");
  printf("    host hook calls: %d (%s)\n", g_host_calls,
         is_hooks() ? "our re-registration displaced it again" : "host hook left alone");
  sqlite3_close(db);

  /* The dangerous order: a hook is installed inside a transaction, so that
     transaction's commit is not seen by our hook. */
  db = fresh("d3b", path, sizeof path);
  run(db, "BEGIN; INSERT INTO t (v) VALUES ('a1');");
  sqlite3_commit_hook(db, host_hook, &g_host_calls);
  run(db, "COMMIT");
  run(db, "BEGIN");
  rc = run_quiet(db, "INSERT INTO t (v) VALUES ('a2')", err, sizeof err);
  if (is_hooks()) {
    CHECK(rc != SQLITE_OK && strstr(err, "hook was replaced"),
          "commit happened unseen: next write in the next tx fails: %s", rc ? err : "succeeded");
    rc = run_quiet(db, "INSERT INTO t (v) VALUES ('a3')", err, sizeof err);
    CHECK(rc != SQLITE_OK && strstr(err, "hook was replaced"),
          "connection stays poisoned until the transaction ends: %s", rc ? err : "succeeded");
  } else {
    CHECK(rc == SQLITE_OK, "commit happened unseen: next write succeeds");
    run(db, "INSERT INTO t (v) VALUES ('a3')");
  }
  run(db, "COMMIT");
  rc = run_quiet(db, "INSERT INTO t (v) VALUES ('a4')", err, sizeof err);
  CHECK(rc == SQLITE_OK, "after the transaction ends, writes work again%s%s", rc ? ": " : "", rc ? err : "");
  expect_ledger(db, is_hooks() ? "1:a1|2:a4" : "1:a1|2:a2,a3|3:a4",
                "tx 1 gained no entries after its commit");
  sqlite3_close(db);
}

/* D4: chaining. */
static void d4_chain(void) {
  char path[1024], err[512];
  sqlite3 *db = fresh("d4", path, sizeof path);
  int rc;
  printf(" D4 a host hook and ours both run (%s)\n",
         is_hooks() ? "immu_chain_commit_hook" : "host uses sqlite3_commit_hook directly");
  g_host_calls = 0;
  g_host_veto = 0;
  if (is_hooks())
    immu_chain_commit_hook(db, host_hook, &g_host_calls);
  else
    sqlite3_commit_hook(db, host_hook, &g_host_calls);
  run(db, "INSERT INTO t (v) VALUES ('a')");
  run(db, "BEGIN; INSERT INTO t (v) VALUES ('b'); INSERT INTO t (v) VALUES ('c'); COMMIT;");
  run(db, "INSERT INTO t (v) VALUES ('d')");
  CHECK(g_host_calls == 3, "host hook ran on every commit: %d calls (want 3)", g_host_calls);
  expect_ledger(db, "1:a|2:b,c|3:d", "ledger correct with host hook present");
  g_host_veto = 1;
  rc = run_quiet(db, "INSERT INTO t (v) VALUES ('e')", err, sizeof err);
  CHECK(rc != SQLITE_OK, "host hook vetoes the commit: %s", rc ? err : "succeeded");
  g_host_veto = 0;
  run(db, "INSERT INTO t (v) VALUES ('f')");
  expect_ledger(db, "1:a|2:b,c|3:d|4:f", "vetoed tx absent, next tx reuses id 4");
  sqlite3_close(db);
}

/* D6: COMMIT fails with SQLITE_BUSY and the transaction stays open. */
static void d6_busy_commit(void) {
  char path[1024], err[512];
  sqlite3 *w, *r;
  int rc;
  if (strcmp(g_jmode, "delete") != 0) {
    printf(" D6 COMMIT returns SQLITE_BUSY: rollback-journal mode only (WAL readers do not block COMMIT)\n");
    return;
  }
  printf(" D6 COMMIT returns SQLITE_BUSY, transaction stays open, more writes, COMMIT again\n");
  w = fresh("d6", path, sizeof path);
  r = open_conn(path);
  run(w, "INSERT INTO t (v) VALUES ('a')");
  run(w, "PRAGMA busy_timeout = 0");
  run(w, "BEGIN; INSERT INTO t (v) VALUES ('x1');");
  run(r, "BEGIN; SELECT count(*) FROM t;"); /* reader holds SHARED */
  rc = run_quiet(w, "COMMIT", err, sizeof err);
  CHECK(rc == SQLITE_BUSY && !sqlite3_get_autocommit(w),
        "first COMMIT: rc=%d (%s), transaction still open: %s", rc, err,
        sqlite3_get_autocommit(w) ? "no" : "yes");
  run(w, "INSERT INTO t (v) VALUES ('x2')");
  run(r, "COMMIT");
  rc = run_quiet(w, "COMMIT", err, sizeof err);
  CHECK(rc == SQLITE_OK, "second COMMIT succeeds%s%s", rc ? ": " : "", err);
  expect_ledger(w, "1:a|2:x1,x2", "one SQLite transaction = one immudb transaction");
  sqlite3_close(r);
  sqlite3_close(w);
}

/* D7: spill + savepoint in one transaction must not look like a boundary. */
static void d7_spill_savepoint(void) {
  char path[1024], sql[256];
  sqlite3 *db = fresh("d7", path, sizeof path);
  int i;
  printf(" D7 one large transaction with cache spill and ROLLBACK TO stays one\n");
  run(db, "INSERT INTO t (v) VALUES ('a')");
  run(db, "PRAGMA cache_size = 10; BEGIN;");
  for (i = 0; i < 300; i++) {
    snprintf(sql, sizeof sql, "INSERT INTO t (v) VALUES ('s%04d-%0100d')", i, 0);
    run(db, sql);
  }
  run(db, "SAVEPOINT sp");
  for (i = 300; i < 600; i++) {
    snprintf(sql, sizeof sql, "INSERT INTO t (v) VALUES ('s%04d-%0100d')", i, 0);
    run(db, sql);
  }
  run(db, "ROLLBACK TO sp; RELEASE sp; INSERT INTO t (v) VALUES ('last'); COMMIT;");
  CHECK(scalar(db, "SELECT count(*) FROM _immu_tx") == 2 &&
        scalar(db, "SELECT n_entries FROM _immu_tx WHERE tx_id = 2") == 301,
        "%lld transactions, tx 2 has %lld entries (want 2, 301)",
        scalar(db, "SELECT count(*) FROM _immu_tx"), scalar(db, "SELECT n_entries FROM _immu_tx WHERE tx_id = 2"));
  sqlite3_close(db);
}

/* D8: another connection commits between our transactions. */
static void d8_other_connection(void) {
  char path[1024];
  sqlite3 *a = fresh("d8", path, sizeof path);
  sqlite3 *b = open_conn(path);
  printf(" D8 another connection commits between our transactions\n");
  run(a, "INSERT INTO t (v) VALUES ('a1')");
  run(b, "INSERT INTO t (v) VALUES ('b1')");
  run(a, "INSERT INTO t (v) VALUES ('a2')");
  run(b, "BEGIN; INSERT INTO t (v) VALUES ('b2'); INSERT INTO t (v) VALUES ('b3'); COMMIT;");
  run(a, "INSERT INTO t (v) VALUES ('a3')");
  expect_ledger(a, "1:a1|2:b1|3:a2|4:b2,b3|5:a3", "interleaved writers");
  sqlite3_close(b);
  sqlite3_close(a);
}

/* D9: rollback caused by a statement (INSERT OR ROLLBACK). */
static void d9_statement_rollback(void) {
  char path[1024], err[512];
  sqlite3 *db = fresh("d9", path, sizeof path);
  printf(" D9 a statement that rolls back the whole transaction (OR ROLLBACK)\n");
  run(db, "INSERT INTO t (v) VALUES ('a')");
  run(db, "BEGIN; INSERT INTO t (v) VALUES ('r1');");
  run_quiet(db, "INSERT OR ROLLBACK INTO t (v) VALUES ('a')", err, sizeof err);
  CHECK(sqlite3_get_autocommit(db), "transaction was rolled back by the statement (%s)", err);
  run(db, "INSERT INTO t (v) VALUES ('r2')");
  expect_ledger(db, "1:a|2:r2", "rolled-back tx absent, next tx is its own");
  sqlite3_close(db);
}


/* D10: COMMIT fails after the commit hook has run (injected I/O fault on
   the nth write or sync of the commit; all commit I/O follows the hook). */
static void d10_commit_fault(int kind, int nth) {
  char path[1024], err[512], name[32];
  sqlite3 *db;
  int rc, open_after;
  snprintf(name, sizeof name, "d10%c%d", kind ? 's' : 'w', nth);
  db = fresh(name, path, sizeof path);
  run(db, "INSERT INTO t (v) VALUES ('a')");
  run(db, "BEGIN; INSERT INTO t (v) VALUES ('x1');");
  g_faults_hit = 0;
  if (kind) g_fail_sync = nth; else g_fail_write = nth;
  rc = run_quiet(db, "COMMIT", err, sizeof err);
  g_fail_sync = g_fail_write = 0;
  open_after = !sqlite3_get_autocommit(db);
  printf(" D10 %s #%d during COMMIT: rc=%d (%s), fault %s, transaction %s\n",
         kind ? "xSync IOERR_FSYNC" : "xWrite FULL", nth, rc, rc ? err : "ok",
         g_faults_hit ? "hit" : "not reached", open_after ? "STILL OPEN" : "ended");
  if (!g_faults_hit) {
    CHECK(rc == SQLITE_OK, "commit had fewer operations; it succeeded normally");
    run(db, "INSERT INTO t (v) VALUES ('x2')");
    expect_ledger(db, "1:a|2:x1|3:x2", "normal commit, next tx separate");
  } else if (open_after) {
    run(db, "INSERT INTO t (v) VALUES ('x2')");
    rc = run_quiet(db, "COMMIT", err, sizeof err);
    CHECK(rc == SQLITE_OK, "retried COMMIT succeeds%s%s", rc ? ": " : "", err);
    expect_ledger(db, "1:a|2:x1,x2", "transaction stayed open: still one immudb transaction");
  } else {
    CHECK(scalar(db, "SELECT count(*) FROM t WHERE v = 'x1'") == 0,
          "transaction rolled back: data row x1 absent as well");
    run(db, "INSERT INTO t (v) VALUES ('x2')");
    expect_ledger(db, "1:a|2:x2", "transaction rolled back: x1 absent, next tx is its own");
  }
  {
    sqlite3_stmt *st;
    const char *ic = "?";
    if (sqlite3_prepare_v2(db, "PRAGMA integrity_check", -1, &st, 0) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW)
      ic = (const char *)sqlite3_column_text(st, 0);
    CHECK(strcmp(ic, "ok") == 0, "integrity_check: %s", ic);
    sqlite3_finalize(st);
  }
  sqlite3_close(db);
}

int main(int argc, char **argv) {
  const char *jmodes[] = {"delete", "wal"};
  struct { int m; const char *n; } mechs[] = {{BOUNDARY_HOOKS, "hooks"}, {BOUNDARY_DATA_VERSION, "dataversion"}};
  int i, j;
  if (argc != 2) {
    fprintf(stderr, "usage: %s <scratch-dir>\n", argv[0]);
    return 2;
  }
  setvbuf(stdout, 0, _IONBF, 0);
  install_faulty_vfs();
  g_dir = argv[1];
  printf("SQLite %s\n", sqlite3_libversion());
  for (i = 0; i < 2; i++) {
    g_mech = mechs[i].m;
    g_mech_name = mechs[i].n;
    for (j = 0; j < 2; j++) {
      g_jmode = jmodes[j];
      printf("\n== mechanism %s, journal_mode %s\n", g_mech_name, g_jmode);
      d1_consecutive();
      d2_one_tx();
      d3_displaced();
      d4_chain();
      d6_busy_commit();
      d7_spill_savepoint();
      d8_other_connection();
      d9_statement_rollback();
      {
        int k;
        for (k = 1; k <= 4; k++) d10_commit_fault(0, k);
        for (k = 1; k <= 3; k++) d10_commit_fault(1, k);
      }
    }
  }
  printf("\nhooks (original plan):        %d passed, %d failed\n", g_pass[BOUNDARY_HOOKS], g_fail[BOUNDARY_HOOKS]);
  printf("dataversion (current plan):   %d passed, %d failed\n", g_pass[BOUNDARY_DATA_VERSION],
         g_fail[BOUNDARY_DATA_VERSION]);
  /* Since 2026-11-15 the plan uses the data-version mechanism; both must pass. */
  return (g_fail[BOUNDARY_HOOKS] || g_fail[BOUNDARY_DATA_VERSION]) ? 1 : 0;
}
