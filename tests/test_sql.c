/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Phase 2 exit test (docs/decisions/phase2.md, 8.8): immudb's two vector
 * scripts, replayed through the SQL layer (immu_enable, immu_alter,
 * immu_disable and ordinary SQL), produce exactly immudb's transactions.
 * Every transaction is compared with immudb's key-ordered vectors
 * (tests/vectors/keyorder.json and sql2_keyorder.json, committed by immudb's
 * store with the same entries in key order): every entry's key, metadata
 * and value, and the transaction's Alh, so the whole chain (timestamps,
 * Eh, BlRoot, PrevAlh) matches. Catalog entries included.
 */
#include "immu.h"
#include "immu_verify.h"
#include "vectors.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
#define CHECK(c, ...)                                      \
  do {                                                     \
    checks++;                                              \
    if (!(c)) {                                            \
      failures++;                                          \
      printf("FAIL %s:%d: ", __FILE__, __LINE__);          \
      printf(__VA_ARGS__);                                 \
      printf("\n");                                        \
    }                                                      \
  } while (0)

static int64_t fixed_clock(void *ctx) {
  (void)ctx;
  return 1763164800;
}

static sqlite3 *open_db(const char *dir, const char *name) {
  char path[1024];
  sqlite3 *db;
  snprintf(path, sizeof path, "%s/%s.db", dir, name);
  remove(path);
  if (sqlite3_open(path, &db) != SQLITE_OK || immu_register(db) != SQLITE_OK) exit(2);
  immu_set_clock(db, fixed_clock, 0);
  sqlite3_exec(db, "PRAGMA synchronous = FULL", 0, 0, 0);
  return db;
}

static void run(sqlite3 *db, const char *sql) {
  char *e = 0;
  int rc = sqlite3_exec(db, sql, 0, 0, &e);
  CHECK(rc == SQLITE_OK, "%s -> %s", sql, e ? e : "");
  sqlite3_free(e);
}

static int cmp_entry(const void *a, const void *b) {
  const vec_entry *x = a, *y = b;
  size_t n = x->key_len < y->key_len ? x->key_len : y->key_len;
  int c = memcmp(x->key, y->key, n);
  return c ? c : (x->key_len < y->key_len ? -1 : x->key_len > y->key_len);
}

/* Our transaction tx against immudb's vector transaction v. */
static void compare_tx(sqlite3 *db, const char *set, long long tx, const vec_tx *v) {
  sqlite3_stmt *st;
  vec_entry *sorted = malloc(v->n * sizeof *sorted);
  size_t i = 0;
  memcpy(sorted, v->entries, v->n * sizeof *sorted);
  qsort(sorted, v->n, sizeof *sorted, cmp_entry);
  sqlite3_prepare_v2(db, "SELECT key, md, value FROM _immu_entries WHERE tx_id = ?1 ORDER BY key", -1, &st, 0);
  sqlite3_bind_int64(st, 1, tx);
  while (sqlite3_step(st) == SQLITE_ROW) {
    if (i < v->n) {
      const vec_entry *e = &sorted[i];
      int ok = (size_t)sqlite3_column_bytes(st, 0) == e->key_len && !memcmp(sqlite3_column_blob(st, 0), e->key, e->key_len) &&
               (size_t)sqlite3_column_bytes(st, 1) == e->md_len &&
               (!e->md_len || !memcmp(sqlite3_column_blob(st, 1), e->md, e->md_len)) &&
               (size_t)sqlite3_column_bytes(st, 2) == e->value_len &&
               (!e->value_len || !memcmp(sqlite3_column_blob(st, 2), e->value, e->value_len));
      CHECK(ok, "%s tx %lld entry %zu (key %.*s...) differs from immudb", set, tx, i, (int)e->key_len, e->key + 1);
    }
    i++;
  }
  sqlite3_finalize(st);
  CHECK(i == v->n, "%s tx %lld: %zu entries, immudb has %zu", set, tx, i, v->n);
  free(sorted);
  /* Phase 3: the export bytes replicateTx consumes equal immudb's export. */
  {
    char sql[64];
    snprintf(sql, sizeof sql, "SELECT immu_export_tx(%lld)", tx);
    if (sqlite3_prepare_v2(db, sql, -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
      CHECK((size_t)sqlite3_column_bytes(st, 0) == v->export_len &&
                !memcmp(sqlite3_column_blob(st, 0), v->export_tx, v->export_len),
            "%s tx %lld: export bytes differ from immudb's (%d vs %zu bytes)", set, tx, sqlite3_column_bytes(st, 0),
            v->export_len);
    else
      CHECK(0, "%s tx %lld: immu_export_tx failed: %s", set, tx, sqlite3_errmsg(db));
    sqlite3_finalize(st);
  }
}

/* Alh of every transaction: stored for finalized ones, immu_state for the
   last (its Alh is computed on the fly). */
static void compare_alh(sqlite3 *db, const char *set, const vec_tx *v, int n) {
  sqlite3_stmt *st;
  int i;
  for (i = 0; i < n - 1; i++) {
    sqlite3_prepare_v2(db, "SELECT alh FROM _immu_tx WHERE tx_id = ?1", -1, &st, 0);
    sqlite3_bind_int(st, 1, i + 1);
    CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_bytes(st, 0) == 32 &&
              !memcmp(sqlite3_column_blob(st, 0), v[i].alh, 32),
          "%s tx %d: Alh differs from immudb", set, i + 1);
    sqlite3_finalize(st);
  }
  /* The last one: immu_state's txHash (field 3 of ImmutableState). */
  sqlite3_prepare_v2(db, "SELECT immu_state()", -1, &st, 0);
  if (sqlite3_step(st) == SQLITE_ROW) {
    const unsigned char *b = sqlite3_column_blob(st, 0);
    int len = sqlite3_column_bytes(st, 0), off = 0, found = 0;
    while (off + 2 < len) {
      int tag = b[off], l;
      if (tag == 0x10) { /* txId varint */
        off++;
        while (off < len && (b[off++] & 0x80)) {
        }
        continue;
      }
      l = b[off + 1];
      if (tag == 0x1a && l == 32) found = !memcmp(b + off + 2, v[n - 1].alh, 32);
      off += 2 + l;
    }
    CHECK(found, "%s last tx %d: Alh (immu_state) differs from immudb", set, n);
  } else {
    CHECK(0, "%s: immu_state failed: %s", set, sqlite3_errmsg(db));
  }
  sqlite3_finalize(st);
}

static void script1(const char *dir) {
  sqlite3 *db = open_db(dir, "script1");
  static const char *steps[] = {
      /* 1 */ "BEGIN; CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT;"
              " SELECT immu_enable('orders'); COMMIT;",
      /* 2 */ "BEGIN; CREATE TABLE tags (name TEXT PRIMARY KEY, note TEXT, data BLOB) STRICT;"
              " SELECT immu_enable('tags', 'versioned', '{\"max_len\": {\"name\": 32}}'); COMMIT;",
      /* 3 */ "INSERT INTO orders VALUES (1, 'acme', 120.0)",
      /* 4 */ "BEGIN; INSERT INTO orders VALUES (2, 'globex', NULL), (3, 'initech', -0.5);"
              " INSERT INTO tags VALUES ('alpha', 'n', x'00ff'); COMMIT;",
      /* 5 */ "INSERT INTO orders VALUES (-5, 'neg', 0.0)",
      /* 6 */ "UPDATE orders SET total = 130.25 WHERE id = 1",
      /* 7 */ "DELETE FROM orders WHERE id = 2",
      /* 8 */ "SELECT immu_alter('orders', 'ALTER TABLE orders ADD COLUMN note TEXT')",
      /* 9 */ "UPDATE orders SET note = 'hi' WHERE id = 3",
      /* 10 */ "SELECT immu_alter('orders', 'ALTER TABLE orders RENAME COLUMN customer TO client')",
      /* 11 */ "SELECT immu_alter('orders', 'ALTER TABLE orders DROP COLUMN note')",
      /* 12 */ "INSERT INTO orders VALUES (4, 'umbrella', 1.0)",
      /* 13 */ "BEGIN; UPDATE orders SET total = 1.5 WHERE id = 4; UPDATE orders SET total = 2.5 WHERE id = 4; COMMIT;",
      /* 14 */ "DELETE FROM tags WHERE name = 'alpha'",
  };
  int i, n = (int)(sizeof steps / sizeof steps[0]);
  run(db, "SELECT immu_init('vectors')");
  for (i = 0; i < n; i++) run(db, steps[i]);
  CHECK(VEC_KEYORDER_COUNT == n, "keyorder.json has %d transactions", VEC_KEYORDER_COUNT);
  for (i = 0; i < n && i < VEC_KEYORDER_COUNT; i++) compare_tx(db, "script1", i + 1, &vec_keyorder[i]);
  compare_alh(db, "script1", vec_keyorder, n);
  /* Audit is clean on the replayed script, including row 3 whose latest
     entry still carries the later-dropped column 4 (decoding rule: dropped
     ids are ignored; was a false row_mismatch). */
  {
    sqlite3_stmt *st;
    sqlite3_prepare_v2(db, "SELECT count(*) FROM immu_audit", -1, &st, 0);
    CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 0, "script1: audit not clean (%d findings)",
          sqlite3_column_int(st, 0));
    sqlite3_finalize(st);
  }
  sqlite3_close(db);
}

static void script2(const char *dir) {
  sqlite3 *db = open_db(dir, "script2");
  static const char *steps[] = {
      /* 1 */ "BEGIN; CREATE TABLE pairs (n INTEGER, code TEXT, label TEXT, PRIMARY KEY (n, code)) STRICT;"
              " SELECT immu_enable('pairs', 'versioned', '{\"max_len\": {\"code\": 16}}'); COMMIT;",
      /* 2 */ "BEGIN; CREATE TABLE regions (region TEXT, id INTEGER, qty INTEGER NOT NULL, note TEXT,"
              " PRIMARY KEY (region, id)) STRICT;"
              " SELECT immu_enable('regions', 'versioned', '{\"max_len\": {\"region\": 8}}'); COMMIT;",
      /* 3 */ "BEGIN; CREATE TABLE wide (id INTEGER PRIMARY KEY, name TEXT NOT NULL, data BLOB, score REAL,"
              " flag INTEGER NOT NULL, note TEXT) STRICT;"
              " SELECT immu_enable('wide', 'versioned', '{\"max_len\": {\"name\": 100, \"data\": 64}}'); COMMIT;",
      /* 4 */ "INSERT INTO pairs VALUES (1, 'a', 'x'), (1, 'b', NULL), (-2, 'zz', 'y')",
      /* 5 */ "INSERT INTO regions VALUES ('eu', 1, 10, 'n'), ('us', 1, 20, NULL), ('eu', 2, 30, NULL)",
      /* 6 */ "UPDATE pairs SET label = 'z' WHERE n = 1 AND code = 'b'",
      /* 7 */ "UPDATE regions SET qty = 11 WHERE region = 'eu' AND id = 1",
      /* 8 */ "DELETE FROM pairs WHERE n = -2 AND code = 'zz'",
      /* 9 */ "DELETE FROM regions WHERE region = 'us' AND id = 1",
      /* 10 */ "INSERT INTO wide VALUES (1, 'alice', x'0001ff', 1.5, 1, NULL), (2, 'bob', NULL, NULL, 0, 'n2')",
      /* 11 */ "UPDATE wide SET score = -2.25, data = x'' WHERE id = 2",
      /* 12 */ "SELECT immu_alter('regions', 'ALTER TABLE regions ADD COLUMN extra TEXT')",
      /* 13 */ "SELECT immu_alter('regions', 'ALTER TABLE regions RENAME COLUMN qty TO amount')",
      /* 14 */ "SELECT immu_alter('regions', 'ALTER TABLE regions DROP COLUMN note')",
      /* 15 */ "INSERT INTO regions (region, id, amount, extra) VALUES ('ap', 3, 5, 'e')",
      /* 16 */ "BEGIN; CREATE TABLE scratch (id INTEGER PRIMARY KEY, v TEXT NOT NULL) STRICT;"
               " SELECT immu_enable('scratch', 'versioned', '{\"max_len\": {\"v\": 10}}'); COMMIT;",
      /* 17 */ "INSERT INTO scratch VALUES (1, 'a'), (2, 'b')",
      /* 18 */ "BEGIN; SELECT immu_disable('scratch'); DROP TABLE scratch; COMMIT;",
      /* 19 */ "BEGIN; CREATE TABLE scratch (id INTEGER PRIMARY KEY, w REAL) STRICT; SELECT immu_enable('scratch'); COMMIT;",
      /* 20 */ "INSERT INTO scratch VALUES (1, 0.5)",
      /* 21 */ "BEGIN; INSERT INTO pairs VALUES (3, 'c', 'w');"
               " CREATE TABLE late (k TEXT PRIMARY KEY, v INTEGER NOT NULL) STRICT;"
               " SELECT immu_enable('late', 'versioned', '{\"max_len\": {\"k\": 8}}');"
               " INSERT INTO regions (region, id, amount) VALUES ('eu', 9, 99);"
               " INSERT INTO wide (id, name, flag) VALUES (3, 'carol', 2);"
               " INSERT INTO late VALUES ('k1', 7); COMMIT;",
  };
  int i, n = (int)(sizeof steps / sizeof steps[0]);
  run(db, "SELECT immu_init('vectors')");
  for (i = 0; i < n; i++) run(db, steps[i]);
  CHECK(VEC_SQL2_KEYORDER_COUNT == n, "sql2_keyorder.json has %d transactions", VEC_SQL2_KEYORDER_COUNT);
  for (i = 0; i < n && i < VEC_SQL2_KEYORDER_COUNT; i++) compare_tx(db, "script2", i + 1, &vec_sql2_keyorder[i]);
  compare_alh(db, "script2", vec_sql2_keyorder, n);
  {
    sqlite3_stmt *st;
    sqlite3_prepare_v2(db, "SELECT count(*) FROM immu_audit", -1, &st, 0);
    CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int(st, 0) == 0, "script2: audit not clean (%d findings)",
          sqlite3_column_int(st, 0));
    sqlite3_finalize(st);
  }
  /* Multi-column keys: proofs of rows of pairs (n, code) and regions
     (region, id), verified by the C verifier with exact expected rows. */
  {
    static const struct {
      const char *sql;
      uint32_t table_id;
      immu_key_column kc[2];
      int npk;
      long long since;
    } cases[] = {
        {"SELECT immu_verifiable_sql_get('pairs', 1, 'b', 0)", 1, {{1, IMMU_V_INTEGER, 0}, {2, IMMU_V_VARCHAR, 16}}, 2, 0},
        {"SELECT immu_verifiable_sql_get('pairs', 1, 'b', 3)", 1, {{1, IMMU_V_INTEGER, 0}, {2, IMMU_V_VARCHAR, 16}}, 2, 3},
        {"SELECT immu_verifiable_sql_get('regions', 'eu', 1, 20)", 2, {{1, IMMU_V_VARCHAR, 8}, {2, IMMU_V_INTEGER, 0}}, 2, 20},
    };
    int c;
    for (c = 0; c < 3; c++) {
      sqlite3_stmt *st;
      immu_value pk[2];
      immu_column_value row[4];
      immu_expect ex;
      immu_state tr, nx;
      size_t nrow;
      memset(pk, 0, sizeof pk);
      memset(row, 0, sizeof row);
      memset(&ex, 0, sizeof ex);
      memset(&tr, 0, sizeof tr);
      if (cases[c].table_id == 1) { /* pairs (1, 'b', 'z') */
        pk[0].type = IMMU_V_INTEGER; pk[0].i = 1;
        pk[1].type = IMMU_V_VARCHAR; pk[1].p = (const uint8_t *)"b"; pk[1].n = 1;
        row[0].col_id = 1; row[0].v = pk[0];
        row[1].col_id = 2; row[1].v = pk[1];
        row[2].col_id = 3; row[2].v.type = IMMU_V_VARCHAR; row[2].v.p = (const uint8_t *)"z"; row[2].v.n = 1;
        nrow = 3;
      } else { /* regions ('eu', 1, 11, note 'n' as col 4, written before DROP COLUMN) */
        pk[0].type = IMMU_V_VARCHAR; pk[0].p = (const uint8_t *)"eu"; pk[0].n = 2;
        pk[1].type = IMMU_V_INTEGER; pk[1].i = 1;
        row[0].col_id = 1; row[0].v = pk[0];
        row[1].col_id = 2; row[1].v = pk[1];
        row[2].col_id = 3; row[2].v.type = IMMU_V_INTEGER; row[2].v.i = 11;
        row[3].col_id = 4; row[3].v.type = IMMU_V_VARCHAR; row[3].v.p = (const uint8_t *)"n"; row[3].v.n = 1;
        nrow = 4;
      }
      ex.db_name = "vectors";
      ex.db_id = 1;
      ex.table_id = cases[c].table_id;
      ex.pk_cols = cases[c].kc;
      ex.pk = pk;
      ex.pk_count = 2;
      ex.row = row;
      ex.row_count = nrow;
      if (cases[c].since) {
        sqlite3_stmt *a;
        sqlite3_prepare_v2(db, "SELECT alh FROM _immu_tx WHERE tx_id = ?1", -1, &a, 0);
        sqlite3_bind_int64(a, 1, cases[c].since);
        if (sqlite3_step(a) == SQLITE_ROW) memcpy(tr.alh, sqlite3_column_blob(a, 0), 32);
        sqlite3_finalize(a);
        tr.tx_id = (uint64_t)cases[c].since;
      }
      if (sqlite3_prepare_v2(db, cases[c].sql, -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
        CHECK(immu_verify_sql_entry(sqlite3_column_blob(st, 0), (size_t)sqlite3_column_bytes(st, 0), &ex, &tr, &nx),
              "%s: %s", cases[c].sql, immu_verify_last_error());
      } else {
        CHECK(0, "%s: %s", cases[c].sql, sqlite3_errmsg(db));
      }
      sqlite3_finalize(st);
    }
  }
  sqlite3_close(db);
}

int main(int argc, char **argv) {
  int before;
  if (argc != 2) return 2;
  before = failures;
  script1(argv[1]);
  printf("script 1 (transactions.json, 14 txs): %s\n", failures == before ? "identical to immudb" : "DIFFERS");
  before = failures;
  script2(argv[1]);
  printf("script 2 (sql2.json, 21 txs): %s\n", failures == before ? "identical to immudb" : "DIFFERS");
  printf("test_sql: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
