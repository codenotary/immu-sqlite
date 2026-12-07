/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Phase 1 exit test, producer side. Builds a ledger through the real write
 * path (orders and tags as in the vector script, plus enough transactions for
 * deeper trees), and writes a JSON file of immudb protobuf messages:
 * the ImmutableState after every commit, VerifiableTx for many
 * (tx, prove_since_tx) pairs, and VerifiableSQLEntry for several rows.
 * tests/immudb-verify (Go, unmodified immudb functions) checks them.
 *
 * Also checks the publication rules locally: publication fails inside a
 * write transaction and without synchronous FULL/EXTRA, and never writes.
 */
#include "immu.h"
#include "immu_verify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(c, ...)                                   \
  do {                                                  \
    if (!(c)) {                                         \
      failures++;                                       \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
      fprintf(stderr, __VA_ARGS__);                     \
      fprintf(stderr, "\n");                            \
    }                                                   \
  } while (0)

/* Test signer: an in-process key; mode 1 signs, 2 fails, 3 returns a
   signature over a different digest. */
typedef struct {
  uint8_t priv[32], pub[65];
  int mode;
  int calls;
} test_key;

static int test_signer(void *ctx, const uint8_t digest[32], uint8_t *sig, size_t *sig_len, uint8_t pub[65]) {
  test_key *k = ctx;
  uint8_t d[32];
  k->calls++;
  if (k->mode == 2) return 1;
  memcpy(d, digest, 32);
  if (k->mode == 3) d[0] ^= 1;
  *sig_len = immu_ecdsa_sign(k->priv, d, sig);
  memcpy(pub, k->pub, 65);
  return *sig_len ? 0 : 1;
}

static int64_t fixed_clock(void *ctx) {
  (void)ctx;
  return 1763164800;
}

static void must(sqlite3 *db, const char *sql) {
  char *e = 0;
  if (sqlite3_exec(db, sql, 0, 0, &e) != SQLITE_OK) {
    fprintf(stderr, "FAIL: %s: %s\n", sql, e);
    exit(1);
  }
}

static void hex(FILE *f, const unsigned char *p, int n) {
  int i;
  for (i = 0; i < n; i++) fprintf(f, "%02x", p[i]);
}

/* Run a one-row, one-blob query; writes "pb":"<hex>" or fails. */
static int blob_query(sqlite3 *db, FILE *f, const char *sql) {
  sqlite3_stmt *st;
  int rc = sqlite3_prepare_v2(db, sql, -1, &st, 0);
  if (rc == SQLITE_OK) rc = sqlite3_step(st);
  if (rc != SQLITE_ROW || sqlite3_column_type(st, 0) != SQLITE_BLOB) {
    fprintf(stderr, "FAIL: %s: %s\n", sql, sqlite3_errmsg(db));
    sqlite3_finalize(st);
    failures++;
    return 0;
  }
  fprintf(f, "\"pb\": \"");
  hex(f, sqlite3_column_blob(st, 0), sqlite3_column_bytes(st, 0));
  fprintf(f, "\"");
  sqlite3_finalize(st);
  return 1;
}

static int expect_fail(sqlite3 *db, const char *sql, const char *needle) {
  char *e = 0;
  int rc = sqlite3_exec(db, sql, 0, 0, &e), ok = rc != SQLITE_OK && e && strstr(e, needle);
  if (!ok) fprintf(stderr, "FAIL: %s should fail with '%s', got %d %s\n", sql, needle, rc, e ? e : "");
  sqlite3_free(e);
  return ok;
}

static sqlite3_int64 one_int(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st;
  sqlite3_int64 v = -1;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
    v = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return v;
}

int main(int argc, char **argv) {
  sqlite3 *db;
  FILE *f;
  test_key key;
  char path[1024], sql[512];
  int i, t, p, first;
  int ntx;

  if (argc != 3) {
    fprintf(stderr, "usage: test_proofs DIR OUT.json\n");
    return 2;
  }
  snprintf(path, sizeof path, "%s/proofs.db", argv[1]);
  remove(path);
  if (sqlite3_open(path, &db) != SQLITE_OK || immu_register(db) != SQLITE_OK) return 2;
  immu_set_clock(db, fixed_clock, 0);
  memset(&key, 0, sizeof key);
  if (!immu_ecdsa_make_key(key.priv, key.pub)) return 2;
  key.mode = 1;
  immu_set_signer(db, test_signer, &key);
  must(db, "PRAGMA synchronous = FULL");
  f = fopen(argv[2], "w");
  if (!f) return 2;

  /* Ledger: the vector tables (see tests/test_ledger.c). */
  must(db, "SELECT immu_init('proofs')");
  /* Pin the signer key: everything below must be signed by it. */
  {
    char pin[256];
    int j, o = snprintf(pin, sizeof pin, "SELECT immu_pin_signer(x'");
    for (j = 0; j < 65; j++) o += snprintf(pin + o, sizeof pin - (size_t)o, "%02x", key.pub[j]);
    snprintf(pin + o, sizeof pin - (size_t)o, "')");
    must(db, pin);
    CHECK(expect_fail(db, pin, "already pinned"), "pin twice");
    CHECK(expect_fail(db, "UPDATE _immu_meta SET value = x'00' WHERE key = 'signer_public_key'", "frozen flag"),
          "pinned key is protected");
    CHECK(expect_fail(db, "SELECT immu_pin_signer(x'0102')", "65-byte"), "bad key rejected");
  }
  must(db, "CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT;"
           "CREATE TABLE tags (name TEXT PRIMARY KEY, note TEXT, data BLOB) STRICT;"
           "INSERT INTO _immu_tables (table_id, name, mode, enabled_tx) VALUES (1, 'orders', 'versioned', 0), (2, 'tags', 'versioned', 0);"
           "INSERT INTO _immu_columns (table_id, col_id, from_tx, name, type, max_len, nullable, pk_pos) VALUES"
           " (1, 1, 0, 'id', 'INTEGER', NULL, 0, 0), (1, 2, 0, 'customer', 'VARCHAR', NULL, 1, NULL),"
           " (1, 3, 0, 'total', 'FLOAT', NULL, 1, NULL),"
           " (2, 1, 0, 'name', 'VARCHAR', 32, 0, 0), (2, 2, 0, 'note', 'VARCHAR', NULL, 1, NULL),"
           " (2, 3, 0, 'data', 'BLOB', NULL, 1, NULL);"
           "CREATE TRIGGER _immu_ai_orders AFTER INSERT ON orders BEGIN"
           "  SELECT immu_record(1, 1, NEW.id); END;"
           "CREATE TRIGGER _immu_au_orders AFTER UPDATE ON orders BEGIN"
           "  SELECT immu_record(1, 2, NEW.id); END;"
           "CREATE TRIGGER _immu_bd_orders BEFORE DELETE ON orders BEGIN"
           "  SELECT immu_record(1, 3, OLD.id); END;"
           "CREATE TRIGGER _immu_ai_tags AFTER INSERT ON tags BEGIN"
           "  SELECT immu_record(2, 1, NEW.name); END;"
           "CREATE TRIGGER _immu_au_tags AFTER UPDATE ON tags BEGIN"
           "  SELECT immu_record(2, 2, NEW.name); END;"
           "CREATE TRIGGER _immu_bd_tags BEFORE DELETE ON tags BEGIN"
           "  SELECT immu_record(2, 3, OLD.name); END;");

  /* Publication before any transaction: an error, not a made-up state. */
  CHECK(expect_fail(db, "SELECT immu_state()", "no committed transactions"), "empty ledger");

  fprintf(f, "{\n\"db_name\": \"proofs\",\n\"public_key\": \"");
  hex(f, key.pub, 65);
  fprintf(f, "\",\n\"states\": [\n");
  first = 1;
  /* 37 transactions: odd sizes and a few multi-entry transactions, so trees
     have incomplete right edges at many sizes. */
  for (t = 1; t <= 37; t++) {
    if (t == 3)
      must(db, "BEGIN; INSERT INTO orders VALUES (1000, 'b', NULL), (1001, 'c', -0.5);"
               "INSERT INTO tags VALUES ('alpha', 'n', x'00ff'); INSERT INTO tags VALUES ('zeta', NULL, x''); COMMIT;");
    else if (t == 10)
      must(db, "UPDATE orders SET total = 130.25 WHERE id = 1");
    else if (t == 11)
      must(db, "DELETE FROM orders WHERE id = 1000");
    else if (t == 20)
      must(db, "BEGIN; UPDATE orders SET total = 1.5 WHERE id = 4; UPDATE orders SET total = 2.5 WHERE id = 4; COMMIT;");
    else if (t == 25)
      must(db, "DELETE FROM tags WHERE name = 'alpha'");
    else {
      snprintf(sql, sizeof sql, "INSERT INTO orders VALUES (%d, 'customer-%d', %d.25)", t, t, t);
      must(db, sql);
    }
    fprintf(f, "%s  {\"tx_id\": %d, ", first ? "" : ",\n", t);
    first = 0;
    blob_query(db, f, "SELECT immu_state()");
    fprintf(f, "}");
  }
  ntx = (int)one_int(db, "SELECT max(tx_id) FROM _immu_tx");
  CHECK(ntx == 37, "37 transactions, got %d", ntx);

  /* VerifiableTx for every (tx, since) pair. */
  fprintf(f, "\n],\n\"vtx\": [\n");
  first = 1;
  for (t = 1; t <= ntx; t++)
    for (p = 0; p <= ntx; p++) {
      fprintf(f, "%s  {\"tx_id\": %d, \"prove_since_tx\": %d, ", first ? "" : ",\n", t, p);
      first = 0;
      snprintf(sql, sizeof sql, "SELECT immu_verifiable_tx(%d, %d)", t, p);
      blob_query(db, f, sql);
      fprintf(f, "}");
    }

  /* VerifiableSQLEntry for rows of both tables, live and deleted. */
  fprintf(f, "\n],\n\"sql\": [\n");
  {
    static const struct {
      const char *table, *pkjson, *pksql, *expect;
      int deleted;
    } rows[] = {
        {"orders", "{\"type\": \"INTEGER\", \"int\": 1}", "1",
         "{\"id\": {\"int\": 1}, \"customer\": {\"str\": \"customer-1\"}, \"total\": {\"float\": 130.25}}", 0},
        {"orders", "{\"type\": \"INTEGER\", \"int\": 4}", "4",
         "{\"id\": {\"int\": 4}, \"customer\": {\"str\": \"customer-4\"}, \"total\": {\"float\": 2.5}}", 0},
        {"orders", "{\"type\": \"INTEGER\", \"int\": 1001}", "1001",
         "{\"id\": {\"int\": 1001}, \"customer\": {\"str\": \"c\"}, \"total\": {\"float\": -0.5}}", 0},
        {"orders", "{\"type\": \"INTEGER\", \"int\": 1000}", "1000",
         "{\"id\": {\"int\": 1000}, \"customer\": {\"str\": \"b\"}, \"total\": {\"null\": true}}", 1},
        {"tags", "{\"type\": \"VARCHAR\", \"str\": \"zeta\"}", "'zeta'",
         "{\"name\": {\"str\": \"zeta\"}, \"note\": {\"null\": true}, \"data\": {\"blob_hex\": \"\"}}", 0},
        {"tags", "{\"type\": \"VARCHAR\", \"str\": \"alpha\"}", "'alpha'",
         "{\"name\": {\"str\": \"alpha\"}, \"note\": {\"str\": \"n\"}, \"data\": {\"blob_hex\": \"00ff\"}}", 1},
        {"orders", "{\"type\": \"INTEGER\", \"int\": 37}", "37",
         "{\"id\": {\"int\": 37}, \"customer\": {\"str\": \"customer-37\"}, \"total\": {\"float\": 37.25}}", 0},
    };
    static const int since[] = {0, 1, 2, 3, 11, 20, 36, 37};
    first = 1;
    for (i = 0; i < (int)(sizeof rows / sizeof rows[0]); i++)
      for (p = 0; p < (int)(sizeof since / sizeof since[0]); p++) {
        fprintf(f, "%s  {\"table\": \"%s\", \"pk\": [%s], \"expect\": %s, \"deleted\": %s, \"prove_since_tx\": %d, ",
                first ? "" : ",\n", rows[i].table, rows[i].pkjson, rows[i].expect,
                rows[i].deleted ? "true" : "false", since[p]);
        first = 0;
        snprintf(sql, sizeof sql, "SELECT immu_verifiable_sql_get('%s', %s, %d)", rows[i].table, rows[i].pksql,
                 since[p]);
        blob_query(db, f, sql);
        fprintf(f, "}");
      }
  }
  /* Signed latest claims: updated, deleted, never written, live. */
  fprintf(f, "\n],\n\"claims\": [\n");
  {
    static const struct {
      const char *table, *pkjson, *pksql;
      int tx, deleted;
    } cl[] = {
        {"orders", "{\"type\": \"INTEGER\", \"int\": 1}", "1", 10, 0},
        {"orders", "{\"type\": \"INTEGER\", \"int\": 1000}", "1000", 11, 1},
        {"orders", "{\"type\": \"INTEGER\", \"int\": 999}", "999", 0, 0},
        {"orders", "{\"type\": \"INTEGER\", \"int\": 37}", "37", 37, 0},
        {"tags", "{\"type\": \"VARCHAR\", \"str\": \"alpha\", \"max_len\": 32}", "'alpha'", 25, 1},
        {"tags", "{\"type\": \"VARCHAR\", \"str\": \"zeta\", \"max_len\": 32}", "'zeta'", 3, 0},
    };
    for (i = 0; i < (int)(sizeof cl / sizeof cl[0]); i++) {
      fprintf(f, "%s  {\"table\": \"%s\", \"table_id\": %d, \"pk\": %s, \"tx\": %d, \"deleted\": %s, ",
              i ? ",\n" : "", cl[i].table, strcmp(cl[i].table, "orders") ? 2 : 1, cl[i].pkjson, cl[i].tx,
              cl[i].deleted ? "true" : "false");
      snprintf(sql, sizeof sql, "SELECT immu_latest_claim('%s', %s)", cl[i].table, cl[i].pksql);
      blob_query(db, f, sql);
      fprintf(f, "}");
      /* The C verifier accepts the claim and rejects every flipped byte. */
      {
        sqlite3_stmt *st;
        immu_key_column kc;
        immu_value pkv;
        immu_expect ex;
        immu_state tr, got;
        uint64_t ltx = 0;
        int del = -1, j, bad = 0;
        memset(&kc, 0, sizeof kc);
        memset(&pkv, 0, sizeof pkv);
        memset(&ex, 0, sizeof ex);
        memset(&tr, 0, sizeof tr);
        kc.col_id = 1;
        if (strcmp(cl[i].table, "orders") == 0) {
          kc.type = IMMU_V_INTEGER;
          pkv.type = IMMU_V_INTEGER;
          pkv.i = atoll(cl[i].pksql);
        } else {
          kc.type = IMMU_V_VARCHAR;
          kc.max_len = 32;
          pkv.type = IMMU_V_VARCHAR;
          pkv.p = (const uint8_t *)cl[i].pksql + 1;
          pkv.n = strlen(cl[i].pksql) - 2;
        }
        ex.db_name = "proofs";
        ex.public_key = key.pub;
        ex.public_key_len = 65;
        ex.db_id = 1;
        ex.table_id = strcmp(cl[i].table, "orders") ? 2 : 1;
        ex.pk_cols = &kc;
        ex.pk = &pkv;
        ex.pk_count = 1;
        if (sqlite3_prepare_v2(db, sql, -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) {
          const uint8_t *cp = sqlite3_column_blob(st, 0);
          int cn = sqlite3_column_bytes(st, 0);
          uint8_t t[4096];
          CHECK(immu_verify_latest_claim(cp, (size_t)cn, &ex, &tr, &ltx, &del, &got) && ltx == (uint64_t)cl[i].tx &&
                    del == cl[i].deleted && got.tx_id == 37,
                "C claim %d: %s", i, immu_verify_last_error());
          for (j = 0; j < cn && cn <= (int)sizeof t; j++) {
            memcpy(t, cp, (size_t)cn);
            t[j] ^= 0x01;
            if (immu_verify_latest_claim(t, (size_t)cn, &ex, &tr, &ltx, &del, &got)) bad++;
          }
          CHECK(bad == 0, "C claim %d: %d flipped bytes still verify", i, bad);
          tr.tx_id = 38; /* a trusted state newer than the claim */
          CHECK(!immu_verify_latest_claim(cp, (size_t)cn, &ex, &tr, &ltx, &del, &got), "C claim %d: stale state", i);
          tr.tx_id = 0;
          ex.table_id = 3;
          CHECK(!immu_verify_latest_claim(cp, (size_t)cn, &ex, &tr, &ltx, &del, &got), "C claim %d: wrong table", i);
        }
        sqlite3_finalize(st);
      }
    }
  }
  fprintf(f, "\n]\n}\n");
  fclose(f);

  /* Pinned key: another signer is refused; without a signer nothing is
     published; a claim needs a signer. */
  {
    test_key other;
    memset(&other, 0, sizeof other);
    immu_ecdsa_make_key(other.priv, other.pub);
    other.mode = 1;
    immu_set_signer(db, test_signer, &other);
    CHECK(expect_fail(db, "SELECT immu_state()", "not the pinned signer key"), "other key refused");
    CHECK(expect_fail(db, "SELECT immu_latest_claim('orders', 1)", "not the pinned signer key"), "claim other key");
    immu_set_signer(db, 0, 0);
    CHECK(expect_fail(db, "SELECT immu_verifiable_tx(2, 1)", "signer missing"), "pinned key needs a signer");
    CHECK(expect_fail(db, "SELECT immu_latest_claim('orders', 1)", "needs a signer"), "claim needs a signer");
    immu_set_signer(db, test_signer, &key);
  }
  /* Publication rules. */
  {
    sqlite3_int64 changes = sqlite3_total_changes(db);
    must(db, "SELECT immu_state(), immu_verifiable_tx(5, 2), immu_verifiable_sql_get('orders', 1, 3)");
    CHECK(sqlite3_total_changes(db) == changes, "publication wrote to the database");
  }
  must(db, "BEGIN IMMEDIATE");
  CHECK(expect_fail(db, "SELECT immu_state()", "inside a write transaction"), "state in write tx");
  CHECK(expect_fail(db, "SELECT immu_verifiable_tx(1, 0)", "inside a write transaction"), "vtx in write tx");
  must(db, "ROLLBACK");
  must(db, "PRAGMA synchronous = NORMAL");
  CHECK(expect_fail(db, "SELECT immu_state()", "synchronous"), "state without FULL");
  must(db, "PRAGMA synchronous = FULL");
  CHECK(expect_fail(db, "SELECT immu_verifiable_tx(38, 0)", "no such transaction"), "vtx beyond last");
  CHECK(expect_fail(db, "SELECT immu_verifiable_sql_get('orders', 999, 0)", "no entry"), "unknown row");
  CHECK(expect_fail(db, "SELECT immu_verifiable_sql_get('nope', 1, 0)", "not ledgered"), "unknown table");
  /* Signer failures are reported, never published unsigned or wrongly
     signed; without a signer states are unsigned (shorter by the field). */
  {
    sqlite3_int64 signed_len = one_int(db, "SELECT length(immu_state())"), plain_len;
    key.mode = 2;
    immu_set_signer(db, test_signer, &key); /* re-registering clears the signature cache */
    CHECK(expect_fail(db, "SELECT immu_state()", "failed"), "failing signer");
    key.mode = 3;
    immu_set_signer(db, test_signer, &key);
    CHECK(expect_fail(db, "SELECT immu_verifiable_tx(3, 1)", "invalid signature"), "wrong signature");
    /* With the key pinned, an unsigned state is refused (checked above with
       no signer); signed_len is only a sanity bound here. */
    (void)plain_len;
    CHECK(signed_len > 100, "signed state length %lld", signed_len);
    key.mode = 1;
    immu_set_signer(db, test_signer, &key);
  }
  /* A deferred read transaction is fine: publication reads one snapshot. */
  must(db, "BEGIN; SELECT immu_state(); COMMIT;");

  CHECK(sqlite3_close(db) == SQLITE_OK, "close");
  printf("test_proofs: %d transactions, %d vtx, %d sql entries written to %s; %d local failures\n", ntx,
         ntx * (ntx + 1), 7 * 8, argv[2], failures);
  return failures ? 1 : 0;
}
