/* SPDX-License-Identifier: AGPL-3.0-only
 *
 * Plan-change 54: how long the read transactions of immu-ship and of a full
 * audit stay open on a large ledger. Read only; run it on a copy.
 *
 *   readtx DB [batch]
 *
 * 1. immu-ship's step (ship/shipper/shipper.go): one read transaction with
 *    immu_head() and, for `batch` (256) consecutive transactions, immu_tx_alh
 *    and immu_export_tx. Timed at the start, the middle and the end of the
 *    ledger.
 * 2. SELECT count(*) FROM immu_audit, and FROM immu_check: one statement each,
 *    so one read transaction each.
 */
#include "immu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void ex(sqlite3 *db, const char *q) { char *e = 0; if (sqlite3_exec(db, q, 0, 0, &e) != SQLITE_OK) { fprintf(stderr, "%s: %s\n", q, e); exit(2); } }
static sqlite3_int64 one(sqlite3 *db, const char *q) {
  sqlite3_stmt *s; sqlite3_int64 v = -1;
  if (sqlite3_prepare_v2(db, q, -1, &s, 0) != SQLITE_OK) { fprintf(stderr, "%s: %s\n", q, sqlite3_errmsg(db)); exit(2); }
  if (sqlite3_step(s) == SQLITE_ROW) v = sqlite3_column_int64(s, 0);
  else { fprintf(stderr, "%s: %s\n", q, sqlite3_errmsg(db)); exit(2); }
  sqlite3_finalize(s); return v;
}

int main(int argc, char **argv) {
  sqlite3 *db; int batch = argc > 2 ? atoi(argv[2]) : 256;
  if (argc < 2) { fprintf(stderr, "usage: readtx DB [batch]\n"); return 2; }
  if (sqlite3_open_v2(argv[1], &db, SQLITE_OPEN_READWRITE, 0) != SQLITE_OK || immu_register(db) != SQLITE_OK) return 2;
  ex(db, "PRAGMA journal_mode = WAL; PRAGMA synchronous = FULL");
  sqlite3_int64 head = one(db, "SELECT max(tx_id) FROM _immu_tx"), entries = one(db, "SELECT count(*) FROM _immu_entries");
  printf("ledger: %lld transactions, %lld entries, batch %d\n", (long long)head, (long long)entries, batch);
  sqlite3_stmt *alh, *exp, *hd;
  sqlite3_prepare_v2(db, "SELECT immu_tx_alh(?1)", -1, &alh, 0);
  sqlite3_prepare_v2(db, "SELECT immu_export_tx(?1)", -1, &exp, 0);
  sqlite3_prepare_v2(db, "SELECT immu_head()", -1, &hd, 0);
  sqlite3_int64 starts[3] = { 1, head / 2, head - batch + 1 };
  const char *where[3] = { "start", "middle", "end" };
  for (int rep = 0; rep < 2; rep++)
    for (int w = 0; w < 3; w++) {
      long bytes = 0; double t0 = now();
      ex(db, "BEGIN");
      sqlite3_step(hd); sqlite3_reset(hd);
      for (sqlite3_int64 t = starts[w]; t < starts[w] + batch && t <= head; t++) {
        sqlite3_bind_int64(alh, 1, t); if (sqlite3_step(alh) != SQLITE_ROW) { fprintf(stderr, "alh %lld: %s\n", (long long)t, sqlite3_errmsg(db)); return 2; } sqlite3_reset(alh);
        sqlite3_bind_int64(exp, 1, t); if (sqlite3_step(exp) != SQLITE_ROW) { fprintf(stderr, "export %lld: %s\n", (long long)t, sqlite3_errmsg(db)); return 2; }
        bytes += sqlite3_column_bytes(exp, 0); sqlite3_reset(exp);
      }
      ex(db, "COMMIT");
      printf("shipper batch at the %-6s (tx %lld..): read transaction %.1f ms, %ld bytes exported%s\n", where[w], (long long)starts[w],
             1e3 * (now() - t0), bytes, rep ? "" : " (cold)");
    }
  double t0 = now(); sqlite3_int64 n = one(db, "SELECT count(*) FROM immu_audit");
  printf("SELECT count(*) FROM immu_audit: %.1f s, %lld rows\n", now() - t0, (long long)n);
  t0 = now(); n = one(db, "SELECT count(*) FROM immu_check");
  printf("SELECT count(*) FROM immu_check: %.1f s, %lld rows\n", now() - t0, (long long)n);
  sqlite3_finalize(alh); sqlite3_finalize(exp); sqlite3_finalize(hd); sqlite3_close(db);
  return 0;
}
