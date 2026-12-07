/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Proof byte identity across two builds of the extension
 * (bench/p6/proof_identity.sh). Unsigned, so every byte is deterministic.
 *
 *   proofdump create DB.sqlite [index]   build a ledger, then dump
 *   proofdump dump DB.sqlite             dump only
 *
 * The ledger: 300 single inserts, 20 transactions of 50 inserts, 300
 * single updates, 30 deletes (orders), and with "index" the current-value
 * index on. The dump prints, one per line, immu_verifiable_sql_get for every
 * live id with several prove_since_tx values, immu_verifiable_tx for every
 * transaction from several trusted states, and immu_verifiable_latest for
 * live, deleted and never-written ids.
 */
#include "immu.h"
#include "sqlite3.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void die(sqlite3 *db, const char *what) {
  fprintf(stderr, "proofdump: %s: %s\n", what, db ? sqlite3_errmsg(db) : "");
  exit(1);
}

static void exec(sqlite3 *db, const char *sql) {
  char *err = 0;
  if (sqlite3_exec(db, sql, 0, 0, &err) != SQLITE_OK) {
    fprintf(stderr, "proofdump: %s: %s\n", sql, err ? err : "?");
    exit(1);
  }
}

static long long one(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st;
  long long v = -1;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) != SQLITE_OK) die(db, sql);
  if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return v;
}

/* Prints label and the hex of the single blob result of sql (with up to 3
   integer arguments), or the error message. */
static void dump(sqlite3 *db, const char *label, const char *sql, int nargs, long long a, long long b, long long c) {
  sqlite3_stmt *st;
  int rc, i;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) != SQLITE_OK) die(db, sql);
  if (nargs > 0) sqlite3_bind_int64(st, 1, a);
  if (nargs > 1) sqlite3_bind_int64(st, 2, b);
  if (nargs > 2) sqlite3_bind_int64(st, 3, c);
  rc = sqlite3_step(st);
  printf("%s %lld %lld %lld ", label, a, b, c);
  if (rc == SQLITE_ROW) {
    const unsigned char *p = sqlite3_column_blob(st, 0);
    int n = sqlite3_column_bytes(st, 0);
    for (i = 0; i < n; i++) printf("%02x", p[i]);
    printf("\n");
  } else {
    printf("error: %s\n", sqlite3_errmsg(db));
  }
  sqlite3_finalize(st);
}

int main(int argc, char **argv) {
  sqlite3 *db;
  long long last, maxid, id, tx;
  int index = argc > 3 && strcmp(argv[3], "index") == 0, i, j;
  if (argc < 3) {
    fprintf(stderr, "usage: proofdump create|dump DB [index]\n");
    return 2;
  }
  if (sqlite3_open(argv[2], &db) != SQLITE_OK || immu_register(db) != SQLITE_OK) die(db, "open");
  if (strcmp(argv[1], "create") == 0) {
    char sql[256];
    exec(db, "PRAGMA journal_mode = WAL; PRAGMA synchronous = FULL");
    exec(db, index ? "SELECT immu_init('pd', '{\"index\": true}')" : "SELECT immu_init('pd')");
    exec(db, "CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT");
    exec(db, "SELECT immu_enable('orders')");
    for (i = 1; i <= 300; i++) {
      snprintf(sql, sizeof sql, "INSERT INTO orders VALUES (%d, 'customer-%d', %d.5)", i, i, i);
      exec(db, sql);
    }
    for (j = 0; j < 20; j++) {
      exec(db, "BEGIN");
      for (i = 0; i < 50; i++) {
        int k = 301 + j * 50 + i;
        snprintf(sql, sizeof sql, "INSERT INTO orders VALUES (%d, 'customer-%d', %d.25)", k, k, k);
        exec(db, sql);
      }
      exec(db, "COMMIT");
    }
    for (i = 1; i <= 300; i++) {
      snprintf(sql, sizeof sql, "UPDATE orders SET total = total + 1 WHERE id = %d", i);
      exec(db, sql);
    }
    for (i = 0; i < 30; i++) {
      snprintf(sql, sizeof sql, "DELETE FROM orders WHERE id = %d", 7 + 37 * i);
      exec(db, sql);
    }
  }
  last = one(db, "SELECT max(tx_id) FROM _immu_tx");
  maxid = 1300;
  if (last < 2) die(db, "no ledger");
  for (id = 1; id <= maxid; id++) {
    long long since[6];
    since[0] = 0;
    since[1] = 1;
    since[2] = last / 2;
    since[3] = last - 1;
    since[4] = last;
    since[5] = 1 + (id * 7919) % last;
    for (i = 0; i < 6; i++)
      dump(db, "sql_get", "SELECT immu_verifiable_sql_get('orders', ?1, ?2)", 2, id, since[i], 0);
  }
  for (tx = 1; tx <= last; tx++) {
    dump(db, "vtx", "SELECT immu_verifiable_tx(?1, ?2)", 2, tx, 0, 0);
    dump(db, "vtx", "SELECT immu_verifiable_tx(?1, ?2)", 2, tx, last, 0);
    dump(db, "vtx", "SELECT immu_verifiable_tx(?1, ?2)", 2, tx, 1 + (tx * 104729) % last, 0);
  }
  for (id = 1; id <= maxid + 20; id += 3) {
    dump(db, "latest", "SELECT immu_verifiable_latest('orders', ?1, ?2)", 2, id, 0, 0);
    dump(db, "latest", "SELECT immu_verifiable_latest('orders', ?1, ?2)", 2, id, 1 + (id * 31) % last, 0);
  }
  sqlite3_close(db);
  return 0;
}
