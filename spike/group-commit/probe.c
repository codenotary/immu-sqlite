/* SPDX-License-Identifier: AGPL-3.0-only */
/* Probe for plan-change 52 (docs/decisions/group-commit.md): can an extension
   flush the WAL itself, and switch `synchronous` from a function?
   Build and run from the repository root:
     mkdir -p build/pc52 && cc -O1 -Ibuild/sqlite-amalgamation-3540100 \
       spike/group-commit/probe.c build/sqlite3.o -o build/pc52/probe && (cd build/pc52 && ./probe) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include "sqlite3.h"

static double now(void) { struct timeval t; gettimeofday(&t, 0); return t.tv_sec + t.tv_usec / 1e6; }
static void x(sqlite3 *db, const char *sql) {
  char *e = 0;
  if (sqlite3_exec(db, sql, 0, 0, &e) != SQLITE_OK) { printf("  ERROR %s: %s\n", sql, e); sqlite3_free(e); }
}
static int wal_sync(sqlite3 *db) {
  sqlite3_file *f = 0;
  int rc = sqlite3_file_control(db, "main", SQLITE_FCNTL_JOURNAL_POINTER, &f);
  if (rc != SQLITE_OK) return rc;
  if (!f || !f->pMethods) return SQLITE_MISUSE;
  return f->pMethods->xSync(f, SQLITE_SYNC_FULL);
}
static void fn_setsync(sqlite3_context *c, int n, sqlite3_value **v) {
  sqlite3 *db = sqlite3_context_db_handle(c);
  char *e = 0;
  int rc = sqlite3_exec(db, sqlite3_value_int(v[0]) ? "PRAGMA main.synchronous = NORMAL" : "PRAGMA main.synchronous = FULL", 0, 0, &e);
  (void)n;
  if (rc != SQLITE_OK) { sqlite3_result_error(c, e ? e : "error", -1); sqlite3_free(e); return; }
  sqlite3_result_int(c, rc);
}
static void fn_flush(sqlite3_context *c, int n, sqlite3_value **v) {
  (void)n; (void)v;
  sqlite3_result_int(c, wal_sync(sqlite3_context_db_handle(c)));
}
static void show(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) != SQLITE_OK) { printf("  %s -> prepare error: %s\n", sql, sqlite3_errmsg(db)); return; }
  int rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) printf("  %s -> %s\n", sql, sqlite3_column_text(st, 0));
  else printf("  %s -> rc %d %s\n", sql, rc, sqlite3_errmsg(db));
  sqlite3_finalize(st);
}
static double run(sqlite3 *db, int n, int batch) { /* batch 0: no explicit sync */
  double t = now();
  for (int i = 0; i < n; i++) {
    x(db, "INSERT INTO t(v) VALUES (randomblob(200))");
    if (batch && (i + 1) % batch == 0 && wal_sync(db) != SQLITE_OK) printf("  sync failed\n");
  }
  return n / (now() - t);
}
int main(void) {
  sqlite3 *db;
  remove("probe.db"); remove("probe.db-wal"); remove("probe.db-shm");
  sqlite3_open("probe.db", &db);
  sqlite3_create_function(db, "setsync", 1, SQLITE_UTF8, 0, fn_setsync, 0, 0);
  sqlite3_create_function(db, "flush", 0, SQLITE_UTF8, 0, fn_flush, 0, 0);
  printf("sqlite %s\n", sqlite3_libversion());
  printf("1. before WAL mode / before first use: wal_sync rc = %d\n", wal_sync(db));
  x(db, "PRAGMA journal_mode = WAL; PRAGMA fullfsync = ON; PRAGMA checkpoint_fullfsync = ON; PRAGMA wal_autocheckpoint = 0;"
        "CREATE TABLE t(id INTEGER PRIMARY KEY, v BLOB)");
  printf("2. table-valued pragmas\n");
  show(db, "SELECT journal_mode FROM pragma_journal_mode");
  show(db, "SELECT synchronous FROM pragma_synchronous('main')");
  printf("3. PRAGMA synchronous from inside a function\n");
  show(db, "SELECT setsync(1)");
  show(db, "SELECT synchronous FROM pragma_synchronous('main')");
  x(db, "BEGIN IMMEDIATE");
  show(db, "SELECT setsync(0)");
  x(db, "ROLLBACK");
  show(db, "SELECT synchronous FROM pragma_synchronous('main')");
  show(db, "SELECT setsync(0) FROM t LIMIT 1");
  show(db, "SELECT setsync(0)");
  show(db, "SELECT synchronous FROM pragma_synchronous('main')");
  printf("4. commits per second, one connection, fullfsync on\n");
  x(db, "PRAGMA synchronous = FULL");
  printf("  FULL, every commit flushed by SQLite:        %8.0f\n", run(db, 300, 0));
  x(db, "PRAGMA synchronous = NORMAL");
  printf("  NORMAL, no flush:                            %8.0f\n", run(db, 20000, 0));
  printf("  NORMAL + xSync on the WAL after every commit: %8.0f\n", run(db, 300, 1));
  printf("  NORMAL + xSync after every 8 commits:        %8.0f\n", run(db, 2400, 8));
  printf("  NORMAL + xSync after every 16 commits:       %8.0f\n", run(db, 4800, 16));
  printf("5. flush from SQL, and from a second connection\n");
  show(db, "SELECT flush()");
  sqlite3 *db2; sqlite3_open("probe.db", &db2);
  printf("  second connection before it read anything: rc = %d\n", wal_sync(db2));
  x(db2, "SELECT count(*) FROM t");
  printf("  second connection after a read:            rc = %d\n", wal_sync(db2));
  double t = now(); for (int i = 0; i < 50; i++) wal_sync(db2);
  printf("  50 xSync calls from the second connection: %.1f ms each\n", (now() - t) * 1000 / 50);
  x(db, "PRAGMA synchronous = NORMAL");
  t = now();
  for (int i = 0; i < 300; i++) { x(db, "INSERT INTO t(v) VALUES (randomblob(200))"); if (wal_sync(db2) != SQLITE_OK) printf("  sync failed\n"); }
  printf("  NORMAL commit on connection 1, xSync on connection 2: %.0f per second\n", 300 / (now() - t));
  printf("6. PRAGMA from a function while a read statement is active\n");
  show(db, "SELECT setsync(0) FROM t LIMIT 1");
  show(db, "SELECT synchronous FROM pragma_synchronous('main')");
  sqlite3_close(db2); sqlite3_close(db);
  return 0;
}
