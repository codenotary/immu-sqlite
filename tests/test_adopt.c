/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Phase 5, extension side (docs/decisions/phase5.md §2, §3, §6, P3-P7):
 * registration without sqlite3_set_clientdata, the SQLite floor, idempotent
 * setup, DIRECTONLY admin and publication functions, synchronous raised at
 * registration, the publication-time structure check, immu_check,
 * immu_version, signing from SQL (immu_state_digest, immu_attach_signature),
 * the SQL verify functions and the 8-column key limit.
 *
 * Built twice: normally, and with -DIMMU_SQLITE_MIN=99000000, where only the
 * "SQLite too old" path runs (registration must fail with a clear message).
 */
#include "immu.h"
#include "immu_verify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks, failures;
static char g_err[4096];

#define CHECK(c, ...)                             \
  do {                                            \
    checks++;                                     \
    if (!(c)) {                                   \
      failures++;                                 \
      printf("FAIL %s:%d: ", __FILE__, __LINE__); \
      printf(__VA_ARGS__);                        \
      printf("\n");                               \
    }                                             \
  } while (0)

static int run(sqlite3 *db, const char *sql) {
  char *e = 0;
  int rc = sqlite3_exec(db, sql, 0, 0, &e);
  snprintf(g_err, sizeof g_err, "%s", e ? e : "");
  sqlite3_free(e);
  return rc;
}

#define MUST(db, sql)                                \
  do {                                               \
    int rc_ = run(db, sql);                          \
    CHECK(rc_ == SQLITE_OK, "%s -> %s", sql, g_err); \
  } while (0)

#define MUST_FAIL(db, sql, needle)                                                                             \
  do {                                                                                                         \
    int rc_ = run(db, sql);                                                                                    \
    CHECK(rc_ != SQLITE_OK && strstr(g_err, needle), "%s should fail with '%s', got '%s'", sql, needle, g_err); \
  } while (0)

static long long one(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st;
  long long v = -999;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
    v = sqlite3_column_int64(st, 0);
  else
    snprintf(g_err, sizeof g_err, "%s", sqlite3_errmsg(db));
  sqlite3_finalize(st);
  return v;
}

/* Column 0 of the first row as text (static buffer), or NULL. */
static const char *text(sqlite3 *db, const char *sql) {
  static char out[8192];
  sqlite3_stmt *st;
  const char *r = 0;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW &&
      sqlite3_column_type(st, 0) != SQLITE_NULL) {
    snprintf(out, sizeof out, "%s", (const char *)sqlite3_column_text(st, 0));
    r = out;
  } else {
    snprintf(g_err, sizeof g_err, "%s", sqlite3_errmsg(db));
  }
  sqlite3_finalize(st);
  return r;
}

static sqlite3 *open_plain(const char *dir, const char *name) {
  char path[1024];
  sqlite3 *db;
  snprintf(path, sizeof path, "%s/%s.db", dir, name);
  remove(path);
  if (sqlite3_open(path, &db) != SQLITE_OK) exit(2);
  return db;
}

static sqlite3 *reopen(const char *dir, const char *name) {
  char path[1024];
  sqlite3 *db;
  snprintf(path, sizeof path, "%s/%s.db", dir, name);
  if (sqlite3_open(path, &db) != SQLITE_OK || immu_register(db) != SQLITE_OK) exit(2);
  return db;
}

static void close_db(sqlite3 *db) {
  int rc = sqlite3_close(db);
  CHECK(rc == SQLITE_OK, "sqlite3_close returned %d", rc);
  if (rc != SQLITE_OK) sqlite3_close_v2(db);
}

#if IMMU_SQLITE_MIN_TEST
/* ---- built with -DIMMU_SQLITE_MIN above this SQLite: registration fails ---- */
int main(int argc, char **argv) {
  sqlite3 *db;
  char *err = 0;
  int rc;
  (void)one;
  (void)text;
  (void)reopen;
  if (argc != 2) return 2;
  db = open_plain(argv[1], "old");
  rc = immu_register(db);
  CHECK(rc == SQLITE_ERROR, "immu_register on a too-old SQLite returns SQLITE_ERROR, got %d", rc);
  rc = sqlite3_immu_init(db, &err, 0);
  CHECK(rc == SQLITE_ERROR && err && strstr(err, "immu: needs SQLite 99.0.0 or later") &&
            strstr(err, sqlite3_libversion()),
        "loadable entry point names the floor and the running version, got '%s'", err ? err : "(null)");
  sqlite3_free(err);
  MUST_FAIL(db, "SELECT immu_init('x')", "no such function: immu_init");
  CHECK(immu_set_signer(db, 0, 0) == SQLITE_MISUSE, "nothing registered: the C API reports misuse");
  close_db(db);
  printf("test_adopt (SQLite floor %d): %d checks, %d failures\n", IMMU_SQLITE_MIN_TEST, checks, failures);
  return failures ? 1 : 0;
}
#else

/* A deterministic test signer (micro-ecc through the verifier's helpers). */
static uint8_t g_priv[32], g_pub[65];
static int g_sign_calls;
static int test_signer(void *ctx, const uint8_t digest[32], uint8_t *sig, size_t *sig_len, uint8_t pub[65]) {
  (void)ctx;
  g_sign_calls++;
  *sig_len = immu_ecdsa_sign(g_priv, digest, sig);
  memcpy(pub, g_pub, 65);
  return *sig_len ? 0 : 1;
}

static sqlite3 *fresh(const char *dir, const char *name) {
  sqlite3 *db = open_plain(dir, name);
  if (immu_register(db) != SQLITE_OK) exit(2);
  MUST(db, "SELECT immu_init('adopt')");
  MUST(db, "CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT NOT NULL, total REAL) STRICT");
  MUST(db, "SELECT immu_enable('orders')");
  MUST(db, "INSERT INTO orders VALUES (1, 'acme', 120.0)");
  return db;
}

static void registration(const char *dir) {
  sqlite3 *db = open_plain(dir, "register");
  long long n;
  CHECK(immu_set_signer(db, test_signer, 0) == SQLITE_MISUSE, "immu_set_signer before immu_register: misuse");
  /* P6: synchronous raised to FULL; EXTRA stays. */
  MUST(db, "PRAGMA synchronous = OFF");
  CHECK(immu_register(db) == SQLITE_OK, "immu_register");
  CHECK(one(db, "PRAGMA synchronous") == 2, "immu_register raised synchronous OFF to FULL");
  CHECK(one(db, "PRAGMA recursive_triggers") == 1, "immu_register turned on recursive_triggers");
  /* P3: registering twice keeps the state (the signer stays set). */
  CHECK(immu_set_signer(db, test_signer, 0) == SQLITE_OK, "immu_set_signer after immu_register");
  CHECK(immu_register(db) == SQLITE_OK, "immu_register again");
  CHECK(sqlite3_immu_init(db, 0, 0) == SQLITE_OK, "the loadable entry point on a registered connection");
  MUST(db, "SELECT immu_init('reg'); CREATE TABLE t (id INTEGER PRIMARY KEY) STRICT; SELECT immu_enable('t');"
           " INSERT INTO t VALUES (1)");
  g_sign_calls = 0;
  n = one(db, "SELECT length(immu_state())");
  CHECK(n > 60 && g_sign_calls == 1, "state signed by the signer set before the second registration (len %lld, %d calls)",
        n, g_sign_calls);
  /* The internal probe does nothing from SQL (no pointer can be made there)
     and cannot be used in a trigger. */
  CHECK(one(db, "SELECT immu__conn(1) IS NULL") == 1, "immu__conn from SQL returns NULL");
  MUST(db, "CREATE TABLE probe (x); CREATE TRIGGER probe_ai AFTER INSERT ON probe BEGIN SELECT immu__conn(1); END;");
  MUST_FAIL(db, "INSERT INTO probe VALUES (1)", "unsafe use of immu__conn()");
  close_db(db);

  db = open_plain(dir, "extra");
  MUST(db, "PRAGMA synchronous = EXTRA");
  CHECK(immu_register(db) == SQLITE_OK, "immu_register");
  CHECK(one(db, "PRAGMA synchronous") == 3, "EXTRA is left as it is");
  /* An explicit FULL survives a switch to WAL (Apple's SQLite would drop an
     unset value to NORMAL there; phase5.md E8). */
  close_db(db);
  db = open_plain(dir, "wal");
  CHECK(immu_register(db) == SQLITE_OK, "immu_register");
  MUST(db, "PRAGMA journal_mode = WAL");
  CHECK(one(db, "PRAGMA synchronous") == 2, "FULL after switching to WAL");
  close_db(db);

  /* Registration reads no schema it cannot do without: a file locked by a
     writer (rollback journal, no busy handler) still registers, and so does
     a connection inside a transaction. synchronous is then left as it is. */
  {
    sqlite3 *w = fresh(dir, "locked"), *r;
    char path[1024];
    snprintf(path, sizeof path, "%s/locked.db", dir);
    MUST(w, "BEGIN EXCLUSIVE; INSERT INTO orders VALUES (2, 'w', 1.0)");
    if (sqlite3_open(path, &r) != SQLITE_OK) exit(2);
    CHECK(immu_register(r) == SQLITE_OK, "immu_register while another connection holds the file locked");
    MUST(w, "COMMIT");
    close_db(w);
    MUST(r, "INSERT INTO orders VALUES (3, 'r', 1.0)");
    CHECK(immu_register(r) == SQLITE_OK && immu_set_signer(r, 0, 0) == SQLITE_OK, "registered once (state found)");
    CHECK(one(r, "SELECT count(*) FROM immu_audit") == 0, "audit clean");
    close_db(r);
    if (sqlite3_open(path, &r) != SQLITE_OK) exit(2);
    MUST(r, "PRAGMA synchronous = NORMAL; BEGIN");
    CHECK(immu_register(r) == SQLITE_OK, "immu_register inside a transaction");
    CHECK(one(r, "PRAGMA synchronous") == 1, "synchronous unchanged inside the transaction");
    MUST_FAIL(r, "INSERT INTO orders VALUES (4, 'x', 1.0)", "run PRAGMA synchronous = FULL");
    MUST(r, "ROLLBACK");
    close_db(r);
  }
}

static void setup_idempotent(const char *dir) {
  sqlite3 *db = open_plain(dir, "idem");
  if (immu_register(db) != SQLITE_OK) exit(2);
  MUST(db, "CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT NOT NULL, total REAL) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('orders')", "run SELECT immu_init('<name>') first");
  MUST_FAIL(db, "SELECT immu_state()", "immu_init");
  CHECK(one(db, "SELECT immu_init('appdb')") == 1, "first immu_init returns 1");
  CHECK(one(db, "SELECT immu_init('appdb')") == 0, "second immu_init returns 0");
  MUST_FAIL(db, "SELECT immu_init('other')", "already initialised as 'appdb'");
  MUST_FAIL(db, "SELECT immu_init('appdb', '{\"index\": true}')", "SELECT immu_index_enable()");
  CHECK(one(db, "SELECT immu_init('appdb', '{\"index\": false}')") == 0, "matching index option: no-op");
  CHECK(one(db, "SELECT count(*) FROM _immu_tx") == 0, "repeated immu_init wrote nothing");
  CHECK(one(db, "SELECT immu_enable('orders')") == 1, "immu_enable returns the table id");
  CHECK(one(db, "SELECT count(*) FROM _immu_tx") == 1, "enable wrote one transaction");
  CHECK(one(db, "SELECT immu_enable('orders')") == 1, "again: the same id");
  CHECK(one(db, "SELECT immu_enable('orders', 'versioned')") == 1, "same mode spelled out: the same id");
  CHECK(one(db, "SELECT count(*) FROM _immu_tx") == 1, "repeated immu_enable wrote nothing");
  MUST_FAIL(db, "SELECT immu_enable('orders', 'append_only')", "already enabled with other settings");
  /* Setup code that runs at every start, as a whole, twice. */
  MUST(db, "SELECT immu_init('appdb'); SELECT immu_enable('orders'); INSERT INTO orders VALUES (1, 'a', 1.0)");
  close_db(db);
  db = reopen(dir, "idem");
  MUST(db, "SELECT immu_init('appdb'); SELECT immu_enable('orders'); INSERT INTO orders VALUES (2, 'b', 2.0)");
  CHECK(one(db, "SELECT count(*) FROM _immu_tx") == 3, "enable + two inserts = 3 transactions");
  CHECK(one(db, "SELECT count(*) FROM immu_audit") == 0, "audit clean");
  close_db(db);
}

static void directonly(const char *dir) {
  sqlite3 *db = fresh(dir, "directonly");
  static const char *const fns[] = {
      "immu_init('x')", "immu_enable('orders')", "immu_alter('orders', 'x')", "immu_disable('orders')",
      "immu_backfill('orders')", "immu_index_enable()", "immu_pin_signer(x'00')", "immu_record_state(1, x'00', NULL, NULL)",
      "immu_freeze('x')", "immu_unfreeze(1, x'00')", "immu_state()", "immu_verifiable_tx(1, 0)",
      "immu_verifiable_sql_get('orders', 1, 0)", "immu_latest_claim('orders', 1)",
      "immu_verifiable_latest('orders', 1, 0)", "immu_export_tx(1)", "immu_head()", "immu_tx_alh(1)",
      "immu_attach_signature(x'00', x'00', x'00')", 0};
  int i;
  char sql[512], name[64];
  MUST(db, "CREATE TABLE side (x)");
  for (i = 0; fns[i]; i++) {
    size_t n = strcspn(fns[i], "(");
    snprintf(name, sizeof name, "unsafe use of %.*s()", (int)n, fns[i]);
    /* from a trigger */
    snprintf(sql, sizeof sql, "CREATE TRIGGER side_ai AFTER INSERT ON side BEGIN SELECT %s; END;", fns[i]);
    MUST(db, sql);
    MUST_FAIL(db, "INSERT INTO side VALUES (1)", name);
    MUST(db, "DROP TRIGGER side_ai");
    /* from a view */
    snprintf(sql, sizeof sql, "CREATE VIEW v AS SELECT %s AS r", fns[i]);
    MUST(db, sql);
    MUST_FAIL(db, "SELECT * FROM v", name);
    MUST(db, "DROP VIEW v");
  }
  /* immu_check is a DIRECTONLY table-valued function too. */
  MUST(db, "CREATE VIEW v AS SELECT * FROM immu_check");
  MUST_FAIL(db, "SELECT * FROM v", "unsafe use of virtual table \"immu_check\"");
  MUST(db, "DROP VIEW v");
  /* immu_record is INNOCUOUS: ledgered writes work with trusted_schema = OFF. */
  MUST(db, "PRAGMA trusted_schema = OFF");
  MUST(db, "INSERT INTO orders VALUES (2, 'globex', 7.5); UPDATE orders SET total = 8 WHERE id = 2;"
           " DELETE FROM orders WHERE id = 2");
  CHECK(one(db, "SELECT count(*) FROM immu_audit") == 0, "audit clean after writes with trusted_schema OFF");
  /* The pure functions may be used in views. */
  MUST(db, "CREATE VIEW pure AS SELECT immu_version() AS v");
  CHECK(text(db, "SELECT v FROM pure") != 0, "immu_version() through a view");
  close_db(db);
}

/* P5: publication refuses a broken structure, and says what to do. */
static void structure(const char *dir) {
  sqlite3 *db = fresh(dir, "struct_trigger");
  CHECK(one(db, "SELECT length(immu_state()) > 0") == 1, "intact: publication works");
  MUST(db, "DROP TRIGGER _immu_au_orders");
  MUST_FAIL(db, "SELECT immu_state()", "trigger _immu_au_orders of ledgered table orders is missing");
  MUST_FAIL(db, "SELECT immu_verifiable_tx(1, 0)", "SELECT immu_disable('orders'); SELECT immu_enable('orders', 'versioned')");
  MUST_FAIL(db, "SELECT immu_export_tx(1)", "publication refused");
  CHECK(one(db, "SELECT count(*) FROM immu_check WHERE \"check\" = 'missing_trigger' AND table_name = 'orders'") == 1,
        "immu_check lists the missing trigger");
  /* immu_head still answers (operator recovery). */
  CHECK(one(db, "SELECT length(immu_head()) > 0") == 1, "immu_head works with a broken structure");
  /* The fix in the message works. */
  MUST(db, "SELECT immu_disable('orders'); SELECT immu_enable('orders', 'versioned')");
  CHECK(one(db, "SELECT length(immu_state()) > 0") == 1, "after re-enabling: publication works");
  CHECK(one(db, "SELECT count(*) FROM immu_check") == 0, "immu_check is empty again");
  close_db(db);

  /* ALTER TABLE behind immu_alter: drift. */
  db = fresh(dir, "struct_drift");
  CHECK(one(db, "SELECT length(immu_state()) > 0") == 1, "intact");
  MUST(db, "ALTER TABLE orders ADD COLUMN note TEXT");
  MUST_FAIL(db, "SELECT immu_state()",
            "orders has the columns (id, customer, total, note), the ledger records (id, customer, total)");
  MUST_FAIL(db, "SELECT immu_state()", "SELECT immu_alter('orders', 'ALTER TABLE orders ...')");
  MUST(db, "ALTER TABLE orders DROP COLUMN note");
  CHECK(one(db, "SELECT length(immu_state()) > 0") == 1, "undone: publication works");
  MUST(db, "SELECT immu_alter('orders', 'ALTER TABLE orders ADD COLUMN note TEXT')");
  CHECK(one(db, "SELECT length(immu_state()) > 0") == 1, "through immu_alter: publication works");
  MUST(db, "ALTER TABLE orders RENAME COLUMN customer TO client");
  MUST_FAIL(db, "SELECT immu_state()", "the ledger records (id, customer, total, note)");
  MUST(db, "ALTER TABLE orders RENAME COLUMN client TO customer");
  close_db(db);

  /* A migration tool that recreates the table (Alembic batch mode). */
  db = fresh(dir, "struct_recreate");
  MUST(db, "CREATE TABLE orders_new (id INTEGER PRIMARY KEY, customer TEXT NOT NULL, total REAL) STRICT;"
           " INSERT INTO orders_new SELECT * FROM orders; DROP TABLE orders; ALTER TABLE orders_new RENAME TO orders;");
  MUST(db, "INSERT INTO orders VALUES (5, 'unrecorded', 1.0)"); /* not in the ledger: no trigger */
  MUST_FAIL(db, "SELECT immu_state()", "trigger _immu_ai_orders of ledgered table orders is missing");
  CHECK(one(db, "SELECT count(*) FROM immu_check WHERE \"check\" = 'missing_trigger'") == 3, "all three triggers listed");
  close_db(db);

  /* DROP TABLE: the table itself is missing. */
  db = fresh(dir, "struct_drop");
  MUST(db, "DROP TABLE orders");
  MUST_FAIL(db, "SELECT immu_state()", "ledgered table orders does not exist");
  MUST_FAIL(db, "SELECT immu_state()", "SELECT immu_disable('orders')");
  MUST(db, "SELECT immu_disable('orders')");
  CHECK(one(db, "SELECT length(immu_state()) > 0") == 1, "after immu_disable: publication works");
  close_db(db);

  /* Another connection breaks the structure: this connection notices (the
     cache is keyed by the schema cookie). */
  db = fresh(dir, "struct_other");
  CHECK(one(db, "SELECT length(immu_state()) > 0") == 1, "intact");
  {
    sqlite3 *other = reopen(dir, "struct_other");
    MUST(other, "DROP TRIGGER _immu_bd_orders");
    close_db(other);
  }
  MUST_FAIL(db, "SELECT immu_state()", "_immu_bd_orders");
  close_db(db);
}

/* immu_check: problems with fixes; empty when ready. */
static void check_tvf(const char *dir) {
  sqlite3 *db = open_plain(dir, "check");
  if (immu_register(db) != SQLITE_OK) exit(2);
  CHECK(one(db, "SELECT count(*) FROM immu_check WHERE \"check\" = 'not_initialized' AND fix LIKE '%immu_init%'") == 1,
        "uninitialised file reported with the fix");
  MUST(db, "SELECT immu_init('chk'); CREATE TABLE orders (id INTEGER PRIMARY KEY, v TEXT) STRICT;"
           " SELECT immu_enable('orders'); INSERT INTO orders VALUES (1, 'a')");
  CHECK(one(db, "SELECT count(*) FROM immu_check") == 0, "ready: no rows (%s)", g_err);
  MUST(db, "PRAGMA synchronous = NORMAL; PRAGMA recursive_triggers = OFF");
  CHECK(one(db, "SELECT count(*) FROM immu_check WHERE \"check\" = 'synchronous' AND status = 'error'"
                " AND fix = 'PRAGMA synchronous = FULL'") == 1,
        "synchronous too low");
  CHECK(one(db, "SELECT count(*) FROM immu_check WHERE \"check\" = 'recursive_triggers' AND status = 'error'"
                " AND fix = 'PRAGMA recursive_triggers = ON'") == 1,
        "recursive_triggers off");
  MUST(db, "PRAGMA synchronous = FULL; PRAGMA recursive_triggers = ON");
  /* Backfill pending. */
  MUST(db, "CREATE TABLE big (id INTEGER PRIMARY KEY) STRICT; INSERT INTO big VALUES (1), (2), (3);"
           " SELECT immu_enable('big', 'versioned', '{\"backfill\":\"chunked\"}')");
  CHECK(one(db, "SELECT count(*) FROM immu_check WHERE \"check\" = 'backfill_pending' AND table_name = 'big'"
                " AND status = 'warn' AND fix LIKE '%immu_backfill(''big'')%'") == 1,
        "backfill pending");
  while (one(db, "SELECT immu_backfill('big')") > 0) {
  }
  CHECK(one(db, "SELECT count(*) FROM immu_check") == 0, "backfill done: no rows");
  /* Host trigger at risk under recursive_triggers. */
  MUST(db, "CREATE TABLE notes (id INTEGER PRIMARY KEY, body TEXT, updated_at INTEGER);"
           " CREATE TRIGGER notes_touch AFTER UPDATE ON notes BEGIN"
           " UPDATE notes SET updated_at = 1 WHERE id = NEW.id; END;");
  CHECK(one(db, "SELECT count(*) FROM immu_check WHERE \"check\" = 'host_trigger' AND table_name = 'notes'"
                " AND status = 'warn' AND fix LIKE '%UPDATE OF%'") == 1,
        "host trigger that updates its own table");
  MUST(db, "DROP TRIGGER notes_touch; CREATE TRIGGER notes_touch AFTER UPDATE OF body ON notes BEGIN"
           " UPDATE notes SET updated_at = 1 WHERE id = NEW.id; END;");
  CHECK(one(db, "SELECT count(*) FROM immu_check") == 0, "UPDATE OF guard: no rows");
  /* Pinned key and no signer on this connection. */
  {
    sqlite3_stmt *st;
    sqlite3_prepare_v2(db, "SELECT immu_pin_signer(?1)", -1, &st, 0);
    sqlite3_bind_blob(st, 1, g_pub, 65, SQLITE_STATIC);
    CHECK(sqlite3_step(st) == SQLITE_ROW, "pin");
    sqlite3_finalize(st);
  }
  CHECK(one(db, "SELECT count(*) FROM immu_check WHERE \"check\" = 'signer' AND status = 'warn'") == 1,
        "pinned key without a signer");
  CHECK(immu_set_signer(db, test_signer, 0) == SQLITE_OK, "set signer");
  CHECK(one(db, "SELECT count(*) FROM immu_check") == 0, "signer set: no rows");
  /* Frozen. */
  MUST(db, "SELECT immu_freeze('test')");
  CHECK(one(db, "SELECT count(*) FROM immu_check WHERE \"check\" = 'frozen' AND detail LIKE '%test%'"
                " AND fix LIKE '%immu_unfreeze%'") == 1,
        "frozen");
  close_db(db);
}

/* Run sql with one blob bound to ?1 (and optionally ?2, ?3); column 0 of the
   first row copied into out (blob or text). Returns the column type or -1. */
static int q_blob(sqlite3 *db, const char *sql, const void *a, int an, const void *b, int bn, const void *c, int cn,
                  uint8_t *out, int *on) {
  sqlite3_stmt *st;
  int t = -1;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) != SQLITE_OK) {
    snprintf(g_err, sizeof g_err, "%s", sqlite3_errmsg(db));
    return -1;
  }
  if (a) sqlite3_bind_blob(st, 1, a, an, SQLITE_STATIC);
  if (b) sqlite3_bind_blob(st, 2, b, bn, SQLITE_STATIC);
  if (c) sqlite3_bind_blob(st, 3, c, cn, SQLITE_STATIC);
  if (sqlite3_step(st) == SQLITE_ROW) {
    t = sqlite3_column_type(st, 0);
    *on = sqlite3_column_bytes(st, 0);
    if (*on > 4096) *on = 4096;
    if (out && *on) memcpy(out, t == SQLITE_TEXT ? sqlite3_column_text(st, 0) : sqlite3_column_blob(st, 0), (size_t)*on);
    g_err[0] = 0;
  } else {
    snprintf(g_err, sizeof g_err, "%s", sqlite3_errmsg(db));
  }
  sqlite3_finalize(st);
  return t;
}

static void hex(const uint8_t *p, size_t n, char *out) {
  size_t i;
  for (i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", p[i]);
  out[2 * n] = 0;
}

/* P4: the host signs with its own library; the extension only checks. */
static void signing(const char *dir) {
  sqlite3 *db = fresh(dir, "signing");
  uint8_t st[4096], dg[64], sig[IMMU_P256_SIG_MAX], signed_st[4096], d2[32], other_priv[32], other_pub[65];
  int stn = 0, dgn = 0, sn = 0, sigl, t;
  /* No key pinned: the unsigned state, its digest, signed outside. */
  t = q_blob(db, "SELECT immu_state('unsigned')", 0, 0, 0, 0, 0, 0, st, &stn);
  CHECK(t == SQLITE_BLOB && stn > 40, "immu_state('unsigned') (%s)", g_err);
  t = q_blob(db, "SELECT immu_state_digest(?1)", st, stn, 0, 0, 0, 0, dg, &dgn);
  CHECK(t == SQLITE_BLOB && dgn == 32, "immu_state_digest is 32 bytes (%s)", g_err);
  {
    /* The same digest as the C helper over (db, tx, alh). */
    uint8_t alh[32];
    int an = 0;
    long long tx = one(db, "SELECT max(tx_id) FROM _immu_tx");
    char sql[96];
    snprintf(sql, sizeof sql, "SELECT immu_tx_alh(%lld)", tx);
    q_blob(db, sql, 0, 0, 0, 0, 0, 0, alh, &an);
    immu_state_digest("adopt", 5, (uint64_t)tx, alh, d2);
    CHECK(an == 32 && memcmp(d2, dg, 32) == 0, "SQL digest equals immu_state_digest(db, tx, alh)");
  }
  sigl = (int)immu_ecdsa_sign(g_priv, dg, sig);
  t = q_blob(db, "SELECT immu_attach_signature(?1, ?2, ?3)", st, stn, sig, sigl, g_pub, 65, signed_st, &sn);
  CHECK(t == SQLITE_BLOB && sn == stn + 1 + (2 + 65 + 2 + sigl > 127 ? 2 : 1) + 2 + 65 + 2 + sigl && memcmp(signed_st, st, (size_t)stn) == 0 &&
            signed_st[stn] == 0x22,
        "attach: the state followed by field 4 {publicKey, signature} (%s; t %d sn %d stn %d sigl %d b %02x)", g_err, t, sn, stn, sigl, signed_st[stn]);
  t = q_blob(db, "SELECT immu_attach_signature(?1, ?2, ?3)", signed_st, sn, sig, sigl, g_pub, 65, 0, &sn);
  CHECK(t < 0 && strstr(g_err, "already signed"), "a signed state is refused: %s", g_err);
  {
    /* 'payload': the bytes before hashing; sha256 of them is the digest. */
    uint8_t pl[512], h[32], rs[64];
    int pln = 0, k, o = 2, rn;
    t = q_blob(db, "SELECT immu_state_digest(?1, 'payload')", st, stn, 0, 0, 0, 0, pl, &pln);
    immu_sha256(pl, (size_t)pln, h);
    CHECK(t == SQLITE_BLOB && pln == 4 + 5 + 8 + 32 && memcmp(h, dg, 32) == 0, "sha256(payload) = digest (%s)", g_err);
    /* A raw r || s signature (WebCrypto, .NET) is accepted too. */
    memset(rs, 0, sizeof rs);
    for (k = 0; k < 2; k++) {
      int len = sig[o + 1];
      const uint8_t *v = sig + o + 2;
      if (len == 33) v++, len--;
      memcpy(rs + 32 * k + (32 - len), v, (size_t)len);
      o += 2 + sig[o + 1];
    }
    t = q_blob(db, "SELECT immu_attach_signature(?1, ?2, ?3)", st, stn, rs, 64, g_pub, 65, 0, &rn);
    CHECK(t == SQLITE_BLOB && rn == sn, "raw r || s accepted, same message size (%s)", g_err);
    rs[63] ^= 1;
    t = q_blob(db, "SELECT immu_attach_signature(?1, ?2, ?3)", st, stn, rs, 64, g_pub, 65, 0, &rn);
    CHECK(t < 0 && strstr(g_err, "does not verify"), "a wrong raw signature: %s", g_err);
  }
  /* A wrong signature: one bit flipped. */
  sig[sigl - 1] ^= 1;
  t = q_blob(db, "SELECT immu_attach_signature(?1, ?2, ?3)", st, stn, sig, sigl, g_pub, 65, 0, &sn);
  CHECK(t < 0 && strstr(g_err, "does not verify"), "a wrong signature is refused: %s", g_err);
  sig[sigl - 1] ^= 1;
  /* The right signature under another public key. */
  immu_ecdsa_make_key(other_priv, other_pub);
  t = q_blob(db, "SELECT immu_attach_signature(?1, ?2, ?3)", st, stn, sig, sigl, other_pub, 65, 0, &sn);
  CHECK(t < 0 && strstr(g_err, "does not verify"), "signature checked under the given key: %s", g_err);
  /* A state that is not this file's: Alh changed (and re-signed). */
  {
    uint8_t forged[4096], fd[32], fsig[IMMU_P256_SIG_MAX];
    int fdn = 0, fsl;
    memcpy(forged, st, (size_t)stn);
    forged[stn - 1] ^= 1; /* last byte of txHash */
    q_blob(db, "SELECT immu_state_digest(?1)", forged, stn, 0, 0, 0, 0, fd, &fdn);
    fsl = (int)immu_ecdsa_sign(g_priv, fd, fsig);
    t = q_blob(db, "SELECT immu_attach_signature(?1, ?2, ?3)", forged, stn, fsig, fsl, g_pub, 65, 0, &sn);
    CHECK(t < 0 && strstr(g_err, "not a state of this file"), "a forged state is refused: %s", g_err);
  }
  t = q_blob(db, "SELECT immu_state_digest(?1)", "\x01\x02", 2, 0, 0, 0, 0, 0, &sn);
  CHECK(t < 0 && strstr(g_err, "needs an ImmutableState"), "digest of garbage: %s", g_err);
  /* Publication rules apply: not inside a write transaction. */
  MUST(db, "BEGIN IMMEDIATE");
  t = q_blob(db, "SELECT immu_attach_signature(?1, ?2, ?3)", st, stn, sig, sigl, g_pub, 65, 0, &sn);
  CHECK(t < 0 && strstr(g_err, "inside a write transaction"), "attach inside a write transaction: %s", g_err);
  MUST(db, "ROLLBACK");

  /* Pinned key: immu_state() needs a signature; the SQL path provides it. */
  t = q_blob(db, "SELECT immu_pin_signer(?1)", g_pub, 65, 0, 0, 0, 0, 0, &sn);
  CHECK(t == SQLITE_INTEGER, "pin (%s)", g_err);
  MUST_FAIL(db, "SELECT immu_state()", "immu_attach_signature");
  t = q_blob(db, "SELECT immu_state('unsigned')", 0, 0, 0, 0, 0, 0, st, &stn);
  CHECK(t == SQLITE_BLOB, "immu_state('unsigned') with a pinned key (%s)", g_err);
  q_blob(db, "SELECT immu_state_digest(?1)", st, stn, 0, 0, 0, 0, dg, &dgn);
  sigl = (int)immu_ecdsa_sign(g_priv, dg, sig);
  t = q_blob(db, "SELECT immu_attach_signature(?1, ?2, ?3)", st, stn, sig, sigl, g_pub, 65, signed_st, &sn);
  CHECK(t == SQLITE_BLOB, "attach under the pinned key (%s)", g_err);
  sigl = (int)immu_ecdsa_sign(other_priv, dg, sig);
  t = q_blob(db, "SELECT immu_attach_signature(?1, ?2, ?3)", st, stn, sig, sigl, other_pub, 65, 0, &sn);
  CHECK(t < 0 && strstr(g_err, "not the pinned signer key"), "another key than the pinned one: %s", g_err);
  MUST_FAIL(db, "SELECT immu_state('signed')", "the only argument is 'unsigned'");
  close_db(db);
}

/* The SQL verify functions: a wrapper verifies without C. */
static void sql_verify(const char *dir) {
  sqlite3 *db = fresh(dir, "verify");
  const char *ex_ok = "json_object('db', 'adopt', 'table_id', 1,"
                      " 'key', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 1)),"
                      " 'row', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 1),"
                      "   json_object('col_id', 2, 'type', 'VARCHAR', 'value', 'acme'),"
                      "   json_object('col_id', 3, 'type', 'FLOAT', 'value', 130.0)))";
  char sql[4096];
  uint8_t s1[512], s2[512];
  int n1 = 0, n2 = 0, t;
  MUST(db, "UPDATE orders SET total = 130.0 WHERE id = 1");
  /* Trust on first use: the entry verifies and gives a state. */
  snprintf(sql, sizeof sql, "SELECT immu_verify_sql_entry(immu_verifiable_sql_get('orders', 1, 0), %s, NULL)", ex_ok);
  t = q_blob(db, sql, 0, 0, 0, 0, 0, 0, s1, &n1);
  CHECK(t == SQLITE_BLOB && n1 > 40, "row verified, new state (%s)", g_err);
  CHECK(one(db, "SELECT immu_verify_error()") == 0 && !strcmp(text(db, "SELECT immu_verify_error()"), "ok"),
        "immu_verify_error() = ok after success");
  /* A wrong expectation (value) gives NULL and a reason. */
  snprintf(sql, sizeof sql,
           "SELECT immu_verify_sql_entry(immu_verifiable_sql_get('orders', 1, 0), json_set(%s, '$.row[2].value', 999.0),"
           " NULL) IS NULL",
           ex_ok);
  CHECK(one(db, sql) == 1, "wrong value: NULL (%s)", g_err);
  CHECK(strcmp(text(db, "SELECT immu_verify_error()"), "ok") != 0, "a reason after failure: %s",
        text(db, "SELECT immu_verify_error()"));
  /* Another table id, another key: NULL. */
  snprintf(sql, sizeof sql,
           "SELECT immu_verify_sql_entry(immu_verifiable_sql_get('orders', 1, 0), json_set(%s, '$.table_id', 2), NULL)"
           " IS NULL",
           ex_ok);
  CHECK(one(db, sql) == 1, "wrong table id: NULL");
  /* Chaining: a later proof from the first state (consistency checked). */
  MUST(db, "INSERT INTO orders VALUES (2, 'globex', 7.5); DELETE FROM orders WHERE id = 2");
  snprintf(sql, sizeof sql,
           "SELECT immu_verify_sql_entry(immu_verifiable_sql_get('orders', 1, %lld), %s, ?1)",
           (long long)(one(db, "SELECT max(tx_id) FROM _immu_tx") - 2), ex_ok);
  t = q_blob(db, sql, s1, n1, 0, 0, 0, 0, s2, &n2);
  CHECK(t == SQLITE_BLOB && n2 > 40, "verified from the trusted state (%s)", g_err);
  {
    /* A trusted state with a different Alh: the consistency proof fails. */
    uint8_t bad[512];
    memcpy(bad, s1, (size_t)n1);
    bad[n1 - 1] ^= 1;
    t = q_blob(db, sql, bad, n1, 0, 0, 0, 0, s2, &n2);
    CHECK(t == SQLITE_NULL, "a wrong trusted Alh: NULL (type %d, %s)", t, g_err);
  }
  /* The deleted row: its last value with deleted = true. */
  t = q_blob(db,
             "SELECT immu_verify_sql_entry(immu_verifiable_sql_get('orders', 2, 0), json_object('db', 'adopt',"
             " 'table_id', 1, 'key', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 2)),"
             " 'row', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 2),"
             "   json_object('col_id', 2, 'type', 'VARCHAR', 'value', 'globex'),"
             "   json_object('col_id', 3, 'type', 'FLOAT', 'value', 7.5)), 'deleted', json('true')), NULL)",
             0, 0, 0, 0, 0, 0, s2, &n2);
  CHECK(t == SQLITE_BLOB, "deletion verified (%s)", g_err);
  /* Whole transaction. */
  t = q_blob(db, "SELECT immu_verify_tx(immu_verifiable_tx(2, 0), '{\"db\": \"adopt\", \"tx\": 2}', NULL)", 0, 0, 0, 0,
             0, 0, s2, &n2);
  CHECK(t == SQLITE_BLOB, "transaction verified (%s)", g_err);
  CHECK(one(db, "SELECT immu_verify_tx(immu_verifiable_tx(2, 0), '{\"db\": \"adopt\", \"tx\": 3}', NULL) IS NULL") == 1,
        "another tx id: NULL");
  /* Malformed expectations are errors, not NULL. */
  MUST_FAIL(db, "SELECT immu_verify_tx(x'00', '{\"db\": \"adopt\"}', NULL)", "\"tx\" (the transaction to verify) is required");
  MUST_FAIL(db, "SELECT immu_verify_tx(x'00', '{\"db\": \"adopt\", \"tx\": 1, \"colour\": 1}', NULL)", "unknown key \"colour\"");
  MUST_FAIL(db, "SELECT immu_verify_sql_entry(x'00', '{\"db\": \"adopt\", \"table_id\": 1, \"key\": [{\"col_id\": 1,"
                " \"type\": \"VARCHAR\", \"value\": \"a\"}]}', NULL)",
            "needs \"max_len\"");
  MUST_FAIL(db, "SELECT immu_verify_tx(x'00', '{\"db\": \"adopt\", \"tx\": 1}', x'0102')", "trusted state must be");
  /* Signed deployment: the public key is part of the expectation. */
  {
    char pk[140], ex[1024];
    hex(g_pub, 65, pk);
    CHECK(immu_set_signer(db, test_signer, 0) == SQLITE_OK, "signer");
    snprintf(ex, sizeof ex, "SELECT immu_verify_tx(immu_verifiable_tx(2, 0), '{\"db\": \"adopt\", \"tx\": 2,"
                            " \"public_key\": \"%s\"}', NULL) IS NOT NULL",
             pk);
    CHECK(one(db, ex) == 1, "signed proof with the right key");
    CHECK(one(db, "SELECT immu_verify_tx(immu_verifiable_tx(2, 0), '{\"db\": \"adopt\", \"tx\": 2}', NULL) IS NULL") == 1,
          "signed proof, no key expected: NULL");
    /* The connection's verification cache (built on the key's second use,
       then table and memo): same answers on every call, a changed signature
       still fails, another key still fails. */
    {
      uint8_t vtx[4096], other_priv[32], other_pub[65];
      char opk[140], ex2[1024], vsql[512];
      int vn = 0, k, ok = 1;
      for (k = 0; k < 5; k++) ok &= one(db, ex) == 1;
      CHECK(ok, "signed proof verifies on every call (cache built and used)");
      t = q_blob(db, "SELECT immu_verifiable_tx(2, 0)", 0, 0, 0, 0, 0, 0, vtx, &vn);
      CHECK(t == SQLITE_BLOB && vn > 80, "vtx for the cache test (%s)", g_err);
      snprintf(vsql, sizeof vsql, "SELECT immu_verify_tx(?1, '{\"db\": \"adopt\", \"tx\": 2, \"public_key\": \"%s\"}',"
                                  " NULL) IS NOT NULL", pk);
      for (k = 0; k < 3; k++) {
        t = q_blob(db, vsql, vtx, vn, 0, 0, 0, 0, s2, &n2);
        CHECK(t == SQLITE_INTEGER && s2[0] == '1', "bound vtx verifies, call %d (%s)", k, g_err);
      }
      vtx[vn - 3] ^= 0x01; /* inside the DER signature at the end of the message */
      for (k = 0; k < 2; k++) {
        t = q_blob(db, vsql, vtx, vn, 0, 0, 0, 0, s2, &n2);
        CHECK(t == SQLITE_INTEGER && s2[0] == '0', "changed signature fails with a warm cache, call %d (%s)", k, g_err);
      }
      immu_ecdsa_make_key(other_priv, other_pub);
      hex(other_pub, 65, opk);
      snprintf(ex2, sizeof ex2, "SELECT immu_verify_tx(immu_verifiable_tx(2, 0), '{\"db\": \"adopt\", \"tx\": 2,"
                                " \"public_key\": \"%s\"}', NULL) IS NULL", opk);
      for (k = 0; k < 3; k++) CHECK(one(db, ex2) == 1, "another key fails, call %d", k);
      CHECK(one(db, ex) == 1, "the pinned key again");
    }
    CHECK(immu_set_signer(db, 0, 0) == SQLITE_OK, "signer removed");
  }
  close_db(db);

  /* immu_verify_latest with the current-value index. */
  db = open_plain(dir, "latest");
  if (immu_register(db) != SQLITE_OK) exit(2);
  MUST(db, "SELECT immu_init('lat', '{\"index\": true}'); CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT) STRICT;"
           " SELECT immu_enable('t'); INSERT INTO t VALUES (1, 'a'); INSERT INTO t VALUES (2, 'b')");
  {
    const char *r = text(db, "SELECT immu_verify_latest(immu_verifiable_latest('t', 1, 0), json_object('db', 'lat',"
                             " 'table_id', 1, 'key', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 1)),"
                             " 'row', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 1),"
                             "   json_object('col_id', 2, 'type', 'VARCHAR', 'value', 'a'))), 1, NULL)");
    CHECK(r && strstr(r, "\"status\":\"present\"") && strstr(r, "\"strength\":\"proven\""), "latest: present, proven: %s",
          r ? r : g_err);
    r = text(db, "SELECT immu_verify_latest(immu_verifiable_latest('t', 9, 0), json_object('db', 'lat', 'table_id', 1,"
                 " 'key', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 9)), 'row', NULL), 1, NULL)");
    CHECK(r && strstr(r, "\"status\":\"absent\""), "latest: never written: %s", r ? r : g_err);
    CHECK(one(db, "SELECT immu_verify_latest(immu_verifiable_latest('t', 2, 0), json_object('db', 'lat', 'table_id', 1,"
                  " 'key', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 2)), 'row', NULL), 1, NULL)"
                  " IS NULL") == 1,
          "latest: present row expected absent: NULL");
  }
  /* immu_version */
  {
    const char *v = text(db, "SELECT immu_version()");
    CHECK(v && strstr(v, "\"version\":\"" IMMU_VERSION "\"") && strstr(v, "\"format\":1") &&
              strstr(v, sqlite3_libversion()) && strstr(v, "\"sha256\":\""),
          "immu_version(): %s", v ? v : g_err);
    CHECK(one(db, "SELECT json_valid(immu_version())") == 1, "immu_version() is JSON");
  }
  close_db(db);
}

/* P7: at most 8 key columns (immudb MaxNumberOfColumnsInIndex). Every
   rejection names the fix. */
static void limits(const char *dir) {
  sqlite3 *db = open_plain(dir, "limits");
  if (immu_register(db) != SQLITE_OK) exit(2);
  MUST(db, "SELECT immu_init('lim')");
  MUST(db, "CREATE TABLE k8 (a INTEGER, b INTEGER, c INTEGER, d INTEGER, e INTEGER, f INTEGER, g INTEGER, h INTEGER,"
           " v TEXT, PRIMARY KEY (a, b, c, d, e, f, g, h)) STRICT");
  CHECK(one(db, "SELECT immu_enable('k8')") == 1, "8 key columns accepted");
  MUST(db, "INSERT INTO k8 VALUES (1, 2, 3, 4, 5, 6, 7, 8, 'x')");
  MUST(db, "CREATE TABLE k9 (a INTEGER, b INTEGER, c INTEGER, d INTEGER, e INTEGER, f INTEGER, g INTEGER, h INTEGER,"
           " i INTEGER, PRIMARY KEY (a, b, c, d, e, f, g, h, i)) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('k9')", "9 key columns, immudb allows at most 8");
  MUST(db, "CREATE TABLE nokey (a INTEGER) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('nokey')", "add a PRIMARY KEY");
  MUST(db, "CREATE TABLE tkey (s TEXT PRIMARY KEY) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('tkey')", "SELECT immu_enable('tkey', 'versioned', '{\"max_len\": {\"s\": 64}}')");
  MUST(db, "CREATE TABLE rkey (r REAL PRIMARY KEY) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('rkey')", "use an INTEGER or TEXT key");
  MUST(db, "CREATE TABLE ckey (s TEXT COLLATE NOCASE PRIMARY KEY) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('ckey', 'versioned', '{\"max_len\": {\"s\": 8}}')", "remove COLLATE");
  MUST(db, "CREATE TABLE anyc (id INTEGER PRIMARY KEY, x ANY) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('anyc')", "give the column a type");
  MUST(db, "CREATE TABLE gen (id INTEGER PRIMARY KEY, g INTEGER GENERATED ALWAYS AS (id) VIRTUAL) STRICT");
  MUST_FAIL(db, "SELECT immu_enable('gen')", "make it an ordinary column");
  MUST(db, "CREATE VIEW vw AS SELECT 1 AS id");
  MUST_FAIL(db, "SELECT immu_enable('vw')", "not an ordinary table");
  MUST_FAIL(db, "SELECT immu_enable('missing')", "create it first");
  close_db(db);
}

int main(int argc, char **argv) {
  const char *dir;
  if (argc != 2) return 2;
  dir = argv[1];
  printf("SQLite %s, immu-sqlite %s\n", sqlite3_libversion(), IMMU_VERSION);
  if (!immu_ecdsa_make_key(g_priv, g_pub)) return 2;
  registration(dir);
  printf("registration (P3, P6): %s\n", failures ? "FAILED" : "ok");
  setup_idempotent(dir);
  directonly(dir);
  printf("idempotent setup, DIRECTONLY: %s\n", failures ? "FAILED" : "ok");
  structure(dir);
  printf("structure check (P5): %s\n", failures ? "FAILED" : "ok");
  check_tvf(dir);
  printf("immu_check: %s\n", failures ? "FAILED" : "ok");
  limits(dir);
  printf("limits and messages (P7): %s\n", failures ? "FAILED" : "ok");
  signing(dir);
  printf("signing from SQL (P4): %s\n", failures ? "FAILED" : "ok");
  sql_verify(dir);
  printf("SQL verify functions, immu_version: %s\n", failures ? "FAILED" : "ok");
  printf("test_adopt: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
#endif
