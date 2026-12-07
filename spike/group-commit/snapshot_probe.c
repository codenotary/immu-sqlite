/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Plan-change 52, step 2: does a statement that only calls a function hold a
 * read snapshot? It does not: SELECT f() has no read transaction of its own,
 * so two statements inside f() can see different commits. A publication
 * function that must read one snapshot has to hold it itself.
 *
 * Build: cc -O1 -Ibuild/sqlite-amalgamation-3540100 spike/group-commit/snapshot_probe.c build/sqlite3.o -o build/pc52/snapshot_probe
 * Run:   build/pc52/snapshot_probe build/pc52/snapshot_probe.db
 */
#include "sqlite3.h"
#include <stdio.h>
static sqlite3 *other;
/* txn state at entry; run an inner read; state after; let another connection commit; inner read again */
static void probe(sqlite3_context *c, int n, sqlite3_value **v) {
  sqlite3 *db = sqlite3_context_db_handle(c);
  sqlite3_stmt *st; int s0, s1, a = -1, b = -1; (void)n; (void)v;
  s0 = sqlite3_txn_state(db, "main");
  sqlite3_prepare_v2(db, "SELECT max(x) FROM t", -1, &st, 0);
  if (sqlite3_step(st) == SQLITE_ROW) a = sqlite3_column_int(st, 0);
  sqlite3_finalize(st);
  s1 = sqlite3_txn_state(db, "main");
  sqlite3_exec(other, "INSERT INTO t VALUES (99)", 0, 0, 0);
  sqlite3_prepare_v2(db, "SELECT max(x) FROM t", -1, &st, 0);
  if (sqlite3_step(st) == SQLITE_ROW) b = sqlite3_column_int(st, 0);
  sqlite3_finalize(st);
  printf("txn state at entry %d, after the first inner read %d; first read max %d, second read max %d\n", s0, s1, a, b);
  sqlite3_result_int(c, b);
}
int main(int argc, char **argv) {
  sqlite3 *db; (void)argc;
  remove(argv[1]);
  sqlite3_open(argv[1], &db); sqlite3_open(argv[1], &other);
  sqlite3_exec(db, "PRAGMA journal_mode=WAL; CREATE TABLE t(x); INSERT INTO t VALUES (1)", 0, 0, 0);
  sqlite3_create_function(db, "probe", 0, SQLITE_UTF8, 0, probe, 0, 0);
  printf("SELECT probe():\n  "); sqlite3_exec(db, "SELECT probe()", 0, 0, 0);
  sqlite3_exec(other, "DELETE FROM t WHERE x = 99", 0, 0, 0);
  printf("SELECT probe() FROM t LIMIT 1 (the outer statement reads):\n  "); sqlite3_exec(db, "SELECT probe() FROM t LIMIT 1", 0, 0, 0);
  return 0;
}
