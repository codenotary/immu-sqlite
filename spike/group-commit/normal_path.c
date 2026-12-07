/* SPDX-License-Identifier: AGPL-3.0-only */
/* Plan-change 52, step 4: CPU cost of the normal path (switch never on).
   One connection, WAL, synchronous = FULL, fullfsync off; N small
   transactions (one insert and one update) on a 'versioned' table. Prints
   wall time and CPU time (user + system) per transaction. Small
   transactions make a per-transaction check as large as it can be.
   Built twice by normal_path.sh: against src/ before and after step 3.
     normal_path FILE N index(0|1) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include "sqlite3.h"
#include "immu.h"

static double wall(void) { struct timeval t; gettimeofday(&t, 0); return t.tv_sec + t.tv_usec / 1e6; }
static double cpu(void) {
  struct rusage r; getrusage(RUSAGE_SELF, &r);
  return r.ru_utime.tv_sec + r.ru_utime.tv_usec / 1e6 + r.ru_stime.tv_sec + r.ru_stime.tv_usec / 1e6;
}
static void ex(sqlite3 *db, const char *sql) {
  char *e = 0;
  if (sqlite3_exec(db, sql, 0, 0, &e) != SQLITE_OK) { fprintf(stderr, "%s: %s\n", sql, e); exit(2); }
}
int main(int argc, char **argv) {
  if (argc != 4) return 2;
  int n = atoi(argv[2]), idx = atoi(argv[3]);
  char f[4096];
  const char *suf[] = { "", "-wal", "-shm" };
  for (int i = 0; i < 3; i++) { snprintf(f, sizeof f, "%s%s", argv[1], suf[i]); remove(f); }
  sqlite3 *db;
  if (sqlite3_open(argv[1], &db) != SQLITE_OK || immu_register(db) != SQLITE_OK) return 2;
  ex(db, "PRAGMA journal_mode = WAL; PRAGMA synchronous = FULL; PRAGMA fullfsync = OFF; PRAGMA checkpoint_fullfsync = OFF");
  ex(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT, n INTEGER) STRICT");
  ex(db, idx ? "SELECT immu_init('np', '{\"index\": true}')" : "SELECT immu_init('np', '{\"index\": false}')");
  ex(db, "SELECT immu_enable('t', 'versioned')");
  ex(db, "INSERT INTO t VALUES (0, 'first', 0)");
  sqlite3_stmt *ins, *upd;
  if (sqlite3_prepare_v2(db, "INSERT INTO t VALUES (?1, 'a value of ordinary length for a row', ?1)", -1, &ins, 0) != SQLITE_OK) return 2;
  if (sqlite3_prepare_v2(db, "UPDATE t SET n = n + 1 WHERE id = ?1", -1, &upd, 0) != SQLITE_OK) return 2;
  double w0 = wall(), c0 = cpu();
  for (int i = 1; i <= n; i++) {
    ex(db, "BEGIN IMMEDIATE");
    sqlite3_bind_int(ins, 1, i); if (sqlite3_step(ins) != SQLITE_DONE) return 3; sqlite3_reset(ins);
    sqlite3_bind_int(upd, 1, i / 2); if (sqlite3_step(upd) != SQLITE_DONE) return 3; sqlite3_reset(upd);
    ex(db, "COMMIT");
  }
  double w = wall() - w0, c = cpu() - c0;
  printf("%.2f %.2f\n", w * 1e6 / n, c * 1e6 / n); /* microseconds per transaction: wall, cpu */
  sqlite3_finalize(ins); sqlite3_finalize(upd); sqlite3_close(db);
  return 0;
}
