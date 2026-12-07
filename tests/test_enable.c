/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Phase 2: behaviour of immu_enable, immu_backfill, immu_disable and
 * immu_alter beyond the byte-exact replay in test_sql.c: every rejection
 * reason (decisions docs/decisions/phase2.md 1.7), non-STRICT tables,
 * inline and chunked backfill, idempotency, foreign-key rules, collations,
 * append-only mode, disable and re-enable, unsupported ALTERs rolled back,
 * and that every management call is all-or-nothing.
 */
#include "immu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
static char g_err[2048];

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

static int run(sqlite3 *db, const char *sql) {
  char *e = 0;
  int rc = sqlite3_exec(db, sql, 0, 0, &e);
  snprintf(g_err, sizeof g_err, "%s", e ? e : "");
  sqlite3_free(e);
  return rc;
}

#define MUST(db, sql)                                                        \
  do {                                                                       \
    int rc_ = run(db, sql);                                                  \
    CHECK(rc_ == SQLITE_OK, "%s -> %s", sql, g_err);                         \
  } while (0)

#define MUST_FAIL(db, sql, needle)                                           \
  do {                                                                       \
    int rc_ = run(db, sql);                                                  \
    CHECK(rc_ != SQLITE_OK && strstr(g_err, needle), "%s should fail with '%s', got '%s'", sql, needle, g_err); \
  } while (0)

static long long one(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st;
  long long v = -999;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
  else printf("query failed: %s: %s\n", sql, sqlite3_errmsg(db));
  sqlite3_finalize(st);
  return v;
}

static sqlite3 *fresh(const char *dir, const char *name) {
  char path[1024];
  sqlite3 *db;
  snprintf(path, sizeof path, "%s/%s.db", dir, name);
  remove(path);
  if (sqlite3_open(path, &db) != SQLITE_OK || immu_register(db) != SQLITE_OK) exit(2);
  run(db, "PRAGMA synchronous = FULL");
  MUST(db, "SELECT immu_init('t')");
  return db;
}

int main(int argc, char **argv) {
  sqlite3 *db;
  const char *dir;
  if (argc != 2) return 2;
  dir = argv[1];

  /* Rejections: all reasons in one message. */
  db = fresh(dir, "reject");
  MUST(db, "CREATE TABLE nokey (a INTEGER, b TEXT) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('nokey')", "no declared PRIMARY KEY");
  MUST(db, "CREATE TABLE bad (id REAL PRIMARY KEY, x ANY, g INTEGER GENERATED ALWAYS AS (1) VIRTUAL) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('bad')", "only INTEGER and TEXT keys");
  CHECK(strstr(g_err, "column x: type has no immudb mapping") && strstr(g_err, "generated columns"),
        "all reasons reported: %s", g_err);
  MUST(db, "CREATE TABLE tk (k TEXT PRIMARY KEY, v TEXT) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('tk')", "a TEXT key needs its maximum length");
  MUST_FAIL(db, "SELECT immu_enable('tk', 'versioned', '{\"max_len\": {\"k\": 600}}')", "over immudb's limit");
  MUST_FAIL(db, "SELECT immu_enable('tk', 'versioned', '{\"max_len\": {\"k\": 4611686018427387904}}')", "value limit");
  MUST_FAIL(db, "SELECT immu_enable('tk', 'versioned', '{\"max_len\": {\"k\": 2000}}')", "key limit");
  MUST_FAIL(db, "SELECT immu_enable('tk', 'versioned', '{\"max_len\": {\"v\": 4294967297}}')", "value limit");
  MUST_FAIL(db, "SELECT immu_enable('tk', 'versioned', '{\"bogus\": 1}')", "unknown option");
  MUST_FAIL(db, "SELECT immu_enable('tk', 'versioned', '{\"max_len\": {\"nope\": 5}}')", "no column");
  MUST_FAIL(db, "SELECT immu_enable('tk', 'versioned', 'not json')", "JSON object");
  MUST_FAIL(db, "SELECT immu_enable('tk', 'sometimes')", "mode must be");
  MUST(db, "CREATE TABLE nc (k TEXT COLLATE NOCASE PRIMARY KEY, v TEXT) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('nc', 'versioned', '{\"max_len\": {\"k\": 8}}')", "collation must be BINARY");
  MUST(db, "CREATE TABLE \"we ird\" (id INTEGER PRIMARY KEY) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('we ird')", "identifiers");
  MUST(db, "CREATE TABLE badcol (id INTEGER PRIMARY KEY, \"x-y\" TEXT, _rev INTEGER) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('badcol')", "identifiers");
  CHECK(strstr(g_err, "reserved by immudb") != 0, "reserved name reported: %s", g_err);
  MUST_FAIL(db, "SELECT immu_enable('missing')", "no such table");
  MUST(db, "CREATE VIEW vw AS SELECT 1 AS id");
  MUST_FAIL(db, "SELECT immu_enable('vw')", "not an ordinary table");
  MUST_FAIL(db, "SELECT immu_enable('_immu_tx')", "internal tables");
  CHECK(one(db, "SELECT count(*) FROM _immu_tx") == 0 && one(db, "SELECT count(*) FROM _immu_tables") == 0,
        "rejections wrote nothing");
  sqlite3_close(db);

  /* Foreign keys: append-only child with an action, ON UPDATE on a key column. */
  db = fresh(dir, "fk");
  MUST(db, "CREATE TABLE parent (id INTEGER PRIMARY KEY) STRICT");
  MUST(db, "CREATE TABLE child (id INTEGER PRIMARY KEY, p INTEGER REFERENCES parent(id) ON DELETE CASCADE) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('child', 'append_only')", "append-only table");
  MUST(db, "SELECT immu_enable('child', 'versioned')");
  MUST(db, "CREATE TABLE child2 (p INTEGER PRIMARY KEY REFERENCES parent(id) ON UPDATE CASCADE) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('child2')", "ON UPDATE action on key column");
  sqlite3_close(db);

  /* Non-STRICT tables: mapped by affinity, values type-checked at write. */
  db = fresh(dir, "loose");
  MUST(db, "CREATE TABLE loose (id INTEGER PRIMARY KEY, name VARCHAR(20), price DOUBLE, raw BLOB, created DATETIME)");
  MUST_FAIL(db, "SELECT immu_enable('loose')", "column created: type has no immudb mapping");
  MUST(db, "SELECT immu_enable('loose', 'versioned', '{\"column_types\": {\"created\": \"VARCHAR\"}}')");
  MUST(db, "INSERT INTO loose VALUES (1, 'a', 1.5, x'01', '2026-11-15')");
  MUST(db, "INSERT INTO loose VALUES (2, 123, 5, x'02', NULL)"); /* affinity: '123' text, 5.0 real */
  MUST_FAIL(db, "INSERT INTO loose VALUES (3, 'b', 'not a number', NULL, NULL)", "FLOAT column");
  MUST_FAIL(db, "INSERT INTO loose VALUES (4, 'c', 1.0, 'text in blob', NULL)", "BLOB column");
  CHECK(one(db, "SELECT count(*) FROM loose") == 2, "rejected writes left nothing");
  MUST_FAIL(db, "SELECT immu_enable('loose2', 'versioned', '{\"column_types\": {}}')", "no such table");
  MUST(db, "CREATE TABLE s (id INTEGER PRIMARY KEY) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('s', 'versioned', '{\"column_types\": {\"id\": \"INTEGER\"}}')", "only for non-STRICT");
  sqlite3_close(db);

  /* Idempotency and settings changes. */
  db = fresh(dir, "idem");
  MUST(db, "CREATE TABLE a (id INTEGER PRIMARY KEY, v TEXT) STRICT");
  CHECK(one(db, "SELECT immu_enable('a')") == 1, "first enable gives table id 1");
  CHECK(one(db, "SELECT immu_enable('a')") == 1 && one(db, "SELECT immu_enable('A', 'versioned', '{}')") == 1,
        "repeated enable with the same settings is a no-op");
  CHECK(one(db, "SELECT count(*) FROM _immu_tx") == 1, "no-op wrote nothing");
  MUST_FAIL(db, "SELECT immu_enable('a', 'append_only')", "other settings");
  sqlite3_close(db);

  /* Inline backfill of existing rows; append-only refuses changes. */
  db = fresh(dir, "inline");
  MUST(db, "CREATE TABLE o (id INTEGER PRIMARY KEY, v TEXT) STRICT");
  MUST(db, "INSERT INTO o VALUES (3, 'c'), (1, 'a'), (2, 'b')");
  MUST(db, "SELECT immu_enable('o', 'append_only')");
  CHECK(one(db, "SELECT count(*) FROM _immu_tx") == 1 &&
            one(db, "SELECT count(*) FROM _immu_entries WHERE table_id = 1") == 3 &&
            one(db, "SELECT count(*) FROM _immu_entries WHERE table_id IS NULL") == 4,
        "enable + backfill in one transaction: 3 rows, 4 catalog entries");
  MUST(db, "INSERT INTO o VALUES (4, 'd')");
  MUST_FAIL(db, "UPDATE o SET v = 'x' WHERE id = 1", "append-only");
  MUST_FAIL(db, "DELETE FROM o WHERE id = 1", "append-only");
  sqlite3_close(db);

  /* Too many rows for one transaction: precise error, then chunked. */
  db = fresh(dir, "chunked");
  MUST(db, "CREATE TABLE big (id INTEGER PRIMARY KEY, v TEXT) STRICT");
  MUST(db, "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 2500)"
           " INSERT INTO big SELECT i, 'v' || i FROM n");
  MUST_FAIL(db, "SELECT immu_enable('big')", "do not fit in one transaction");
  CHECK(strstr(g_err, "immu_backfill('big')") != 0, "error names the fix: %s", g_err);
  CHECK(one(db, "SELECT count(*) FROM _immu_tables") == 0, "failed enable left nothing");
  MUST(db, "SELECT immu_enable('big', 'versioned', '{\"backfill\": \"chunked\"}')");
  MUST(db, "UPDATE big SET v = 'changed' WHERE id = 2400"); /* recorded by the trigger during the window */
  MUST(db, "DELETE FROM big WHERE id = 2401");              /* BEFORE DELETE reads the row: works before backfill */
  {
    long long total = 0, n, calls = 0;
    while ((n = one(db, "SELECT immu_backfill('big')")) > 0) {
      total += n;
      calls++;
    }
    CHECK(n == 0 && calls >= 3 && total == 2499, "backfill: %lld rows in %lld calls (n=%lld)", total, calls, n);
  }
  CHECK(one(db, "SELECT count(DISTINCT key) FROM _immu_entries WHERE table_id = 1") == 2500,
        "every row (and the deleted one) has an entry");
  CHECK(one(db, "SELECT count(*) FROM _immu_entries e WHERE table_id = 1 AND key = (SELECT key FROM _immu_entries"
                " WHERE table_id = 1 AND instr(value, 'changed') > 0)") == 1,
        "the row changed during the window is not overwritten by backfill");
  MUST_FAIL(db, "SELECT immu_backfill('big')", "nothing pending");
  /* The last call (returning 0) must not leave an empty immudb transaction:
     writes after the backfill keep working (found by the Phase 2 bench). */
  CHECK(one(db, "SELECT count(*) FROM _immu_tx WHERE n_entries = 0") == 0, "no empty immudb transaction");
  MUST(db, "INSERT INTO big VALUES (99999, 'after')");
  MUST(db, "UPDATE big SET v = 'after2' WHERE id = 1");
  MUST_FAIL(db, "UPDATE _immu_tables SET backfill_after = x'00' WHERE table_id = 1", "only allows");
  sqlite3_close(db);

  /* Disable and re-enable; ALTER outside the supported forms rolls back. */
  db = fresh(dir, "lifecycle");
  MUST(db, "CREATE TABLE l (id INTEGER PRIMARY KEY, v TEXT) STRICT");
  MUST(db, "SELECT immu_enable('l')");
  MUST(db, "INSERT INTO l VALUES (1, 'a')");
  MUST_FAIL(db, "SELECT immu_alter('l', 'ALTER TABLE l ADD COLUMN w TEXT NOT NULL DEFAULT ''x''')", "ADD COLUMN must be");
  MUST_FAIL(db, "SELECT immu_alter('l', 'ALTER TABLE l RENAME TO l2')", "only ADD COLUMN");
  CHECK(one(db, "SELECT count(*) FROM pragma_table_info('l')") == 2, "rejected ALTERs rolled back");
  MUST_FAIL(db, "SELECT immu_alter('l', 'ALTER TABLE l ADD COLUMN a TEXT; DROP TABLE l')", "one ALTER TABLE");
  MUST_FAIL(db, "SELECT immu_alter('l', 'ALTER TABLE l DROP COLUMN id')", "");
  MUST(db, "SELECT immu_alter('l', 'ALTER TABLE l ADD COLUMN w TEXT')");
  MUST(db, "INSERT INTO l VALUES (2, 'b', 'w')");
  CHECK(one(db, "SELECT immu_disable('l')") > 0, "disable returns a tx id");
  MUST(db, "INSERT INTO l VALUES (3, 'c', NULL)"); /* no longer recorded */
  CHECK(one(db, "SELECT count(*) FROM _immu_entries WHERE table_id = 1") == 2, "disabled table records nothing");
  MUST_FAIL(db, "SELECT immu_disable('l')", "not a ledgered table");
  CHECK(one(db, "SELECT immu_enable('l')") == 2, "re-enable gets a new table id");
  CHECK(one(db, "SELECT count(*) FROM _immu_entries WHERE table_id = 2") == 3, "re-enable backfills all 3 rows");
  sqlite3_close(db);

  /* A column renamed behind the ledger (not via immu_alter): the next write
     must fail loudly, never record the old name as a string literal (SQLite
     treats an unknown "name" as a literal; found by the inspection agent). */
  db = fresh(dir, "dqs");
  MUST(db, "CREATE TABLE b (id INTEGER PRIMARY KEY, v TEXT) STRICT");
  MUST(db, "SELECT immu_enable('b')");
  MUST(db, "INSERT INTO b VALUES (1, 'a')");
  MUST(db, "ALTER TABLE b RENAME COLUMN v TO w");
  MUST_FAIL(db, "UPDATE b SET w = 'zzz' WHERE id = 1", "no such column");
  CHECK(one(db, "SELECT count(*) FROM _immu_entries WHERE instr(value, 'v') > 0 AND table_id = 1") == 0,
        "no entry with the old column name as a value");
  sqlite3_close(db);

  /* Issue P6-1: when another connection holds the write lock, immu_backfill
     in autocommit fails with SQLITE_BUSY and SQLite's message, not with
     SQLITE_ERROR and "out of memory", and the same call works once the lock
     is gone. Index on, as in the soak run that found it. */
  {
    char path[1024];
    sqlite3 *other, *b;
    sqlite3_stmt *st;
    int rc;
    snprintf(path, sizeof path, "%s/busy.db", dir);
    remove(path);
    if (sqlite3_open(path, &b) != SQLITE_OK || immu_register(b) != SQLITE_OK) exit(2);
    MUST(b, "PRAGMA journal_mode = WAL");
    MUST(b, "PRAGMA synchronous = FULL");
    MUST(b, "SELECT immu_init('t', '{\"index\": true}')");
    MUST(b, "CREATE TABLE big (id INTEGER PRIMARY KEY, v TEXT) STRICT");
    MUST(b, "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 2500)"
            " INSERT INTO big SELECT i, 'v' || i FROM n");
    MUST(b, "SELECT immu_enable('big', 'versioned', '{\"backfill\": \"chunked\"}')");
    if (sqlite3_open(path, &other) != SQLITE_OK || immu_register(other) != SQLITE_OK) exit(2);
    MUST(other, "PRAGMA synchronous = FULL");
    MUST(other, "BEGIN IMMEDIATE");
    sqlite3_busy_timeout(b, 0);
    rc = sqlite3_prepare_v2(b, "SELECT immu_backfill('big')", -1, &st, 0);
    if (rc == SQLITE_OK) rc = sqlite3_step(st);
    CHECK((rc & 0xff) == SQLITE_BUSY, "backfill under another writer's lock: rc %d (%s), want SQLITE_BUSY", rc,
          sqlite3_errmsg(b));
    CHECK(strstr(sqlite3_errmsg(b), "locked") != 0 && strstr(sqlite3_errmsg(b), "out of memory") == 0,
          "message names the lock: %s", sqlite3_errmsg(b));
    sqlite3_finalize(st);
    CHECK(one(b, "SELECT count(*) FROM _immu_tx") == 1, "the failed call left nothing behind");
    MUST(other, "COMMIT");
    sqlite3_close(other);
    CHECK(one(b, "SELECT immu_backfill('big')") > 0, "the same call works once the lock is gone");
    CHECK(one(b, "SELECT count(*) FROM immu_audit WHERE \"check\" <> 'backfill_pending'") == 0, "audit clean");
    sqlite3_close(b);
  }

  /* Every management call is all-or-nothing inside the caller's transaction. */
  db = fresh(dir, "atomic");
  MUST(db, "CREATE TABLE x (id INTEGER PRIMARY KEY) STRICT");
  MUST(db, "BEGIN; INSERT INTO x VALUES (1);");
  MUST_FAIL(db, "SELECT immu_enable('x', 'versioned', '{\"max_len\": {\"id\": 3}}')", "only for TEXT and BLOB");
  MUST(db, "SELECT immu_enable('x')");
  MUST(db, "COMMIT");
  CHECK(one(db, "SELECT count(*) FROM _immu_tx") == 1 && one(db, "SELECT count(*) FROM _immu_tables") == 1,
        "failed call left nothing, the later one committed with the caller");
  sqlite3_close(db);

  printf("test_enable: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
