/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Phase 3 extension functions for the shipper (decisions phase3-4 §1-4):
 * immu_head, immu_tx_alh, immu_record_state, immu_freeze, immu_unfreeze, and
 * that a frozen ledger refuses ledgered writes and every publication. The
 * export bytes are compared with immudb's in test_sql.c.
 */
#include "immu.h"
#include "immu_verify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
static char g_err[1024];
#define CHECK(c, ...)                                             \
  do {                                                            \
    checks++;                                                     \
    if (!(c)) {                                                   \
      failures++;                                                 \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);                 \
      printf(__VA_ARGS__);                                        \
      printf("\n");                                               \
    }                                                             \
  } while (0)

static int run(sqlite3 *db, const char *sql) {
  char *e = 0;
  int rc = sqlite3_exec(db, sql, 0, 0, &e);
  snprintf(g_err, sizeof g_err, "%s", e ? e : "");
  sqlite3_free(e);
  return rc;
}
#define MUST(db, sql) CHECK(run(db, sql) == SQLITE_OK, "%s -> %s", sql, g_err)
#define MUST_FAIL(db, sql, n) CHECK(run(db, sql) != SQLITE_OK && strstr(g_err, n), "%s should fail with '%s', got '%s'", sql, n, g_err)

static int blob(sqlite3 *db, const char *sql, unsigned char *out, int cap) {
  sqlite3_stmt *st;
  int n = -1;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
    n = sqlite3_column_bytes(st, 0);
    if (n <= cap) memcpy(out, sqlite3_column_blob(st, 0), (size_t)n);
  }
  sqlite3_finalize(st);
  return n;
}

static void hex(char *o, const unsigned char *p, int n) {
  int i;
  for (i = 0; i < n; i++) sprintf(o + 2 * i, "%02x", p[i]);
}

int main(int argc, char **argv) {
  sqlite3 *db;
  char path[1024], sql[512], h[100];
  unsigned char head[40], alh[32], empty[32];
  if (argc != 2) return 2;
  snprintf(path, sizeof path, "%s/transport.db", argv[1]);
  remove(path);
  if (sqlite3_open(path, &db) != SQLITE_OK || immu_register(db) != SQLITE_OK) return 2;
  MUST(db, "PRAGMA synchronous = FULL");
  MUST(db, "SELECT immu_init('t')");

  /* Head of an empty ledger: 0 and sha256(""). */
  immu_genesis_prev_alh(empty);
  CHECK(blob(db, "SELECT immu_head()", head, 40) == 40 && !memcmp(head, "\0\0\0\0\0\0\0\0", 8) && !memcmp(head + 8, empty, 32),
        "empty head");
  MUST(db, "CREATE TABLE o (id INTEGER PRIMARY KEY, v TEXT) STRICT; SELECT immu_enable('o');");
  MUST(db, "INSERT INTO o VALUES (1, 'a'); INSERT INTO o VALUES (2, 'b');");
  CHECK(blob(db, "SELECT immu_head()", head, 40) == 40 && head[7] == 3, "head tx 3");
  CHECK(blob(db, "SELECT immu_tx_alh(3)", alh, 32) == 32 && !memcmp(alh, head + 8, 32), "tx_alh(3) = head alh");
  MUST_FAIL(db, "SELECT immu_tx_alh(4)", "no such transaction");
  MUST_FAIL(db, "BEGIN IMMEDIATE; SELECT immu_head();", "write transaction");
  MUST(db, "ROLLBACK");

  /* Recorded states: right alh accepted, again a no-op, wrong alh refused. */
  hex(h, alh, 32);
  snprintf(sql, sizeof sql, "SELECT immu_record_state(3, x'%s', NULL, 'immudb://127.0.0.1:3322/t')", h);
  MUST(db, sql);
  MUST(db, sql);
  CHECK(blob(db, "SELECT count(*) FROM _immu_states", alh, 32) >= 0, "states readable");
  MUST_FAIL(db, "SELECT immu_record_state(2, zeroblob(32), NULL, 'x')", "differs from the file");
  MUST_FAIL(db, "UPDATE _immu_states SET alh = zeroblob(32)", "only allows");

  /* Freeze: writes and every publication refused, reads and audit work. */
  MUST(db, "SELECT immu_freeze('fork at tx 3: test')");
  MUST_FAIL(db, "INSERT INTO o VALUES (3, 'c')", "frozen");
  MUST_FAIL(db, "SELECT immu_state()", "frozen");
  MUST_FAIL(db, "SELECT immu_export_tx(1)", "frozen");
  /* immu_head works while frozen: the operator needs the exact head to
     unfreeze (found by the shipper agent). */
  MUST(db, "SELECT immu_head()");
  MUST_FAIL(db, "SELECT immu_tx_alh(1)", "frozen");
  MUST_FAIL(db, "UPDATE o SET v = 'x' WHERE id = 1", "frozen_reason");
  MUST(db, "SELECT count(*) FROM o");
  MUST(db, "SELECT count(*) FROM immu_audit");
  /* Unfreeze only with the exact head. */
  MUST_FAIL(db, "SELECT immu_unfreeze(2, zeroblob(32))", "current head");
  hex(h, head + 8, 32);
  snprintf(sql, sizeof sql, "SELECT immu_unfreeze(3, x'%s')", h);
  MUST(db, sql);
  MUST(db, "INSERT INTO o VALUES (3, 'c')");
  MUST(db, "SELECT immu_state()");
  /* Freeze twice (reason updated), unfreeze again. */
  MUST(db, "SELECT immu_freeze('first'); SELECT immu_freeze('second');");
  {
    sqlite3_stmt *st;
    sqlite3_prepare_v2(db, "SELECT value FROM _immu_meta WHERE key = 'frozen_reason'", -1, &st, 0);
    CHECK(sqlite3_step(st) == SQLITE_ROW && !strcmp((const char *)sqlite3_column_text(st, 0), "second"), "reason kept");
    sqlite3_finalize(st);
  }
  /* A file created before frozen_reason/frozen_at existed: freeze adds them. */
  MUST(db, "DROP TRIGGER _immu_meta_bd; DELETE FROM _immu_meta WHERE key IN ('frozen_reason', 'frozen_at');");
  MUST(db, "SELECT immu_freeze('old file')");
  {
    sqlite3_stmt *st;
    sqlite3_prepare_v2(db, "SELECT value FROM _immu_meta WHERE key = 'frozen_reason'", -1, &st, 0);
    CHECK(sqlite3_step(st) == SQLITE_ROW && !strcmp((const char *)sqlite3_column_text(st, 0), "old file"),
          "reason recorded on an old file");
    sqlite3_finalize(st);
  }
  sqlite3_close(db);
  printf("test_transport: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
