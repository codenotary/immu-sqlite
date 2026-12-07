/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * immu_history and immu_audit (docs/decisions/phase2.md section 6).
 *
 * Builds one ledger through the public SQL API (enable, alter, disable,
 * chunked backfill, multi-column keys, deletes, a pinned signer and a
 * signed state), checks immu_history output exactly, checks that
 * immu_audit is empty on the clean ledger (also inside a write transaction
 * and with the table argument), then tampers copies of the file in each way
 * the plan's threat model lists and asserts that the audit reports exactly
 * the expected set of check names.
 *
 * Tampering uses a second connection without the extension. Where the
 * generated triggers should stay intact, that connection defines a no-op
 * immu_record(), so rows change behind the ledger without touching the
 * schema. Where shadow tables are edited, their protection triggers are
 * dropped and recreated byte for byte around the edit, so only the data
 * change is visible to the audit.
 */
#include "immu.h"
#include "immu_verify.h"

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

static char dir[900];

static int64_t fixed_clock(void *ctx) {
  (void)ctx;
  return 1763164800;
}

static void path_of(char *out, size_t cap, const char *name) { snprintf(out, cap, "%s/%s.db", dir, name); }

static sqlite3 *open_ext(const char *name, int fresh) {
  char p[1024];
  sqlite3 *db;
  path_of(p, sizeof p, name);
  if (fresh) remove(p);
  if (sqlite3_open(p, &db) != SQLITE_OK || immu_register(db) != SQLITE_OK) exit(2);
  immu_set_clock(db, fixed_clock, 0);
  sqlite3_exec(db, "PRAGMA synchronous = FULL", 0, 0, 0);
  return db;
}

static void noop_fn(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  (void)argc;
  (void)argv;
  sqlite3_result_null(ctx);
}

/* A connection without the extension; immu_record is a no-op. */
static sqlite3 *open_raw(const char *name) {
  char p[1024];
  sqlite3 *db;
  path_of(p, sizeof p, name);
  if (sqlite3_open(p, &db) != SQLITE_OK) exit(2);
  sqlite3_create_function(db, "immu_record", -1, SQLITE_UTF8, 0, noop_fn, 0, 0);
  return db;
}

static void run(sqlite3 *db, const char *sql) {
  char *e = 0;
  int rc = sqlite3_exec(db, sql, 0, 0, &e);
  CHECK(rc == SQLITE_OK, "%s -> %s", sql, e ? e : "");
  sqlite3_free(e);
}

static void run_fail(sqlite3 *db, const char *sql, const char *want) {
  char *e = 0;
  int rc = sqlite3_exec(db, sql, 0, 0, &e);
  CHECK(rc != SQLITE_OK && e && strstr(e, want), "%s should fail with '%s', got %s", sql, want, e ? e : "success");
  sqlite3_free(e);
}

/* All rows of a query, columns joined by '|', rows by '\n'. Caller frees. */
static char *lines(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st;
  sqlite3_str *s = sqlite3_str_new(0);
  int rc, i, first = 1;
  rc = sqlite3_prepare_v2(db, sql, -1, &st, 0);
  if (rc != SQLITE_OK) {
    sqlite3_str_appendf(s, "ERROR: %s", sqlite3_errmsg(db));
    return sqlite3_str_finish(s);
  }
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    if (!first) sqlite3_str_appendchar(s, 1, '\n');
    first = 0;
    for (i = 0; i < sqlite3_column_count(st); i++) {
      const char *t = (const char *)sqlite3_column_text(st, i);
      sqlite3_str_appendf(s, "%s%s", i ? "|" : "", t ? t : "NULL");
    }
  }
  if (rc != SQLITE_DONE) sqlite3_str_appendf(s, "%sERROR: %s", first ? "" : "\n", sqlite3_errmsg(db));
  sqlite3_finalize(st);
  {
    char *r = sqlite3_str_finish(s); /* NULL when empty */
    return r ? r : sqlite3_mprintf("");
  }
}

static void expect_lines(sqlite3 *db, const char *sql, const char *want) {
  char *got = lines(db, sql);
  CHECK(got && !strcmp(got, want), "%s\n--- want ---\n%s\n--- got ---\n%s", sql, want, got ? got : "(null)");
  sqlite3_free(got);
}

/* Distinct check names reported by the audit, sorted, comma-separated. */
static void expect_checks(sqlite3 *db, const char *filter_sql, const char *want, const char *what) {
  char sql[512], *got;
  snprintf(sql, sizeof sql,
           "SELECT coalesce(group_concat(c, ','), '') FROM (SELECT DISTINCT \"check\" AS c FROM %s ORDER BY 1)",
           filter_sql ? filter_sql : "immu_audit");
  got = lines(db, sql);
  CHECK(got && !strcmp(got, want), "%s: audit checks want {%s}, got {%s}", what, want, got ? got : "(null)");
  if (got && strcmp(got, want)) {
    char *all = lines(db, "SELECT * FROM immu_audit");
    printf("  audit rows:\n%s\n", all);
    sqlite3_free(all);
  }
  sqlite3_free(got);
}

static void copy_db(const char *from, const char *to) {
  char a[1024], b[1024], buf[65536];
  FILE *in, *out;
  size_t n;
  path_of(a, sizeof a, from);
  path_of(b, sizeof b, to);
  in = fopen(a, "rb");
  out = fopen(b, "wb");
  if (!in || !out) exit(2);
  while ((n = fread(buf, 1, sizeof buf, in)) > 0) fwrite(buf, 1, n, out);
  fclose(in);
  fclose(out);
}

/* Run sql on raw with every trigger on table dropped and then recreated
   with its exact original text. */
static void unprotected(sqlite3 *raw, const char *table, const char *sql) {
  sqlite3_stmt *st;
  char *names[32], *defs[32], *q;
  int n = 0, i;
  sqlite3_prepare_v2(raw, "SELECT name, sql FROM sqlite_schema WHERE type = 'trigger' AND tbl_name = ?1", -1, &st, 0);
  sqlite3_bind_text(st, 1, table, -1, SQLITE_STATIC);
  while (sqlite3_step(st) == SQLITE_ROW && n < 32) {
    names[n] = sqlite3_mprintf("%s", sqlite3_column_text(st, 0));
    defs[n] = sqlite3_mprintf("%s", sqlite3_column_text(st, 1));
    n++;
  }
  sqlite3_finalize(st);
  for (i = 0; i < n; i++) {
    q = sqlite3_mprintf("DROP TRIGGER \"%w\"", names[i]);
    run(raw, q);
    sqlite3_free(q);
  }
  run(raw, sql);
  for (i = 0; i < n; i++) {
    run(raw, defs[i]);
    sqlite3_free(names[i]);
    sqlite3_free(defs[i]);
  }
}

static uint8_t priv_key[32], pub_key[65];

/* Record a signed state for a finalized transaction. */
static void add_state(sqlite3 *db, long long tx, int corrupt_sig) {
  sqlite3_stmt *st;
  uint8_t alh[32], digest[32], sig[IMMU_P256_SIG_MAX];
  size_t n;
  sqlite3_prepare_v2(db, "SELECT alh FROM _immu_tx WHERE tx_id = ?1", -1, &st, 0);
  sqlite3_bind_int64(st, 1, tx);
  CHECK(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_bytes(st, 0) == 32, "tx %lld finalized", tx);
  memcpy(alh, sqlite3_column_blob(st, 0), 32);
  sqlite3_finalize(st);
  immu_state_digest("inspect", 7, (uint64_t)tx, alh, digest);
  n = immu_ecdsa_sign(priv_key, digest, sig);
  CHECK(n > 0, "sign");
  if (corrupt_sig) sig[n - 1] ^= 1;
  sqlite3_prepare_v2(db, "INSERT INTO _immu_states (tx_id, alh, signature) VALUES (?1, ?2, ?3)", -1, &st, 0);
  sqlite3_bind_int64(st, 1, tx);
  sqlite3_bind_blob(st, 2, alh, 32, SQLITE_STATIC);
  sqlite3_bind_blob(st, 3, sig, (int)n, SQLITE_STATIC);
  CHECK(sqlite3_step(st) == SQLITE_DONE, "insert state: %s", sqlite3_errmsg(db));
  sqlite3_finalize(st);
}

static long long last_tx(sqlite3 *db) {
  sqlite3_stmt *st;
  long long n = 0;
  sqlite3_prepare_v2(db, "SELECT max(tx_id) FROM _immu_tx", -1, &st, 0);
  if (sqlite3_step(st) == SQLITE_ROW) n = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return n;
}

/* ---- the clean ledger ---------------------------------------------------- */

static void build_clean(void) {
  sqlite3 *db = open_ext("clean", 1);
  char *s;
  run(db, "SELECT immu_init('inspect')");
  /* tx 1..9: one row through every kind of change. */
  run(db, "BEGIN; CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT;"
          " SELECT immu_enable('orders'); COMMIT;");                                         /* 1 */
  run(db, "INSERT INTO orders VALUES (1, 'acme', 120.0)");                                   /* 2 */
  run(db, "UPDATE orders SET total = 130.25 WHERE id = 1");                                  /* 3 */
  run(db, "SELECT immu_alter('orders', 'ALTER TABLE orders ADD COLUMN note TEXT')");          /* 4 */
  run(db, "UPDATE orders SET note = 'hi' WHERE id = 1");                                     /* 5 */
  run(db, "SELECT immu_alter('orders', 'ALTER TABLE orders RENAME COLUMN customer TO client')"); /* 6 */
  run(db, "SELECT immu_alter('orders', 'ALTER TABLE orders DROP COLUMN note')");             /* 7 */
  run(db, "UPDATE orders SET total = 1.5 WHERE id = 1");                                     /* 8 */
  run(db, "DELETE FROM orders WHERE id = 1");                                                /* 9 */
  /* tx 10..13: a multi-column key, renamed through immu_alter. */
  run(db, "BEGIN; CREATE TABLE pairs (n INTEGER, code TEXT, label TEXT, PRIMARY KEY (n, code)) STRICT;"
          " SELECT immu_enable('pairs', 'versioned', '{\"max_len\": {\"code\": 16}}'); COMMIT;"); /* 10 */
  run(db, "INSERT INTO pairs VALUES (1, 'b', 'x'), (2, 'a', NULL), (-3, 'a''q', 'z')");      /* 11 */
  run(db, "UPDATE pairs SET label = 'y' WHERE n = 1 AND code = 'b'");                        /* 12 */
  run(db, "SELECT immu_alter('pairs', 'ALTER TABLE pairs RENAME COLUMN code TO kode')");     /* 13 */
  /* tx 14..15: more rows. */
  run(db, "INSERT INTO orders VALUES (2, 'globex', 10.0), (3, 'initech', NULL), (-4, 'neg', 0.5)"); /* 14 */
  run(db, "UPDATE orders SET total = 11.0 WHERE id = 2");                                    /* 15 */
  /* tx 16..17: disable and re-enable under the same name; append-only. */
  run(db, "BEGIN; CREATE TABLE scratch (id INTEGER PRIMARY KEY, v TEXT NOT NULL) STRICT;"
          " SELECT immu_enable('scratch', 'append_only'); INSERT INTO scratch VALUES (1, 'a'); COMMIT;"); /* 16 */
  run(db, "BEGIN; SELECT immu_disable('scratch'); DROP TABLE scratch;"
          " CREATE TABLE scratch (id INTEGER PRIMARY KEY, w REAL) STRICT; SELECT immu_enable('scratch', 'append_only');"
          " INSERT INTO scratch VALUES (7, 0.25); COMMIT;"); /* 17 */
  /* tx 18: existing rows, chunked backfill (1100 rows: 1024 per call). */
  run(db, "BEGIN; CREATE TABLE big (id INTEGER PRIMARY KEY, v TEXT) STRICT;"
          " WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 1100)"
          " INSERT INTO big SELECT i, 'v' || i FROM c;"
          " SELECT immu_enable('big', 'versioned', '{\"backfill\":\"chunked\"}'); COMMIT;"); /* 18 */
  expect_lines(db, "SELECT \"check\", table_name, pk FROM immu_audit", "backfill_pending|big|NULL");
  expect_lines(db, "SELECT immu_backfill('big')", "1024"); /* 19 */
  expect_lines(db, "SELECT \"check\", table_name, pk FROM immu_audit", "backfill_pending|big|1024");
  run(db, "UPDATE big SET v = 'changed' WHERE id = 1050"); /* 20: recorded by the trigger in the window */
  expect_lines(db, "SELECT \"check\", table_name, pk FROM immu_audit", "backfill_pending|big|1024");
  expect_lines(db, "SELECT immu_backfill('big')", "76");   /* 21 */
  expect_lines(db, "SELECT immu_backfill('big')", "0");    /* writes only the cursor, no transaction */
  expect_lines(db, "SELECT count(*) FROM _immu_entries WHERE table_id = 5", "1100");
  /* Signer pinned, one signed state; a final transaction after it. */
  {
    sqlite3_stmt *st;
    immu_ecdsa_make_key(priv_key, pub_key);
    sqlite3_prepare_v2(db, "SELECT immu_pin_signer(?1)", -1, &st, 0);
    sqlite3_bind_blob(st, 1, pub_key, 65, SQLITE_STATIC);
    CHECK(sqlite3_step(st) == SQLITE_ROW, "pin: %s", sqlite3_errmsg(db));
    sqlite3_finalize(st);
  }
  add_state(db, 15, 0);
  run(db, "INSERT INTO orders VALUES (5, 'umbrella', 2.0)"); /* 22 */
  CHECK(last_tx(db) == 22, "clean ledger has 22 transactions, got %lld", last_tx(db));
  s = lines(db, "SELECT * FROM immu_audit");
  CHECK(s && !strcmp(s, ""), "clean ledger: audit should be empty, got:\n%s", s);
  sqlite3_free(s);
  sqlite3_close(db);
}

/* ---- immu_history ------------------------------------------------------------ */

static void test_history(void) {
  sqlite3 *db;
  copy_db("clean", "hist");
  db = open_ext("hist", 0);
  expect_lines(db,
               "SELECT tx_id, ts, deleted, col_id, col_name, quote(value) FROM immu_history('orders', 1)",
               "2|1763164800|0|1|id|1\n"
               "2|1763164800|0|2|customer|'acme'\n"
               "2|1763164800|0|3|total|120.0\n"
               "3|1763164800|0|1|id|1\n"
               "3|1763164800|0|2|customer|'acme'\n"
               "3|1763164800|0|3|total|130.25\n"
               "5|1763164800|0|1|id|1\n"
               "5|1763164800|0|2|customer|'acme'\n"
               "5|1763164800|0|3|total|130.25\n"
               "5|1763164800|0|4|note|'hi'\n"
               "8|1763164800|0|1|id|1\n"
               "8|1763164800|0|2|client|'acme'\n"
               "8|1763164800|0|3|total|1.5\n"
               "9|1763164800|1|1|id|1\n"
               "9|1763164800|1|2|client|'acme'\n"
               "9|1763164800|1|3|total|1.5");
  /* NULL columns are absent; typeof follows the column type. */
  expect_lines(db, "SELECT tx_id, col_name, typeof(value) FROM immu_history('orders', 3)",
               "14|id|integer\n14|client|text");
  expect_lines(db, "SELECT tx_id, col_name, quote(value) FROM immu_history('orders', -4)",
               "14|id|-4\n14|client|'neg'\n14|total|0.5");
  /* Multi-column key, as arguments and as a JSON array; the key column was
     renamed at tx 13, which is after these entries. */
  expect_lines(db, "SELECT tx_id, col_id, col_name, quote(value) FROM immu_history('pairs', 1, 'b')",
               "11|1|n|1\n11|2|code|'b'\n11|3|label|'x'\n12|1|n|1\n12|2|code|'b'\n12|3|label|'y'");
  expect_lines(db, "SELECT tx_id, col_name, quote(value) FROM immu_history('pairs', '[1, \"b\"]') WHERE tx_id = 12",
               "12|n|1\n12|code|'b'\n12|label|'y'");
  expect_lines(db, "SELECT tx_id, col_name, quote(value) FROM immu_history('pairs', -3, 'a''q')",
               "11|n|-3\n11|code|'a''q'\n11|label|'z'");
  run(db, "UPDATE pairs SET label = 'w' WHERE n = 2 AND kode = 'a'");
  expect_lines(db, "SELECT tx_id, col_name, quote(value) FROM immu_history('pairs', 2, 'a')",
               "11|n|2\n11|code|'a'\n23|n|2\n23|kode|'a'\n23|label|'w'");
  /* Hidden columns, backfilled rows, the re-enabled table. */
  expect_lines(db, "SELECT tbl, pk1, pk2, count(*) FROM immu_history('pairs', 1, 'b')", "pairs|1|b|6");
  expect_lines(db, "SELECT tx_id, quote(value) FROM immu_history('big', 1050) WHERE col_name = 'v'", "20|'changed'");
  expect_lines(db, "SELECT tx_id, quote(value) FROM immu_history('big', 1) WHERE col_name = 'v'", "19|'v1'");
  expect_lines(db, "SELECT tx_id, col_name, quote(value) FROM immu_history('scratch', 7)", "17|id|7\n17|w|0.25");
  expect_lines(db, "SELECT count(*) FROM immu_history('scratch', 1)", "0");
  expect_lines(db, "SELECT count(*) FROM immu_history('orders', 99)", "0");
  /* Errors. */
  run_fail(db, "SELECT * FROM immu_history('orders')", "pass the key value");
  run_fail(db, "SELECT * FROM immu_history('nosuch', 1)", "not ledgered");
  run_fail(db, "SELECT * FROM immu_history('pairs', 1)", "2 key columns");
  run_fail(db, "SELECT * FROM immu_history('orders', 1, 2)", "1 key column");
  run_fail(db, "SELECT * FROM immu_history('orders', 'x')", "INTEGER column holds a non-integer");
  run_fail(db, "SELECT * FROM immu_history", "needs");
  run(db, "SELECT immu_disable('pairs')");
  run_fail(db, "SELECT * FROM immu_history('pairs', 1, 'b')", "disabled");
  /* The disabled table's catalog deletions are consistent too. */
  expect_checks(db, 0, "", "after disable");
  sqlite3_close(db);
}

/* ---- immu_audit on the clean ledger ------------------------------------------ */

static void test_audit_clean(void) {
  sqlite3 *db;
  copy_db("clean", "clean2");
  db = open_ext("clean2", 0);
  expect_checks(db, 0, "", "clean");
  expect_checks(db, "immu_audit('orders')", "", "clean, filtered");
  run_fail(db, "SELECT * FROM immu_audit('nosuch')", "not a ledgered table");
  /* Inside a write transaction, with an unfinalized transaction of our own;
     the audit writes nothing. */
  run(db, "BEGIN; INSERT INTO orders VALUES (6, 'x', 1.0); UPDATE big SET v = 'y' WHERE id = 3");
  expect_checks(db, 0, "", "inside a write transaction");
  expect_lines(db, "SELECT total_changes() > 0", "1");
  run(db, "ROLLBACK");
  {
    long long before = sqlite3_total_changes(db);
    expect_checks(db, 0, "", "again");
    CHECK(sqlite3_total_changes(db) == before, "audit changed rows");
  }
  /* A read-only connection works too. */
  {
    char p[1024];
    sqlite3 *ro;
    path_of(p, sizeof p, "clean2");
    CHECK(sqlite3_open_v2(p, &ro, SQLITE_OPEN_READONLY, 0) == SQLITE_OK && immu_register(ro) == SQLITE_OK, "open ro");
    expect_checks(ro, 0, "", "read-only connection");
    sqlite3_close(ro);
  }
  sqlite3_close(db);
}

/* ---- tampering ----------------------------------------------------------------- */

typedef void (*tamper_fn)(sqlite3 *raw);

static void case_run(const char *name, tamper_fn fn, const char *want, const char *detail_sql, const char *detail_want) {
  sqlite3 *raw, *db;
  copy_db("clean", name);
  raw = open_raw(name);
  fn(raw);
  sqlite3_close(raw);
  db = open_ext(name, 0);
  expect_checks(db, 0, want, name);
  if (detail_sql) expect_lines(db, detail_sql, detail_want);
  if (getenv("IMMU_TEST_VERBOSE")) { /* show every finding of every case */
    char *all = lines(db, "SELECT * FROM immu_audit");
    printf("== %s\n%s\n", name, all);
    sqlite3_free(all);
  }
  sqlite3_close(db);
}

static void t_row_edit(sqlite3 *r) { run(r, "UPDATE orders SET total = 999.0 WHERE id = 2"); }
static void t_row_edit_dropped_trigger(sqlite3 *r) {
  run(r, "DROP TRIGGER _immu_au_orders; UPDATE orders SET client = 'evil' WHERE id = 3");
}
static void t_row_delete(sqlite3 *r) { run(r, "DELETE FROM orders WHERE id = -4"); }
static void t_row_insert(sqlite3 *r) { run(r, "INSERT INTO orders VALUES (77, 'ghost', 1.0)"); }
static void t_pair_edit(sqlite3 *r) { run(r, "UPDATE pairs SET label = 'q' WHERE n = 1 AND kode = 'b'"); }
static void t_entry_value(sqlite3 *r) {
  /* An old (not latest) entry of orders id 2: its insert at tx 14. */
  unprotected(r, "_immu_entries",
              "UPDATE _immu_entries SET value = CAST(replace(CAST(value AS TEXT), 'globex', 'GLOBEX') AS BLOB)"
              " WHERE tx_id = 14 AND table_id = 1 AND instr(value, CAST('globex' AS BLOB)) > 0");
}
static void t_entry_swap_pair(sqlite3 *r) {
  /* Move entry (value, hvalue) of orders id 3 onto orders id 2 in tx 14:
     a consistent pair, so only Eh (and the row checks) can see it. */
  unprotected(r, "_immu_entries",
              "UPDATE _immu_entries SET (value, hvalue) = (SELECT value, hvalue FROM _immu_entries"
              "  WHERE tx_id = 14 AND key = (SELECT max(key) FROM _immu_entries WHERE tx_id = 14 AND table_id = 1))"
              " WHERE tx_id = 14 AND key = (SELECT min(key) FROM _immu_entries WHERE tx_id = 14 AND table_id = 1)");
}
static void t_tx_ts(sqlite3 *r) { unprotected(r, "_immu_tx", "UPDATE _immu_tx SET ts = ts + 1 WHERE tx_id = 5"); }
static void t_tx_prev(sqlite3 *r) {
  unprotected(r, "_immu_tx", "UPDATE _immu_tx SET prev_alh = zeroblob(32) WHERE tx_id = 7");
}
static void t_tx_alh(sqlite3 *r) {
  unprotected(r, "_immu_tx", "UPDATE _immu_tx SET alh = zeroblob(32) WHERE tx_id = 21");
}
static void t_tx_nentries(sqlite3 *r) {
  unprotected(r, "_immu_tx", "UPDATE _immu_tx SET n_entries = n_entries + 1 WHERE tx_id = 3");
}
static void t_idx(sqlite3 *r) {
  unprotected(r, "_immu_entries", "UPDATE _immu_entries SET idx = idx + 100 WHERE tx_id = 14");
}
static void t_node_remove(sqlite3 *r) {
  unprotected(r, "_immu_nodes", "DELETE FROM _immu_nodes WHERE level = 1 AND idx = 2");
}
static void t_node_edit(sqlite3 *r) {
  unprotected(r, "_immu_nodes", "UPDATE _immu_nodes SET hash = zeroblob(32) WHERE level = 0 AND idx = 4");
}
static void t_drop_trigger(sqlite3 *r) { run(r, "DROP TRIGGER _immu_ai_pairs"); }
static void t_edit_trigger(sqlite3 *r) {
  run(r, "DROP TRIGGER _immu_bd_orders;"
         " CREATE TRIGGER \"_immu_bd_orders\" BEFORE DELETE ON \"orders\" BEGIN SELECT 1; END");
}
static void t_extra_trigger(sqlite3 *r) {
  run(r, "CREATE TRIGGER _immu_zz_orders AFTER INSERT ON orders BEGIN SELECT 1; END");
}
static void t_alter_add(sqlite3 *r) { run(r, "ALTER TABLE orders ADD COLUMN extra INTEGER DEFAULT 5"); }
static void t_alter_rename(sqlite3 *r) { run(r, "ALTER TABLE orders RENAME COLUMN client TO buyer"); }
static void t_drop_table(sqlite3 *r) { run(r, "DROP TABLE big"); }
static void t_protection_dropped(sqlite3 *r) { run(r, "DROP TRIGGER _immu_entries_bu"); }
static void t_shadow_extra(sqlite3 *r) {
  run(r, "CREATE TRIGGER _immu_evil AFTER INSERT ON _immu_entries BEGIN SELECT 1; END");
}
static void t_shadow_extra_upper(sqlite3 *r) {
  run(r, "CREATE TRIGGER evil AFTER INSERT ON _IMMU_STATES BEGIN SELECT 1; END");
}
static void t_bad_value(sqlite3 *r) {
  run(r, "DROP TRIGGER _immu_au_pairs; UPDATE pairs SET kode = '0123456789abcdefXYZ' WHERE n = 2");
}
static void t_node_negative(sqlite3 *r) {
  unprotected(r, "_immu_nodes", "INSERT INTO _immu_nodes VALUES (-1, 7, zeroblob(32))");
}
static void t_columns_name(sqlite3 *r) {
  unprotected(r, "_immu_columns", "UPDATE _immu_columns SET name = 'cust' WHERE table_id = 1 AND name = 'client'");
}
static void t_catalog_entry_deleted(sqlite3 *r) {
  /* Remove the CTL.TABLE entry of pairs (tx 10); the header is left as is. */
  unprotected(r, "_immu_entries",
              "DELETE FROM _immu_entries WHERE tx_id = 10 AND key >= CAST(x'0243544C2E5441424C45' AS BLOB)"
              " AND key < CAST(x'0243544C2E5441424C46' AS BLOB)");
}
static void t_cursor_reopened(sqlite3 *r) {
  /* Re-open the finished backfill of big (NULL -> start; the protection
     triggers refuse it, so they are bypassed). Every row has an entry, so
     only the pending marker shows. */
  unprotected(r, "_immu_tables", "UPDATE _immu_tables SET backfill_after = x'' WHERE name = 'big'");
}
static void t_tableid_helper(sqlite3 *r) {
  unprotected(r, "_immu_entries", "UPDATE _immu_entries SET table_id = 2 WHERE tx_id = 2");
}
static void t_extra_entry(sqlite3 *r) {
  /* An R. entry for orders id 77 slipped into tx 14. */
  unprotected(r, "_immu_entries",
              "INSERT INTO _immu_entries (tx_id, key, idx, md, value, hvalue, table_id)"
              " SELECT 14, CAST(x'02522E' || x'00000001' || x'00000001' || x'00000000' || x'80800000000000004D' AS BLOB),"
              "  3, NULL, value, hvalue, 1 FROM _immu_entries WHERE tx_id = 14 AND table_id = 1 LIMIT 1");
}
static void t_state_alh(sqlite3 *r) {
  unprotected(r, "_immu_states", "UPDATE _immu_states SET alh = zeroblob(32) WHERE tx_id = 15");
}
static void t_state_sig(sqlite3 *r) {
  unprotected(r, "_immu_states",
              "UPDATE _immu_states SET signature = substr(signature, 1, length(signature) - 1) ||"
              " x'00' WHERE tx_id = 15");
}
static void t_meta_key(sqlite3 *r) {
  unprotected(r, "_immu_meta", "UPDATE _immu_meta SET value = x'0102' WHERE key = 'signer_public_key'");
}

/* Cut the last transactions off, consistently: tx rows, entries and the
   nodes over the removed leaves. The rows and a recorded state remain. */
static void cut_tail(void) {
  sqlite3 *db, *r;
  copy_db("clean", "cut");
  db = open_ext("cut", 0);
  run(db, "UPDATE orders SET total = 12.0 WHERE id = 2");      /* 23 */
  run(db, "INSERT INTO orders VALUES (8, 'late', 3.0)");       /* 24 */
  run(db, "INSERT INTO pairs VALUES (9, 'z', 'q')");           /* 25 */
  run(db, "INSERT INTO big VALUES (2000, 'tail')");            /* 26 */
  CHECK(last_tx(db) == 26, "cut: 26 transactions");
  add_state(db, 24, 0);
  expect_checks(db, 0, "", "before the cut");
  sqlite3_close(db);
  r = open_raw("cut");
  unprotected(r, "_immu_entries", "DELETE FROM _immu_entries WHERE tx_id >= 23");
  unprotected(r, "_immu_tx", "DELETE FROM _immu_tx WHERE tx_id >= 23");
  unprotected(r, "_immu_nodes", "DELETE FROM _immu_nodes WHERE idx >= (22 >> level)");
  sqlite3_close(r);
  db = open_ext("cut", 0);
  expect_checks(db, 0, "row_mismatch,row_missing_entry,state", "cut-off tail");
  expect_lines(db, "SELECT \"check\", table_name, pk, tx_id FROM immu_audit WHERE \"check\" <> 'state' ORDER BY 2, 3",
               "row_missing_entry|big|2000|NULL\n"
               "row_mismatch|orders|2|15\n"
               "row_missing_entry|orders|8|NULL\n"
               "row_missing_entry|pairs|[9,\"z\"]|NULL");
  expect_lines(db, "SELECT tx_id FROM immu_audit WHERE \"check\" = 'state'", "24");
  /* Without a recorded state the cut is invisible locally (plan, threat
     model: needs an external state); here the live rows still show it. */
  sqlite3_close(db);
}

/* Cut the unfinalized last transaction with its rows: undetectable without
   an external state, as the plan says. */
static void cut_tail_undetectable(void) {
  sqlite3 *db, *r;
  copy_db("clean", "cut2");
  r = open_raw("cut2");
  run(r, "DELETE FROM orders WHERE id = 5");
  /* tx 22 is the last, unfinalized: the protection triggers allow it. */
  run(r, "DELETE FROM _immu_entries WHERE tx_id = 22; DELETE FROM _immu_tx WHERE tx_id = 22");
  sqlite3_close(r);
  db = open_ext("cut2", 0);
  expect_checks(db, 0, "", "cut of the unfinalized last transaction (needs an external state)");
  sqlite3_close(db);
}

static void test_tamper(void) {
  case_run("t_row_edit", t_row_edit, "row_mismatch",
           "SELECT table_name, pk, tx_id, detail FROM immu_audit",
           "orders|2|15|live row differs from its latest entry in: total");
  case_run("t_row_edit_filter", t_row_edit, "row_mismatch",
           "SELECT count(*) FROM immu_audit WHERE lower(tbl) = 'orders' AND tbl LIKE 'ord%' AND tbl IS NOT NULL", "1");
  case_run("t_row_edit_dropped_trigger", t_row_edit_dropped_trigger, "row_mismatch,trigger",
           "SELECT \"check\", pk, detail FROM immu_audit ORDER BY 1",
           "row_mismatch|3|live row differs from its latest entry in: client\n"
           "trigger|NULL|trigger _immu_au_orders is missing");
  case_run("t_row_delete", t_row_delete, "entry_without_row", "SELECT table_name, pk, tx_id FROM immu_audit",
           "orders|-4|14");
  case_run("t_row_insert", t_row_insert, "row_missing_entry", "SELECT table_name, pk, tx_id FROM immu_audit",
           "orders|77|NULL");
  case_run("t_pair_edit", t_pair_edit, "row_mismatch", "SELECT pk FROM immu_audit", "[1,\"b\"]");
  case_run("t_entry_value", t_entry_value, "hvalue", "SELECT table_name, pk, tx_id FROM immu_audit", "orders|2|14");
  case_run("t_entry_swap_pair", t_entry_swap_pair, "eh,row_mismatch", "SELECT \"check\", pk, tx_id FROM immu_audit",
           "eh|NULL|14\nrow_mismatch|-4|14");
  case_run("t_tx_ts", t_tx_ts, "alh", "SELECT tx_id FROM immu_audit", "5");
  case_run("t_tx_prev", t_tx_prev, "alh,chain", "SELECT \"check\", tx_id FROM immu_audit ORDER BY 1", "alh|7\nchain|7");
  case_run("t_tx_alh", t_tx_alh, "alh,chain,tree", 0, 0);
  case_run("t_tx_nentries", t_tx_nentries, "alh,chain", 0, 0);
  case_run("t_idx", t_idx, "idx", "SELECT tx_id FROM immu_audit", "14");
  case_run("t_node_remove", t_node_remove, "tree", "SELECT detail FROM immu_audit", "node level 1 idx 2 is missing");
  case_run("t_node_edit", t_node_edit, "tree", "SELECT detail FROM immu_audit",
           "node level 0 idx 4 differs from its recomputed hash");
  case_run("t_drop_trigger", t_drop_trigger, "trigger", "SELECT table_name, detail FROM immu_audit",
           "pairs|trigger _immu_ai_pairs is missing");
  case_run("t_edit_trigger", t_edit_trigger, "trigger", "SELECT detail FROM immu_audit",
           "trigger _immu_bd_orders differs from the generated text");
  case_run("t_extra_trigger", t_extra_trigger, "trigger", "SELECT detail FROM immu_audit",
           "unexpected trigger _immu_zz_orders on the table");
  case_run("t_alter_add", t_alter_add, "schema", "SELECT detail FROM immu_audit", "table has 4 columns, the ledger 3");
  case_run("t_alter_rename", t_alter_rename, "schema", 0, 0);
  case_run("t_drop_table", t_drop_table, "table_missing", "SELECT table_name FROM immu_audit", "big");
  case_run("t_protection_dropped", t_protection_dropped, "shadow", "SELECT table_name, detail FROM immu_audit",
           "_immu_entries|trigger _immu_entries_bu is missing");
  case_run("t_shadow_extra_upper", t_shadow_extra_upper, "shadow", 0, 0);
  case_run("t_bad_value", t_bad_value, "entry_without_row,row_mismatch,trigger", "SELECT count(*) FROM immu_audit WHERE detail LIKE '%maximum length%'", "1");
  case_run("t_node_negative", t_node_negative, "tree", "SELECT detail FROM immu_audit", "extra node level -1 idx 7");
  case_run("t_shadow_extra", t_shadow_extra, "shadow", "SELECT detail FROM immu_audit",
           "unexpected trigger _immu_evil on a shadow table");
  case_run("t_columns_name", t_columns_name, "catalog,schema", 0, 0);
  case_run("t_catalog_entry_deleted", t_catalog_entry_deleted, "catalog,chain,eh", 0, 0);
  case_run("t_cursor_reopened", t_cursor_reopened, "backfill_pending", "SELECT table_name, pk FROM immu_audit", "big|NULL");
  case_run("t_tableid_helper", t_tableid_helper, "entry", 0, 0);
  case_run("t_extra_entry", t_extra_entry, "chain,eh,entry_without_row",
           "SELECT pk FROM immu_audit WHERE \"check\" = 'entry_without_row'", "77");
  case_run("t_state_alh", t_state_alh, "state", "SELECT tx_id, detail FROM immu_audit",
           "15|recorded Alh differs from the transaction's Alh\n"
           "15|signature does not verify under the pinned signer key");
  case_run("t_state_sig", t_state_sig, "state", "SELECT detail FROM immu_audit",
           "signature does not verify under the pinned signer key");
  case_run("t_meta_key", t_meta_key, "meta", 0, 0);
  cut_tail();
  cut_tail_undetectable();
  /* Clearing a pending cursor turns the unrecorded rows into
     row_missing_entry (decisions 1.4). */
  {
    sqlite3 *db = open_ext("bf", 1), *r;
    run(db, "SELECT immu_init('inspect')");
    run(db, "BEGIN; CREATE TABLE b (id INTEGER PRIMARY KEY, v TEXT) STRICT;"
            " WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 1030)"
            " INSERT INTO b SELECT i, 'v' FROM c; SELECT immu_enable('b', 'versioned', '{\"backfill\":\"chunked\"}'); COMMIT;");
    run(db, "SELECT immu_backfill('b')");
    expect_lines(db, "SELECT \"check\", pk FROM immu_audit", "backfill_pending|1024");
    sqlite3_close(db);
    r = open_raw("bf");
    run(r, "UPDATE _immu_tables SET backfill_after = NULL WHERE name = 'b'"); /* allowed by the triggers */
    sqlite3_close(r);
    db = open_ext("bf", 0);
    expect_lines(db, "SELECT \"check\", count(*), min(pk), max(pk) FROM immu_audit GROUP BY 1",
                 "row_missing_entry|6|1025|1030");
    sqlite3_close(db);
  }
}

/* ---- refusals that keep the ledger true ------------------------------------- */

static void test_refusals(void) {
  sqlite3 *db = open_ext("refuse", 1);
  run(db, "SELECT immu_init('refuse'); CREATE TABLE t (id INTEGER PRIMARY KEY, x NUMERIC);"
          " SELECT immu_enable('t', 'versioned', '{\"column_types\": {\"x\": \"FLOAT\"}}'); INSERT INTO t VALUES (1, 2)");
  run(db, "INSERT INTO t VALUES (2, 2)");
  /* An integer that a FLOAT entry cannot hold exactly. */
  run_fail(db, "INSERT INTO t VALUES (3, 9007199254740993)", "cannot hold exactly");
  run(db, "INSERT INTO t VALUES (3, 9007199254740992)");
  /* A host trigger with RAISE(IGNORE) is named by immu_check. */
  run(db, "CREATE TRIGGER skip BEFORE DELETE ON t WHEN OLD.id = 2 BEGIN SELECT RAISE(IGNORE); END");
  expect_lines(db, "SELECT count(*) FROM immu_check WHERE \"check\" = 'host_trigger' AND detail LIKE '%RAISE(IGNORE)%'", "1");
  /* A failed admin call says why. */
  run_fail(db, "BEGIN; SELECT immu_alter('t', 'ALTER TABLE t ADD COLUMN w INTEGER');"
               " SELECT immu_alter('t', 'ALTER TABLE t DROP COLUMN w')", "constraint");
  run(db, "ROLLBACK");
  sqlite3_close(db);
  /* Keys are ordered by their UTF-8 bytes. */
  db = open_ext("utf16", 1);
  run(db, "PRAGMA encoding = 'UTF-16le'");
  run_fail(db, "SELECT immu_init('wide')", "UTF-8");
  sqlite3_close(db);
}

int main(int argc, char **argv) {
  snprintf(dir, sizeof dir, "%s", argc > 1 ? argv[1] : "build/inspect");
  {
    char cmd[1024];
    snprintf(cmd, sizeof cmd, "mkdir -p '%s'", dir);
    if (system(cmd) != 0) return 2;
  }
  build_clean();
  test_history();
  test_audit_clean();
  test_tamper();
  test_refusals();
  printf("test_inspect: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
