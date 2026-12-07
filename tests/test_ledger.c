/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Phase 1 ledger tests: shadow tables, immu_record(), the data-version
 * transaction boundary and finalizing.
 *
 * Part 1 replays the data steps of the vector script (tests/vectors, made by
 * immudb) through real SQLite triggers and compares every entry's key,
 * metadata and value with immudb's bytes. immu_enable() and catalog entries
 * are Phase 2, so the test registers the tables in _immu_tables and
 * _immu_columns itself and writes the triggers the plan specifies.
 *
 * Part 2 recomputes the whole ledger from the stored entries with the
 * vector-tested primitives (Eh, Alh, PrevAlh chain, BlRoot, tree nodes) after
 * every scenario.
 *
 * Part 3 covers the boundary and failure cases.
 */
#include "immu.h"
#include "immu_verify.h"
#include "vectors.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
static const char *g_dir;

#define CHECK(cond, ...)                 \
  do {                                   \
    checks++;                            \
    if (!(cond)) {                       \
      failures++;                        \
      printf("FAIL %s:%d: ", __FILE__, __LINE__); \
      printf(__VA_ARGS__);               \
      printf("\n");                      \
    }                                    \
  } while (0)

static int64_t fixed_clock(void *ctx) {
  (void)ctx;
  return 1763164800; /* the vectors' fixed timestamp */
}

static sqlite3 *open_db(const char *name, int fresh) {
  char path[1024];
  sqlite3 *db;
  snprintf(path, sizeof path, "%s/%s.db", g_dir, name);
  if (fresh) {
    char j[1100];
    remove(path);
    snprintf(j, sizeof j, "%s-journal", path);
    remove(j);
    snprintf(j, sizeof j, "%s-wal", path);
    remove(j);
  }
  if (sqlite3_open(path, &db) != SQLITE_OK) {
    printf("cannot open %s\n", path);
    exit(2);
  }
  if (immu_register(db) != SQLITE_OK || immu_set_clock(db, fixed_clock, 0) != SQLITE_OK) {
    printf("immu_register failed\n");
    exit(2);
  }
  sqlite3_exec(db, "PRAGMA synchronous = FULL", 0, 0, 0);
  return db;
}

/* sqlite3_close() must succeed although the extension caches prepared
   statements: the cache's virtual table finalizes them on disconnect. */
static void close_db(sqlite3 *db) {
  int rc = sqlite3_close(db);
  CHECK(rc == SQLITE_OK, "sqlite3_close returned %d (cached statements left open?)", rc);
  if (rc != SQLITE_OK) sqlite3_close_v2(db);
}

/* Run SQL; returns the SQLite result code and keeps the message. */
static char g_err[512];
static int run(sqlite3 *db, const char *sql) {
  char *e = 0;
  int rc = sqlite3_exec(db, sql, 0, 0, &e);
  snprintf(g_err, sizeof g_err, "%s", e ? e : "");
  sqlite3_free(e);
  return rc;
}

static sqlite3_int64 one_int(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st;
  sqlite3_int64 v = -999;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) != SQLITE_OK) {
    printf("prepare failed: %s: %s\n", sql, sqlite3_errmsg(db));
    return v;
  }
  if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return v;
}

#define MUST(db, sql)                                                             \
  do {                                                                            \
    int rc_ = run(db, sql);                                                       \
    CHECK(rc_ == SQLITE_OK, "%s -> %d %s", sql, rc_, g_err);                      \
  } while (0)

#define MUST_FAIL(db, sql, needle)                                                \
  do {                                                                            \
    int rc_ = run(db, sql);                                                       \
    CHECK(rc_ != SQLITE_OK && strstr(g_err, needle), "%s should fail with '%s', got %d '%s'", \
          sql, needle, rc_, g_err);                                               \
  } while (0)

/* ---- the plan's triggers for the two vector tables -------------------------- */

static const char *ORDERS_TRIGGERS_3 =
    "CREATE TRIGGER _immu_ai_orders AFTER INSERT ON orders BEGIN"
    "  SELECT immu_record(1, 1, NEW.id); END;"
    "CREATE TRIGGER _immu_au_orders AFTER UPDATE ON orders BEGIN"
    "  SELECT RAISE(ABORT, 'immu: primary key change not supported') WHERE OLD.id IS NOT NEW.id;"
    "  SELECT immu_record(1, 2, NEW.id); END;"
    "CREATE TRIGGER _immu_bd_orders BEFORE DELETE ON orders BEGIN"
    "  SELECT immu_record(1, 3, OLD.id); END;";

static const char *ORDERS_TRIGGERS_4 =
    "CREATE TRIGGER _immu_ai_orders AFTER INSERT ON orders BEGIN"
    "  SELECT immu_record(1, 1, NEW.id); END;"
    "CREATE TRIGGER _immu_au_orders AFTER UPDATE ON orders BEGIN"
    "  SELECT RAISE(ABORT, 'immu: primary key change not supported') WHERE OLD.id IS NOT NEW.id;"
    "  SELECT immu_record(1, 2, NEW.id); END;"
    "CREATE TRIGGER _immu_bd_orders BEFORE DELETE ON orders BEGIN"
    "  SELECT immu_record(1, 3, OLD.id); END;";

static const char *DROP_ORDERS_TRIGGERS =
    "DROP TRIGGER _immu_ai_orders; DROP TRIGGER _immu_au_orders; DROP TRIGGER _immu_bd_orders;";

static void setup_tables(sqlite3 *db, const char *orders_mode) {
  char sql[1024];
  MUST(db, "SELECT immu_init('vectors')");
  MUST(db, "CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT;"
           "CREATE TABLE tags (name TEXT PRIMARY KEY, note TEXT, data BLOB) STRICT;");
  snprintf(sql, sizeof sql,
           "INSERT INTO _immu_tables (table_id, name, mode, enabled_tx) VALUES (1, 'orders', '%s', 0), (2, 'tags', 'versioned', 0);"
           "INSERT INTO _immu_columns (table_id, col_id, from_tx, name, type, max_len, nullable, pk_pos) VALUES"
           " (1, 1, 0, 'id', 'INTEGER', NULL, 0, 0), (1, 2, 0, 'customer', 'VARCHAR', NULL, 1, NULL),"
           " (1, 3, 0, 'total', 'FLOAT', NULL, 1, NULL),"
           " (2, 1, 0, 'name', 'VARCHAR', 32, 0, 0), (2, 2, 0, 'note', 'VARCHAR', NULL, 1, NULL),"
           " (2, 3, 0, 'data', 'BLOB', NULL, 1, NULL);",
           orders_mode);
  MUST(db, sql);
  MUST(db, ORDERS_TRIGGERS_3);
  MUST(db,
       "CREATE TRIGGER _immu_ai_tags AFTER INSERT ON tags BEGIN"
       "  SELECT immu_record(2, 1, NEW.name); END;"
       "CREATE TRIGGER _immu_au_tags AFTER UPDATE ON tags BEGIN"
       "  SELECT RAISE(ABORT, 'immu: primary key change not supported') WHERE OLD.name IS NOT NEW.name;"
       "  SELECT immu_record(2, 2, NEW.name); END;"
       "CREATE TRIGGER _immu_bd_tags BEFORE DELETE ON tags BEGIN"
       "  SELECT immu_record(2, 3, OLD.name); END;");
}

/* ---- part 2: recompute the ledger from stored entries --------------------------- */

static int blob_eq(sqlite3_stmt *st, int col, const uint8_t *h) {
  return sqlite3_column_bytes(st, col) == 32 && memcmp(sqlite3_column_blob(st, col), h, 32) == 0;
}

/* Recompute every transaction; the last may be unfinalized (alh NULL).
   Returns the number of transactions. */
static int check_ledger(sqlite3 *db, const char *label) {
  sqlite3_stmt *tx, *en;
  immu_tree_acc acc;
  uint8_t prev[32], bl_root[32];
  sqlite3_int64 expect_id = 1, max_id = one_int(db, "SELECT coalesce(max(tx_id), 0) FROM _immu_tx");
  int ntx = 0;

  immu_tree_acc_init(&acc);
  immu_genesis_prev_alh(prev);
  sqlite3_prepare_v2(db,
                     "SELECT tx_id, ts, n_entries, bl_tx_id, bl_root, prev_alh, eh, alh FROM _immu_tx ORDER BY tx_id",
                     -1, &tx, 0);
  sqlite3_prepare_v2(db, "SELECT idx, key, md, value, hvalue FROM _immu_entries WHERE tx_id = ?1 ORDER BY key",
                     -1, &en, 0);
  while (sqlite3_step(tx) == SQLITE_ROW) {
    sqlite3_int64 id = sqlite3_column_int64(tx, 0), n = sqlite3_column_int64(tx, 2), i = 0;
    int finalized = sqlite3_column_type(tx, 7) != SQLITE_NULL;
    uint8_t(*dig)[32] = malloc((size_t)(n ? n : 1) * 32), (*scr)[32] = malloc((size_t)(n ? n : 1) * 32);
    immu_tx_header h;
    uint8_t alh[32];

    ntx++;
    CHECK(id == expect_id, "%s: tx ids dense: got %lld want %lld", label, (long long)id, (long long)expect_id);
    expect_id = id + 1;
    CHECK(finalized || id == max_id, "%s: only the last transaction may be unfinalized (tx %lld)", label,
          (long long)id);
    CHECK(sqlite3_column_int64(tx, 3) == id - 1, "%s: BlTxID = id - 1 (tx %lld)", label, (long long)id);
    immu_tree_acc_root(&acc, bl_root);
    CHECK(blob_eq(tx, 4, bl_root), "%s: BlRoot (tx %lld)", label, (long long)id);
    CHECK(blob_eq(tx, 5, prev), "%s: PrevAlh (tx %lld)", label, (long long)id);

    sqlite3_bind_int64(en, 1, id);
    while (sqlite3_step(en) == SQLITE_ROW) {
      uint8_t hv[32];
      immu_sha256(sqlite3_column_blob(en, 3), (size_t)sqlite3_column_bytes(en, 3), hv);
      CHECK(blob_eq(en, 4, hv), "%s: hvalue (tx %lld)", label, (long long)id);
      if (finalized)
        CHECK(sqlite3_column_int64(en, 0) == i, "%s: finalized idx is key order (tx %lld)", label,
              (long long)id);
      if (i < n)
        immu_entry_digest(sqlite3_column_blob(en, 2), (size_t)sqlite3_column_bytes(en, 2),
                          sqlite3_column_blob(en, 1), (size_t)sqlite3_column_bytes(en, 1), hv, dig[i]);
      i++;
    }
    sqlite3_reset(en);
    CHECK(i == n && n > 0, "%s: n_entries %lld, entries %lld (tx %lld)", label, (long long)n, (long long)i,
          (long long)id);
    memset(&h, 0, sizeof h);
    h.id = (uint64_t)id;
    h.ts = sqlite3_column_int64(tx, 1);
    h.version = 1;
    h.nentries = (uint32_t)n;
    memcpy(h.prev_alh, prev, 32);
    h.bl_tx_id = (uint64_t)id - 1;
    memcpy(h.bl_root, bl_root, 32);
    if (i == n && n > 0) immu_tree_root((const uint8_t(*)[32])dig, (size_t)n, scr, h.eh);
    immu_tx_alh(&h, alh);
    if (finalized) {
      CHECK(blob_eq(tx, 6, h.eh), "%s: stored Eh (tx %lld)", label, (long long)id);
      CHECK(blob_eq(tx, 7, alh), "%s: stored Alh (tx %lld)", label, (long long)id);
      immu_tree_acc_append(&acc, alh);
    } else {
      CHECK(sqlite3_column_type(tx, 6) == SQLITE_NULL, "%s: Eh without Alh (tx %lld)", label, (long long)id);
    }
    memcpy(prev, alh, 32);
    free(dig);
    free(scr);
  }
  sqlite3_finalize(tx);
  sqlite3_finalize(en);

  /* Nodes: exactly the complete subtrees over the finalized leaves. */
  {
    sqlite3_stmt *st;
    sqlite3_int64 nodes = 0, want = 0, s;
    for (s = (sqlite3_int64)acc.size; s > 0; s >>= 1) want += s; /* sum of floor(size / 2^level) */
    sqlite3_prepare_v2(db, "SELECT level, idx, hash FROM _immu_nodes", -1, &st, 0);
    while (sqlite3_step(st) == SQLITE_ROW) {
      int level = sqlite3_column_int(st, 0);
      sqlite3_int64 idx = sqlite3_column_int64(st, 1);
      /* Recompute this node from the finalized Alh values. */
      sqlite3_int64 first = idx << level, count = (sqlite3_int64)1 << level, k;
      sqlite3_stmt *a;
      uint8_t(*items)[32] = malloc((size_t)count * 32), (*scr)[32] = malloc((size_t)count * 32), root[32];
      sqlite3_prepare_v2(db, "SELECT alh FROM _immu_tx WHERE tx_id > ?1 AND tx_id <= ?2 AND alh IS NOT NULL ORDER BY tx_id",
                         -1, &a, 0);
      sqlite3_bind_int64(a, 1, first);
      sqlite3_bind_int64(a, 2, first + count);
      for (k = 0; k < count && sqlite3_step(a) == SQLITE_ROW; k++)
        memcpy(items[k], sqlite3_column_blob(a, 0), 32);
      sqlite3_finalize(a);
      CHECK(k == count, "%s: node (%d, %lld) covers finalized leaves", label, level, (long long)idx);
      if (k == count) {
        immu_tree_root((const uint8_t(*)[32])items, (size_t)count, scr, root);
        CHECK(blob_eq(st, 2, root), "%s: node (%d, %lld) hash", label, level, (long long)idx);
      }
      free(items);
      free(scr);
      nodes++;
    }
    sqlite3_finalize(st);
    CHECK(nodes == want, "%s: %lld nodes, want %lld", label, (long long)nodes, (long long)want);
  }
  return ntx;
}

/* ---- part 1: replay the vector script's data steps -------------------------------- */

static int cmp_entry(const void *a, const void *b) {
  const vec_entry *x = a, *y = b;
  size_t n = x->key_len < y->key_len ? x->key_len : y->key_len;
  int c = memcmp(x->key, y->key, n);
  return c ? c : (x->key_len < y->key_len ? -1 : x->key_len > y->key_len);
}

/* Compare our last transaction's entries (in key order) with vector tx vid. */
static void compare_last_tx(sqlite3 *db, int vid) {
  const vec_tx *v = &vec_insert_order[vid - 1];
  vec_entry *sorted = malloc(v->n * sizeof *sorted);
  sqlite3_stmt *st;
  sqlite3_int64 tx = one_int(db, "SELECT max(tx_id) FROM _immu_tx");
  size_t i = 0;

  memcpy(sorted, v->entries, v->n * sizeof *sorted);
  qsort(sorted, v->n, sizeof *sorted, cmp_entry);
  CHECK(one_int(db, "SELECT ts FROM _immu_tx WHERE tx_id = (SELECT max(tx_id) FROM _immu_tx)") == v->ts,
        "vector tx %d: timestamp", vid);
  sqlite3_prepare_v2(db, "SELECT key, md, value FROM _immu_entries WHERE tx_id = ?1 ORDER BY key", -1, &st, 0);
  sqlite3_bind_int64(st, 1, tx);
  while (sqlite3_step(st) == SQLITE_ROW) {
    if (i < v->n) {
      const vec_entry *e = &sorted[i];
      CHECK((size_t)sqlite3_column_bytes(st, 0) == e->key_len &&
                memcmp(sqlite3_column_blob(st, 0), e->key, e->key_len) == 0,
            "vector tx %d entry %zu: key", vid, i);
      CHECK((size_t)sqlite3_column_bytes(st, 1) == e->md_len &&
                (e->md_len == 0 || memcmp(sqlite3_column_blob(st, 1), e->md, e->md_len) == 0),
            "vector tx %d entry %zu: md", vid, i);
      CHECK((size_t)sqlite3_column_bytes(st, 2) == e->value_len &&
                memcmp(sqlite3_column_blob(st, 2), e->value, e->value_len) == 0,
            "vector tx %d entry %zu: value", vid, i);
    }
    i++;
  }
  sqlite3_finalize(st);
  CHECK(i == v->n, "vector tx %d: %zu entries, want %zu", vid, i, v->n);
  free(sorted);
}

static void part1_vectors(void) {
  sqlite3 *db = open_db("vectors", 1);
  int before = failures;
  setup_tables(db, "versioned");

  MUST(db, "INSERT INTO orders VALUES (1, 'acme', 120.0)");
  compare_last_tx(db, 3);
  MUST(db, "BEGIN; INSERT INTO orders VALUES (2, 'globex', NULL), (3, 'initech', -0.5);"
           "INSERT INTO tags VALUES ('alpha', 'n', x'00ff'); COMMIT;");
  compare_last_tx(db, 4);
  MUST(db, "INSERT INTO orders VALUES (-5, 'neg', 0.0)");
  compare_last_tx(db, 5);
  MUST(db, "UPDATE orders SET total = 130.25 WHERE id = 1");
  compare_last_tx(db, 6);
  MUST(db, "DELETE FROM orders WHERE id = 2");
  compare_last_tx(db, 7);

  /* Step 8, ADD COLUMN note: what immu_alter() will do (Phase 2), minus the
     catalog entry. */
  MUST(db, "BEGIN;");
  MUST(db, DROP_ORDERS_TRIGGERS);
  MUST(db, "ALTER TABLE orders ADD COLUMN note TEXT;"
           "INSERT INTO _immu_columns (table_id, col_id, from_tx, name, type, max_len, nullable, pk_pos)"
           " VALUES (1, 4, 6, 'note', 'VARCHAR', NULL, 1, NULL);");
  MUST(db, ORDERS_TRIGGERS_4);
  MUST(db, "COMMIT;");
  MUST(db, "UPDATE orders SET note = 'hi' WHERE id = 3");
  compare_last_tx(db, 9);

  /* Steps 10 and 11: RENAME COLUMN changes no row bytes; DROP COLUMN note. */
  MUST(db, "BEGIN;");
  MUST(db, DROP_ORDERS_TRIGGERS);
  MUST(db, "ALTER TABLE orders DROP COLUMN note;"
           "UPDATE _immu_columns SET to_tx = 7 WHERE table_id = 1 AND col_id = 4 AND to_tx IS NULL;"
           "INSERT INTO _immu_columns (table_id, col_id, from_tx, name, type, max_len, nullable, pk_pos, dropped)"
           " VALUES (1, 4, 7, 'note', 'VARCHAR', NULL, 1, NULL, 1);");
  MUST(db, ORDERS_TRIGGERS_3);
  MUST(db, "COMMIT;");
  MUST(db, "INSERT INTO orders VALUES (4, 'umbrella', 1.0)");
  compare_last_tx(db, 12);
  MUST(db, "BEGIN; UPDATE orders SET total = 1.5 WHERE id = 4; UPDATE orders SET total = 2.5 WHERE id = 4; COMMIT;");
  compare_last_tx(db, 13);
  MUST(db, "DELETE FROM tags WHERE name = 'alpha'");
  compare_last_tx(db, 14);

  CHECK(check_ledger(db, "vectors") == 9, "vectors: 9 transactions (the script's 9 data steps)");
  printf("part 1: data steps 3-7, 9, 12-14 of the vector script: %s\n", failures == before ? "ok" : "FAILED");
  close_db(db);
}

/* ---- part 3: boundary and failure cases --------------------------------------------- */

static sqlite3_int64 last_tx(sqlite3 *db) { return one_int(db, "SELECT coalesce(max(tx_id), 0) FROM _immu_tx"); }
static sqlite3_int64 entries_of(sqlite3 *db, sqlite3_int64 tx) {
  char sql[128];
  snprintf(sql, sizeof sql, "SELECT count(*) FROM _immu_entries WHERE tx_id = %lld", (long long)tx);
  return one_int(db, sql);
}

static int g_hook_calls;
static int host_hook(void *p) {
  (void)p;
  g_hook_calls++;
  return 0;
}

static void part3_cases(void) {
  sqlite3 *db, *db2;
  int before = failures;

  /* Autocommit: one statement, one transaction; a multi-row statement is one. */
  db = open_db("autocommit", 1);
  setup_tables(db, "versioned");
  MUST(db, "INSERT INTO orders VALUES (1, 'a', 1.0)");
  MUST(db, "INSERT INTO orders VALUES (2, 'b', 2.0)");
  MUST(db, "INSERT INTO orders VALUES (3, 'c', 3.0), (4, 'd', 4.0)");
  CHECK(last_tx(db) == 3 && entries_of(db, 3) == 2, "autocommit: 3 transactions, last has 2 entries");
  check_ledger(db, "autocommit");
  close_db(db);

  /* ROLLBACK: entries and row vanish, the id is reused. */
  db = open_db("rollback", 1);
  setup_tables(db, "versioned");
  MUST(db, "INSERT INTO orders VALUES (1, 'a', 1.0)");
  MUST(db, "BEGIN; INSERT INTO orders VALUES (2, 'b', 2.0); ROLLBACK;");
  CHECK(last_tx(db) == 1, "rollback: transaction row gone");
  MUST(db, "INSERT INTO orders VALUES (3, 'c', 3.0)");
  CHECK(last_tx(db) == 2 && entries_of(db, 2) == 1, "rollback: id 2 reused with one entry");
  check_ledger(db, "rollback");
  close_db(db);

  /* ROLLBACK TO: row created before the savepoint keeps earlier entries; a row
     created after it disappears and is recreated. */
  db = open_db("savepoint", 1);
  setup_tables(db, "versioned");
  MUST(db, "BEGIN; INSERT INTO orders VALUES (1, 'a', 1.0); SAVEPOINT s; INSERT INTO orders VALUES (2, 'b', 2.0);"
           "ROLLBACK TO s; INSERT INTO orders VALUES (3, 'c', 3.0); COMMIT;");
  CHECK(last_tx(db) == 1 && entries_of(db, 1) == 2 &&
            one_int(db, "SELECT n_entries FROM _immu_tx WHERE tx_id = 1") == 2,
        "savepoint: one transaction, entries 1 and 3");
  MUST(db, "BEGIN; SAVEPOINT s; INSERT INTO orders VALUES (4, 'd', 4.0); ROLLBACK TO s;"
           "INSERT INTO orders VALUES (5, 'e', 5.0); COMMIT;");
  CHECK(last_tx(db) == 2 && entries_of(db, 2) == 1, "savepoint: row recreated, one transaction, one entry");
  /* A failed statement (constraint) removes its own changes, row included. */
  MUST_FAIL(db, "BEGIN; INSERT INTO orders VALUES (6, 'f', 6.0), (5, 'dup', 0.0);", "UNIQUE");
  MUST(db, "INSERT INTO orders VALUES (7, 'g', 7.0); COMMIT;");
  CHECK(last_tx(db) == 3 && entries_of(db, 3) == 1, "failed statement: its entry and row vanish");
  check_ledger(db, "savepoint");
  close_db(db);

  /* Same row twice in one transaction: one entry, final state. */
  db = open_db("sametwice", 1);
  setup_tables(db, "versioned");
  MUST(db, "BEGIN; INSERT INTO orders VALUES (1, 'a', 1.0); UPDATE orders SET total = 9.0 WHERE id = 1; COMMIT;");
  CHECK(entries_of(db, 1) == 1 &&
            one_int(db, "SELECT md IS NULL AND hex(value) LIKE '%4022000000000000' FROM _immu_entries WHERE tx_id = 1") == 1,
        "same row twice: one entry with total 9.0");
  MUST(db, "BEGIN; INSERT INTO orders VALUES (2, 'b', 2.0); DELETE FROM orders WHERE id = 2; COMMIT;");
  CHECK(entries_of(db, 2) == 1 && one_int(db, "SELECT hex(md) = '00' FROM _immu_entries WHERE tx_id = 2") == 1,
        "insert then delete: one entry marked deleted");
  MUST(db, "BEGIN; DELETE FROM orders WHERE id = 1; INSERT INTO orders VALUES (1, 'z', 3.0); COMMIT;");
  CHECK(entries_of(db, 3) == 1 && one_int(db, "SELECT md IS NULL FROM _immu_entries WHERE tx_id = 3") == 1,
        "delete then insert: one live entry");
  check_ledger(db, "sametwice");
  close_db(db);

  /* Out-of-order keys: finalizing renumbers idx into key order. */
  db = open_db("keyorder", 1);
  setup_tables(db, "versioned");
  MUST(db, "BEGIN; INSERT INTO orders VALUES (30, 'c', 3.0); INSERT INTO orders VALUES (-7, 'a', 1.0);"
           "INSERT INTO orders VALUES (12, 'b', 2.0); INSERT INTO tags VALUES ('m', NULL, NULL);"
           "INSERT INTO tags VALUES ('a', NULL, NULL); COMMIT;");
  MUST(db, "INSERT INTO orders VALUES (1, 'x', 0.0)"); /* finalizes tx 1 */
  CHECK(one_int(db, "SELECT count(*) FROM (SELECT idx, row_number() OVER (ORDER BY key) - 1 AS pos"
                    " FROM _immu_entries WHERE tx_id = 1) WHERE idx = pos") == 5,
        "keyorder: all 5 entries renumbered into key order");
  /* The statement cache is in use, and closing still works. Without virtual
     tables there is no cache: nothing may stay prepared. */
#ifndef SQLITE_OMIT_VIRTUALTABLE
  CHECK(sqlite3_next_stmt(db, 0) != 0, "statement cache holds prepared statements");
#else
  CHECK(sqlite3_next_stmt(db, 0) == 0, "no statement stays prepared without the cache");
#endif
  /* Cached statements must not be re-prepared on every use. */
  {
    sqlite3_stmt *p;
    int i;
    char sql[96];
    for (i = 100; i < 150; i++) {
      snprintf(sql, sizeof sql, "INSERT INTO orders VALUES (%d, 'r', 1.0)", i);
      MUST(db, sql);
    }
    for (p = sqlite3_next_stmt(db, 0); p; p = sqlite3_next_stmt(db, p))
      CHECK(sqlite3_stmt_status(p, SQLITE_STMTSTATUS_REPREPARE, 0) <= 1,
            "cached statement re-prepared %d times: %s", sqlite3_stmt_status(p, SQLITE_STMTSTATUS_REPREPARE, 0),
            sqlite3_sql(p));
  }
  check_ledger(db, "keyorder");
  close_db(db);

  /* Closing inside an open write transaction, with cached statements. */
  db = open_db("closeopen", 1);
  setup_tables(db, "versioned");
  MUST(db, "BEGIN; INSERT INTO orders VALUES (1, 'a', 1.0);");
  close_db(db);
  db = open_db("closeopen", 0);
  CHECK(one_int(db, "SELECT count(*) FROM _immu_tx") == 0 && one_int(db, "SELECT count(*) FROM orders") == 0,
        "close in a transaction: rolled back, ledger empty");
  MUST(db, "INSERT INTO orders VALUES (2, 'b', 2.0)");
  CHECK(last_tx(db) == 1, "close in a transaction: next write is tx 1");
  close_db(db);

  /* Durability and recursive_triggers are checked on the writing connection. */
  db = open_db("pragmas", 1);
  setup_tables(db, "versioned");
  MUST(db, "PRAGMA synchronous = NORMAL");
  MUST_FAIL(db, "INSERT INTO orders VALUES (1, 'a', 1.0)", "synchronous");
  MUST(db, "PRAGMA synchronous = EXTRA");
  MUST(db, "INSERT INTO orders VALUES (1, 'a', 1.0)");
  MUST(db, "PRAGMA recursive_triggers = OFF");
  MUST_FAIL(db, "INSERT INTO orders VALUES (2, 'b', 2.0)", "recursive_triggers");
  MUST(db, "PRAGMA recursive_triggers = ON");
  CHECK(one_int(db, "SELECT count(*) FROM orders") == 1 && last_tx(db) == 1, "pragmas: failed writes left nothing");
  MUST_FAIL(db, "SELECT immu_record(1, 1, 9)", "write transaction");
  close_db(db);

  /* Input checks fail loudly. */
  db = open_db("inputs", 1);
  setup_tables(db, "append_only");
  MUST_FAIL(db, "INSERT INTO tags VALUES ('this key is longer than thirty-two bytes', NULL, NULL)",
            "maximum length");
  MUST_FAIL(db, "INSERT INTO tags VALUES (NULL, 'rowid tables allow a NULL text key', NULL)", "NULL");
  MUST(db, "INSERT INTO orders VALUES (1, 'a', 1.0)");
  MUST_FAIL(db, "UPDATE orders SET total = 2.0 WHERE id = 1", "append-only");
  MUST_FAIL(db, "BEGIN IMMEDIATE; SELECT immu_record(1, 1, 999);", "row not found");
  MUST(db, "ROLLBACK");
  MUST_FAIL(db, "BEGIN IMMEDIATE; SELECT immu_record(1, 1, 1, 2);", "needs 1 key values");
  MUST(db, "ROLLBACK");
  MUST_FAIL(db, "BEGIN IMMEDIATE; SELECT immu_record(1, 1, 'not a number');", "row not found");
  MUST(db, "ROLLBACK");
  MUST_FAIL(db, "BEGIN IMMEDIATE; SELECT immu_record(9, 1, 1);", "not ledgered");
  MUST(db, "ROLLBACK");
  /* immu_init is idempotent for the same name and refuses another one. */
  MUST_FAIL(db, "SELECT immu_init('again')", "already initialised as 'vectors'");
  CHECK(one_int(db, "SELECT immu_init('vectors')") == 0, "immu_init with the same name returns 0");
  close_db(db);

  /* Entry limit: the statement that would exceed it fails; the rest commits. */
  db = open_db("limit", 1);
  setup_tables(db, "versioned");
  MUST(db, "DROP TRIGGER _immu_meta_bu; UPDATE _immu_meta SET value = 3 WHERE key = 'max_entries';");
  MUST(db, "BEGIN; INSERT INTO orders VALUES (1, 'a', 1.0), (2, 'b', 2.0), (3, 'c', 3.0);");
  MUST_FAIL(db, "INSERT INTO orders VALUES (4, 'd', 4.0)", "exceed 3 entries");
  MUST(db, "UPDATE orders SET total = 0.0 WHERE id = 1"); /* replaces an entry: allowed */
  MUST(db, "COMMIT");
  CHECK(last_tx(db) == 1 && entries_of(db, 1) == 3 && one_int(db, "SELECT count(*) FROM orders") == 3,
        "limit: three entries committed, fourth rejected");
  check_ledger(db, "limit");
  close_db(db);

  /* Shadow-table protection and the frozen flag. */
  db = open_db("protect", 1);
  setup_tables(db, "versioned");
  MUST(db, "INSERT INTO orders VALUES (1, 'a', 1.0)");
  MUST(db, "INSERT INTO orders VALUES (2, 'b', 2.0)"); /* finalizes tx 1 */
  CHECK(one_int(db, "SELECT alh IS NOT NULL FROM _immu_tx WHERE tx_id = 1") == 1 &&
            one_int(db, "SELECT alh IS NULL FROM _immu_tx WHERE tx_id = 2") == 1,
        "protect: tx 1 finalized by the next write, tx 2 not yet");
  MUST_FAIL(db, "UPDATE _immu_tx SET ts = 0 WHERE tx_id = 1", "immutable");
  MUST_FAIL(db, "DELETE FROM _immu_tx WHERE tx_id = 1", "immutable");
  MUST_FAIL(db, "UPDATE _immu_entries SET value = x'00' WHERE tx_id = 1", "immutable");
  MUST_FAIL(db, "DELETE FROM _immu_entries WHERE tx_id = 1", "immutable");
  MUST_FAIL(db, "UPDATE _immu_nodes SET hash = x'00'", "append-only");
  MUST_FAIL(db, "DELETE FROM _immu_nodes", "append-only");
  MUST_FAIL(db, "UPDATE _immu_meta SET value = 'x' WHERE key = 'db_name'", "frozen flag");
  MUST_FAIL(db, "DELETE FROM _immu_columns", "cannot be deleted");
  MUST_FAIL(db, "UPDATE _immu_columns SET name = 'x' WHERE col_id = 2", "to_tx");
  MUST_FAIL(db, "UPDATE _immu_tables SET mode = 'append_only' WHERE table_id = 1", "renaming");
  MUST(db, "UPDATE _immu_meta SET value = 1 WHERE key = 'frozen'");
  MUST_FAIL(db, "INSERT INTO orders VALUES (3, 'c', 3.0)", "frozen");
  MUST(db, "UPDATE _immu_meta SET value = 0 WHERE key = 'frozen'");
  MUST(db, "INSERT INTO orders VALUES (3, 'c', 3.0)");
  check_ledger(db, "protect");
  close_db(db);

  /* A host commit hook keeps working: the extension installs none. */
  db = open_db("hosthook", 1);
  setup_tables(db, "versioned");
  sqlite3_commit_hook(db, host_hook, 0);
  g_hook_calls = 0;
  MUST(db, "INSERT INTO orders VALUES (1, 'a', 1.0)");
  MUST(db, "BEGIN; INSERT INTO orders VALUES (2, 'b', 2.0); UPDATE orders SET total = 0.0 WHERE id = 1; COMMIT;");
  MUST(db, "INSERT INTO orders VALUES (3, 'c', 3.0)");
  CHECK(g_hook_calls == 3 && sqlite3_commit_hook(db, 0, 0) == 0, "host hook: called for all 3 commits, still installed");
  CHECK(last_tx(db) == 3, "host hook: 3 transactions");
  check_ledger(db, "hosthook");
  close_db(db);

  /* Two connections interleaved on one file. */
  db = open_db("twoconn", 1);
  setup_tables(db, "versioned");
  db2 = open_db("twoconn", 0);
  MUST(db, "INSERT INTO orders VALUES (1, 'a', 1.0)");
  MUST(db2, "INSERT INTO orders VALUES (2, 'b', 2.0)");
  MUST(db, "INSERT INTO orders VALUES (3, 'c', 3.0)");
  MUST(db2, "BEGIN; INSERT INTO orders VALUES (4, 'd', 4.0); INSERT INTO orders VALUES (5, 'e', 5.0); COMMIT;");
  MUST(db, "INSERT INTO orders VALUES (6, 'f', 6.0)");
  CHECK(last_tx(db) == 5 && entries_of(db, 4) == 2, "two connections: 5 transactions, one per commit");
  CHECK(one_int(db, "SELECT count(DISTINCT owner) FROM _immu_tx") == 2, "two connections: two owners");
  check_ledger(db, "twoconn");
  close_db(db2);
  close_db(db);

  /* Catalog cache: a column added by another connection is seen at once;
     a rolled-back catalog change leaves the cache valid for the old one. */
  db = open_db("catalog", 1);
  setup_tables(db, "versioned");
  db2 = open_db("catalog", 0);
  MUST(db, "INSERT INTO orders VALUES (1, 'a', 1.0)"); /* fills db's cache: 3 columns */
  {
    sqlite3_int64 cv0 = one_int(db, "SELECT value FROM _immu_meta WHERE key = 'catalog_version'");
    MUST(db2, "BEGIN;");
    MUST(db2, DROP_ORDERS_TRIGGERS);
    MUST(db2, "ALTER TABLE orders ADD COLUMN note TEXT;"
              "INSERT INTO _immu_columns (table_id, col_id, from_tx, name, type, max_len, nullable, pk_pos)"
              " VALUES (1, 4, 1, 'note', 'VARCHAR', NULL, 1, NULL);");
    MUST(db2, ORDERS_TRIGGERS_4);
    MUST(db2, "COMMIT;");
    CHECK(one_int(db, "SELECT value FROM _immu_meta WHERE key = 'catalog_version'") != cv0,
          "catalog: version changed by the column insert");
  }
  MUST(db, "INSERT INTO orders VALUES (2, 'b', 2.0, 'n')");
  CHECK(one_int(db, "SELECT hex(substr(value, 1, 4)) = '00000004' FROM _immu_entries"
                    " WHERE tx_id = (SELECT max(tx_id) FROM _immu_tx)") == 1,
        "catalog: the other connection's new column is encoded (4 columns)");
  /* A catalog change that is rolled back. */
  MUST(db, "BEGIN;");
  MUST(db, DROP_ORDERS_TRIGGERS);
  MUST(db, "ALTER TABLE orders ADD COLUMN extra TEXT;"
           "INSERT INTO _immu_columns (table_id, col_id, from_tx, name, type, max_len, nullable, pk_pos)"
           " VALUES (1, 5, 2, 'extra', 'VARCHAR', NULL, 1, NULL);");
  MUST(db, "CREATE TRIGGER _immu_ai_orders AFTER INSERT ON orders BEGIN"
           "  SELECT immu_record(1, 1, NEW.id); END;");
  MUST(db, "INSERT INTO orders VALUES (3, 'c', 3.0, NULL, 'x')"); /* cache now has 5 columns */
  MUST(db, "ROLLBACK;");
  /* Now another connection commits a different column 5 (INTEGER). A
     version counter would reach the same value db cached inside the
     rolled-back transaction, and db would encode with the stale VARCHAR
     definition; a random version cannot collide. */
  MUST(db2, "BEGIN;");
  MUST(db2, DROP_ORDERS_TRIGGERS);
  MUST(db2, "ALTER TABLE orders ADD COLUMN qty INTEGER;"
            "INSERT INTO _immu_columns (table_id, col_id, from_tx, name, type, max_len, nullable, pk_pos)"
            " VALUES (1, 5, 2, 'qty', 'INTEGER', NULL, 1, NULL);");
  MUST(db2, "CREATE TRIGGER _immu_ai_orders AFTER INSERT ON orders BEGIN"
            "  SELECT immu_record(1, 1, NEW.id); END;");
  MUST(db2, "COMMIT;");
  MUST(db, "INSERT INTO orders VALUES (4, 'd', 4.0, 'n', 42)");
  CHECK(one_int(db, "SELECT count(*) FROM _immu_entries WHERE tx_id = (SELECT max(tx_id) FROM _immu_tx)"
                    " AND hex(value) LIKE '00000005%' AND hex(value) LIKE '%00000005' || '00000008' || '000000000000002A'") == 1,
        "catalog: after the rollback, the committed INTEGER column 5 is used");
  MUST(db2, "INSERT INTO orders VALUES (5, 'e', 5.0, NULL, NULL)");
  CHECK(last_tx(db) == 4, "catalog: 4 transactions");
  check_ledger(db, "catalog");
  close_db(db2);
  close_db(db);

  /* F1 (docs/decisions/phase5.md): a ledgered file attached to another
     ledgered connection. A write to the attached table must fail loudly and
     must not land in the main file's ledger. */
  db = open_db("attach_aux", 1);
  setup_tables(db, "versioned");
  MUST(db, "INSERT INTO orders VALUES (1, 'aux', 1.0)");
  close_db(db);
  db = open_db("attach_main", 1);
  setup_tables(db, "versioned");
  MUST(db, "INSERT INTO orders VALUES (1, 'main', 1.0)");
  {
    char sql[1200];
    snprintf(sql, sizeof sql, "ATTACH '%s/attach_aux.db' AS aux", g_dir);
    MUST(db, sql);
  }
  /* A write to aux alone: main has no write transaction, refused. */
  MUST_FAIL(db, "INSERT INTO aux.orders VALUES (2, 'x', 2.0)", "write transaction");
  /* In a transaction that also writes main: the row is not in main, refused. */
  MUST_FAIL(db, "BEGIN; INSERT INTO main.orders VALUES (5, 'm', 5.0); INSERT INTO aux.orders VALUES (2, 'x', 2.0);",
            "main database");
  MUST(db, "ROLLBACK");
  CHECK(one_int(db, "SELECT count(*) FROM main._immu_entries") == 1 &&
            one_int(db, "SELECT count(*) FROM aux._immu_entries") == 1 &&
            one_int(db, "SELECT count(*) FROM aux.orders") == 1,
        "attach: nothing recorded in either ledger, aux unchanged");
  /* Same key in both files, main also written: main's true state is
     recorded, never aux's values. */
  MUST(db, "BEGIN; INSERT INTO main.orders VALUES (6, 'm', 6.0); UPDATE aux.orders SET customer = 'evil' WHERE id = 1;"
           " COMMIT;");
  CHECK(one_int(db, "SELECT count(*) FROM main._immu_entries WHERE instr(value, 'evil') > 0") == 0 &&
            one_int(db, "SELECT count(*) FROM aux._immu_entries") == 1,
        "attach: aux values never reach the main ledger");
  check_ledger(db, "attach");
  close_db(db);

  /* WAL mode, and a longer chain for the tree (100 transactions). */
  db = open_db("wal", 1);
  MUST(db, "PRAGMA journal_mode = WAL");
  setup_tables(db, "versioned");
  {
    int i;
    char sql[128];
    for (i = 1; i <= 100; i++) {
      snprintf(sql, sizeof sql, "INSERT INTO orders VALUES (%d, 'x', %d.5)", i, i);
      MUST(db, sql);
    }
  }
  CHECK(check_ledger(db, "wal") == 100, "wal: 100 transactions");
  close_db(db);

  printf("part 3: boundary and failure cases: %s\n", failures == before ? "ok" : "FAILED");
}

int main(int argc, char **argv) {
  if (argc != 2) {
    printf("usage: test_ledger DIR\n");
    return 2;
  }
  g_dir = argv[1];
  printf("SQLite %s\n", sqlite3_libversion());
  part1_vectors();
  part3_cases();
  printf("test_ledger: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
