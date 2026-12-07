/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Gate D spike: transaction boundary detection, two mechanisms.
 *
 * immu_record(value) appends value as the next entry of the immudb
 * transaction that belongs to the current SQLite transaction, creating the
 * _immu_tx row on the first change. What differs is how "first change in a
 * new SQLite transaction" is recognised (see boundary.h).
 *
 * Both modes also check on every call that the current row still exists
 * (ROLLBACK TO and failed statements can remove it; Gate C).
 */
#include "boundary.h"

#include <string.h>

typedef struct conn_state conn_state;
struct conn_state {
  sqlite3 *db;
  int mode;
  unsigned char owner[16];
  int in_tx;           /* HOOKS: set on row creation, cleared by our hooks */
  int poisoned;        /* HOOKS: displaced hook seen; cleared at tx end */
  sqlite3_int64 cur_tx;
  unsigned int dv;     /* DATA_VERSION: data version when the row was made */
  int (*host_commit)(void *);
  void *host_arg;
  conn_state *next;
};

static conn_state *g_states; /* spike only: single-threaded registry */

static conn_state *state_for(sqlite3 *db) {
  conn_state *c;
  for (c = g_states; c; c = c->next)
    if (c->db == db) return c;
  return 0;
}

static int on_commit(void *p) {
  conn_state *cs = p;
  int veto = 0;
  if (cs->host_commit) veto = cs->host_commit(cs->host_arg);
  /* The flag is cleared here, before SQLite has finished the commit. */
  cs->in_tx = 0;
  cs->poisoned = 0;
  return veto;
}

static void on_rollback(void *p) {
  conn_state *cs = p;
  cs->in_tx = 0;
  cs->poisoned = 0;
}

void *immu_chain_commit_hook(sqlite3 *db, int (*fn)(void *), void *arg) {
  conn_state *cs = state_for(db);
  void *prev;
  if (!cs) return 0;
  prev = cs->host_arg;
  cs->host_commit = fn;
  cs->host_arg = arg;
  return prev;
}

int bd_init_schema(sqlite3 *db) {
  return sqlite3_exec(db,
      "CREATE TABLE IF NOT EXISTS _immu_tx ("
      "  tx_id INTEGER PRIMARY KEY, owner BLOB NOT NULL, n_entries INTEGER NOT NULL);"
      "CREATE TABLE IF NOT EXISTS _immu_entries ("
      "  tx_id INTEGER NOT NULL, idx INTEGER NOT NULL, value TEXT NOT NULL,"
      "  PRIMARY KEY (tx_id, idx)) WITHOUT ROWID;",
      0, 0, 0);
}

static int step_int(sqlite3 *db, const char *sql, sqlite3_int64 a, const void *blob,
                    sqlite3_int64 *out) {
  sqlite3_stmt *st;
  int rc = sqlite3_prepare_v2(db, sql, -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  if (sqlite3_bind_parameter_count(st) >= 1) sqlite3_bind_int64(st, 1, a);
  if (sqlite3_bind_parameter_count(st) >= 2) sqlite3_bind_blob(st, 2, blob, 16, SQLITE_STATIC);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW && out) *out = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return rc;
}

static unsigned int data_version(sqlite3 *db) {
  unsigned int v = 0;
  sqlite3_file_control(db, "main", SQLITE_FCNTL_DATA_VERSION, &v);
  return v;
}

static void immu_record(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  conn_state *cs = sqlite3_user_data(ctx);
  const char *v = (const char *)sqlite3_value_text(argv[0]);
  sqlite3_int64 have = 0, n = 0;
  int same_tx, rc;
  sqlite3_stmt *st;
  (void)argc;

  if (sqlite3_txn_state(db, 0) != SQLITE_TXN_WRITE || !v) {
    sqlite3_result_error(ctx, "immu: immu_record needs a write transaction and a value", -1);
    return;
  }

  if (cs->mode == BOUNDARY_HOOKS) {
    void *pc = sqlite3_commit_hook(db, on_commit, cs);
    void *pr = sqlite3_rollback_hook(db, on_rollback, cs);
    if (pc != cs || pr != cs) cs->poisoned = 1;
    if (cs->poisoned) {
      sqlite3_result_error(ctx,
          "immu: commit or rollback hook was replaced; ledgered writes fail until this "
          "transaction ends (use immu_chain_commit_hook)", -1);
      return;
    }
    same_tx = cs->in_tx;
  } else {
    same_tx = cs->in_tx && cs->dv == data_version(db);
  }

  if (same_tx) {
    rc = step_int(db, "SELECT count(*) FROM _immu_tx WHERE tx_id = ?1 AND owner = ?2",
                  cs->cur_tx, cs->owner, &have);
    if (rc != SQLITE_ROW) goto err;
  }
  if (!same_tx || !have) {
    sqlite3_int64 next = 0;
    rc = step_int(db, "SELECT coalesce(max(tx_id), 0) + 1 FROM _immu_tx", 0, 0, &next);
    if (rc != SQLITE_ROW) goto err;
    rc = step_int(db, "INSERT INTO _immu_tx (tx_id, owner, n_entries) VALUES (?1, ?2, 0)",
                  next, cs->owner, 0);
    if (rc != SQLITE_DONE) goto err;
    cs->cur_tx = next;
    cs->in_tx = 1;
    cs->dv = data_version(db);
  }

  rc = step_int(db, "SELECT n_entries FROM _immu_tx WHERE tx_id = ?1", cs->cur_tx, 0, &n);
  if (rc != SQLITE_ROW) goto err;
  rc = sqlite3_prepare_v2(db, "INSERT INTO _immu_entries (tx_id, idx, value) VALUES (?1, ?2, ?3)",
                          -1, &st, 0);
  if (rc != SQLITE_OK) goto err;
  sqlite3_bind_int64(st, 1, cs->cur_tx);
  sqlite3_bind_int64(st, 2, n);
  sqlite3_bind_text(st, 3, v, -1, SQLITE_TRANSIENT);
  rc = sqlite3_step(st);
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) goto err;
  rc = step_int(db, "UPDATE _immu_tx SET n_entries = n_entries + 1 WHERE tx_id = ?1",
                cs->cur_tx, 0, 0);
  if (rc != SQLITE_DONE) goto err;
  sqlite3_result_int64(ctx, cs->cur_tx);
  return;
err:
  sqlite3_result_error(ctx, sqlite3_errmsg(db), -1);
}

static void free_state(void *p) {
  conn_state **pp;
  for (pp = &g_states; *pp; pp = &(*pp)->next)
    if (*pp == p) { *pp = ((conn_state *)p)->next; break; }
  sqlite3_free(p);
}

int bd_register(sqlite3 *db, int mode) {
  conn_state *cs = sqlite3_malloc(sizeof *cs);
  if (!cs) return SQLITE_NOMEM;
  memset(cs, 0, sizeof *cs);
  cs->db = db;
  cs->mode = mode;
  sqlite3_randomness(sizeof cs->owner, cs->owner);
  cs->next = g_states;
  g_states = cs;
  if (mode == BOUNDARY_HOOKS) {
    sqlite3_commit_hook(db, on_commit, cs);
    sqlite3_rollback_hook(db, on_rollback, cs);
  }
  return sqlite3_create_function_v2(db, "immu_record", 1, SQLITE_UTF8, cs, immu_record, 0, 0,
                                    free_state);
}
