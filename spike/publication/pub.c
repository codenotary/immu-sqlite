/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Gate C spike: the smallest extension that has the plan's write path and
 * publication rules, so committed-only publication can be tested.
 *
 * Write function immu_record(value), called from a trigger:
 *   - On the first change in a SQLite transaction it creates a _immu_tx row
 *     (tx_id = max + 1, owner = this connection's random id).
 *   - A per-connection in-transaction flag is cleared by the commit and
 *     rollback hooks.
 *   - On every call it checks that its _immu_tx row still exists, because
 *     ROLLBACK TO or a failed statement can remove it, and recreates it.
 *   - It appends the value as the next entry of that transaction.
 *
 * Publication function immu_state():
 *   - Fails if the connection is inside a write transaction.
 *   - Fails unless PRAGMA synchronous is FULL (2) or EXTRA (3).
 *   - Never writes. Returns the whole ledger as text: "1:a,b|2:c" (tx ids
 *     with their entries in idx order), "" when empty.
 *
 * Hook-displacement detection is Gate D, not here.
 */
#include "pub.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  unsigned char owner[16];
  int in_tx;
  sqlite3_int64 cur_tx;
} conn_state;

static int on_commit(void *p) {
  ((conn_state *)p)->in_tx = 0;
  return 0;
}

static void on_rollback(void *p) { ((conn_state *)p)->in_tx = 0; }

int pub_init_schema(sqlite3 *db) {
  return sqlite3_exec(db,
      "CREATE TABLE IF NOT EXISTS _immu_tx ("
      "  tx_id INTEGER PRIMARY KEY, owner BLOB NOT NULL, n_entries INTEGER NOT NULL);"
      "CREATE TABLE IF NOT EXISTS _immu_entries ("
      "  tx_id INTEGER NOT NULL, idx INTEGER NOT NULL, value TEXT NOT NULL,"
      "  PRIMARY KEY (tx_id, idx)) WITHOUT ROWID;",
      0, 0, 0);
}

/* Runs a one-row integer query; returns SQLITE_ROW with *out set, or an error. */
static int query_int(sqlite3 *db, const char *sql, sqlite3_int64 bind1,
                     const void *blob, int blob_n, sqlite3_int64 *out) {
  sqlite3_stmt *st;
  int rc = sqlite3_prepare_v2(db, sql, -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  if (sqlite3_bind_parameter_count(st) >= 1) sqlite3_bind_int64(st, 1, bind1);
  if (sqlite3_bind_parameter_count(st) >= 2) sqlite3_bind_blob(st, 2, blob, blob_n, SQLITE_STATIC);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW && out) *out = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return rc;
}

static int exec_bind(sqlite3 *db, const char *sql, sqlite3_int64 a,
                     const void *blob, int blob_n, const char *text) {
  sqlite3_stmt *st;
  int rc = sqlite3_prepare_v2(db, sql, -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  sqlite3_bind_int64(st, 1, a);
  if (blob) sqlite3_bind_blob(st, 2, blob, blob_n, SQLITE_STATIC);
  if (text) sqlite3_bind_text(st, 2, text, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(st);
  sqlite3_finalize(st);
  return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

static void immu_record(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  conn_state *cs = sqlite3_user_data(ctx);
  sqlite3_int64 n = 0, have = 0;
  const char *v;
  int rc;
  (void)argc;

  if (sqlite3_txn_state(db, 0) != SQLITE_TXN_WRITE) {
    sqlite3_result_error(ctx, "immu: immu_record outside a write transaction", -1);
    return;
  }
  v = (const char *)sqlite3_value_text(argv[0]);
  if (!v) {
    sqlite3_result_error(ctx, "immu: NULL value", -1);
    return;
  }

  if (cs->in_tx) {
    /* Our row may have been removed by ROLLBACK TO or a failed statement. */
    rc = query_int(db, "SELECT count(*) FROM _immu_tx WHERE tx_id = ?1 AND owner = ?2",
                   cs->cur_tx, cs->owner, 16, &have);
    if (rc != SQLITE_ROW) goto err;
  }
  if (!cs->in_tx || !have) {
    sqlite3_int64 next = 0;
    rc = query_int(db, "SELECT coalesce(max(tx_id), 0) + 1 FROM _immu_tx", 0, 0, 0, &next);
    if (rc != SQLITE_ROW) goto err;
    rc = exec_bind(db, "INSERT INTO _immu_tx (tx_id, owner, n_entries) VALUES (?1, ?2, 0)",
                   next, cs->owner, 16, 0);
    if (rc != SQLITE_OK) goto err;
    cs->cur_tx = next;
    cs->in_tx = 1;
  }

  rc = query_int(db, "SELECT n_entries FROM _immu_tx WHERE tx_id = ?1", cs->cur_tx, 0, 0, &n);
  if (rc != SQLITE_ROW) goto err;
  {
    sqlite3_stmt *st;
    rc = sqlite3_prepare_v2(db, "INSERT INTO _immu_entries (tx_id, idx, value) VALUES (?1, ?2, ?3)",
                            -1, &st, 0);
    if (rc != SQLITE_OK) goto err;
    sqlite3_bind_int64(st, 1, cs->cur_tx);
    sqlite3_bind_int64(st, 2, n);
    sqlite3_bind_text(st, 3, v, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(st);
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) goto err;
  }
  rc = exec_bind(db, "UPDATE _immu_tx SET n_entries = n_entries + 1 WHERE tx_id = ?1",
                 cs->cur_tx, 0, 0, 0);
  if (rc != SQLITE_OK) goto err;
  sqlite3_result_int64(ctx, cs->cur_tx);
  return;
err:
  sqlite3_result_error(ctx, sqlite3_errmsg(db), -1);
}

static void immu_state(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  sqlite3_int64 sync = -1;
  sqlite3_stmt *st;
  sqlite3_str *out;
  sqlite3_int64 last_tx = -1;
  int rc;
  (void)argc;
  (void)argv;

  if (sqlite3_txn_state(db, 0) == SQLITE_TXN_WRITE) {
    sqlite3_result_error(ctx, "immu: publication inside a write transaction", -1);
    return;
  }
  rc = query_int(db, "PRAGMA main.synchronous", 0, 0, 0, &sync);
  if (rc != SQLITE_ROW) {
    sqlite3_result_error(ctx, sqlite3_errmsg(db), -1);
    return;
  }
  if (sync < 2) {
    sqlite3_result_error(ctx, "immu: publication requires PRAGMA synchronous FULL or EXTRA", -1);
    return;
  }

  rc = sqlite3_prepare_v2(db,
      "SELECT e.tx_id, e.value FROM _immu_entries e JOIN _immu_tx t USING (tx_id) "
      "ORDER BY e.tx_id, e.idx", -1, &st, 0);
  if (rc != SQLITE_OK) {
    sqlite3_result_error(ctx, sqlite3_errmsg(db), -1);
    return;
  }
  out = sqlite3_str_new(db);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    sqlite3_int64 tx = sqlite3_column_int64(st, 0);
    if (tx != last_tx) {
      if (last_tx != -1) sqlite3_str_appendchar(out, 1, '|');
      sqlite3_str_appendf(out, "%lld:", tx);
      last_tx = tx;
    } else {
      sqlite3_str_appendchar(out, 1, ',');
    }
    sqlite3_str_appendall(out, (const char *)sqlite3_column_text(st, 1));
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) {
    sqlite3_free(sqlite3_str_finish(out));
    sqlite3_result_error(ctx, sqlite3_errmsg(db), -1);
    return;
  }
  {
    int len = sqlite3_str_length(out);
    char *s = sqlite3_str_finish(out);
    sqlite3_result_text(ctx, s ? s : "", s ? len : 0, s ? sqlite3_free : SQLITE_STATIC);
  }
}

int pub_register(sqlite3 *db) {
  conn_state *cs = sqlite3_malloc(sizeof *cs);
  int rc;
  if (!cs) return SQLITE_NOMEM;
  memset(cs, 0, sizeof *cs);
  sqlite3_randomness(sizeof cs->owner, cs->owner);
  sqlite3_commit_hook(db, on_commit, cs);
  sqlite3_rollback_hook(db, on_rollback, cs);
  rc = sqlite3_create_function_v2(db, "immu_record", 1, SQLITE_UTF8, cs, immu_record, 0, 0, sqlite3_free);
  if (rc != SQLITE_OK) return rc;
  /* Not SQLITE_DETERMINISTIC: the result depends on database state. */
  return sqlite3_create_function_v2(db, "immu_state", 0, SQLITE_UTF8, 0, immu_state, 0, 0, 0);
}
