/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * immu-sqlite extension. Design: docs/plan.md. See immu.h for status.
 *
 * Contract (plan, "Data model"): one committed SQLite transaction that changes
 * ledgered tables is exactly one immudb transaction. Never split, never
 * merged, nothing published before SQLite has committed it.
 */
#include "immu.h"

#ifndef SQLITE_CORE
#include "sqlite3ext.h"
SQLITE_EXTENSION_INIT1
#endif

#include "immu_verify.h"

#include <stdarg.h>
#include <string.h>
#include <time.h>

#define IMMU_FORMAT_VERSION 1
#define IMMU_SQL_PREFIX 0x02

/* Prepared statements cached per connection. Statements beyond this are
   prepared and finalized per use. Tests also run with a tiny cache so the
   uncached path stays covered. */
#ifndef IMMU_STMT_CACHE
#define IMMU_STMT_CACHE 96
#endif

/* ---- per-connection state ------------------------------------------------ */

typedef struct immu_conn immu_conn;
struct immu_conn {
  sqlite3 *db;              /* the connection this state belongs to (1:1) */
  int refs;                 /* registrations holding this state (see immu_register) */
  unsigned char owner[16];  /* random id of this connection */
  int have_tx;              /* cur_tx and dv are set */
  sqlite3_int64 cur_tx;     /* _immu_tx row this connection created last */
  unsigned int dv;          /* main database data version when it was created */
  int64_t (*clock)(void *);
  void *clock_ctx;
  immu_signer_fn signer;
  void *signer_ctx;
  /* Recently made signatures by digest: consecutive proofs mostly target the
     same state, so each state is signed (and self-checked) once. Cleared
     when the signer changes. */
  struct {
    int valid;
    uint8_t digest[IMMU_HASH_SIZE];
    uint8_t sig[IMMU_P256_SIG_MAX];
    size_t sig_len;
    uint8_t pub[IMMU_P256_PUBKEY_SIZE];
  } sigcache[4];
  int sigcache_next;
  /* Within one publication call (immu_verifiable_*), memo of computed
     headers and stored-tree hashes: the call's statements all read one
     snapshot, and a proof needs the same transactions and subtrees several
     times. Points to the calling function's stack; NULL between calls. */
  struct proof_memo *pm;
  /* Verification cache of the SQL verify functions for the last public key
     used (built on the second consecutive use of a key: a pinned key in
     practice; changing keys every call never pays for a table). */
  immu_verify_cache *vcache;
  uint8_t vkey[IMMU_P256_PUBKEY_SIZE];
  int vkey_seen;
  /* Prepared-statement cache. The statements are owned by the eponymous
     virtual table _immu_stmt_cache: SQLite disconnects virtual tables before
     sqlite3_close() checks for unfinalized statements, and xDisconnect
     finalizes the cache, so closing works as without the extension. */
  /* Catalog cache: limits and table definitions, valid while _immu_meta's
     catalog_version equals catver. Triggers set catalog_version to a new
     random value on every change to _immu_tables, _immu_columns or the
     limits, so no code path can forget to invalidate, and a rolled-back
     change cannot make a stale cache look current. */
  int have_catalog;
  sqlite3_int64 catver;
  sqlite3_int64 sql_db_id, max_key, max_value, max_entries;
  int index_on;             /* _immu_meta index = 1: maintain _immu_index */
  int index_old;            /* index on, but its tables have an older layout */
  struct idx_state *idx;    /* index update queue and flush cache (immu_index.c) */
  struct table_def *tables;
  int ntables;
  int anchored;             /* _immu_stmt_cache is connected */
  /* Group commit (docs/decisions/group-commit.md). gc_on and features come
     from _immu_meta with the catalog cache: changing either changes
     catalog_version. */
  int defer;                /* immu_defer_flush(1): this connection commits with NORMAL */
  int gc_on;                /* _immu_meta deferred_flush = 1: unflushed commits can exist */
  sqlite3_int64 features;   /* _immu_meta required_features */
  int have_synced;          /* synced_dv is set */
  unsigned int synced_dv;   /* data version at this connection's last WAL sync for publication */
  /* Structure check (P5): result for schema cookie struct_sv and catalog
     version struct_cv; struct_err NULL = intact. */
  int struct_valid;
  sqlite3_int64 struct_sv, struct_cv;
  char *struct_err;
  int ncache;
  struct {
    const char *sql;        /* identity: the SQL string literal's address */
    sqlite3_stmt *st;
    int in_use;
  } cache[IMMU_STMT_CACHE];
};

static immu_conn *conn_of(sqlite3 *db);
#ifndef SQLITE_OMIT_VIRTUALTABLE
static int reg_module(immu_conn *cs, const char *name, const sqlite3_module *m);
#endif

/* ---- small helpers --------------------------------------------------------- */

typedef struct {
  unsigned char *p;
  size_t n, cap;
  int oom;
} buf;

static void buf_reserve(buf *b, size_t extra) {
  size_t cap;
  unsigned char *p;
  if (b->oom || b->n + extra <= b->cap) return;
  cap = b->cap ? b->cap : 64;
  while (cap < b->n + extra) cap *= 2;
  p = sqlite3_realloc64(b->p, cap);
  if (!p) {
    b->oom = 1;
    return;
  }
  b->p = p;
  b->cap = cap;
}

static void buf_put(buf *b, const void *data, size_t n) {
  buf_reserve(b, n);
  if (b->oom || n == 0) return;
  memcpy(b->p + b->n, data, n);
  b->n += n;
}

static void buf_u8(buf *b, unsigned v) {
  unsigned char c = (unsigned char)v;
  buf_put(b, &c, 1);
}

static void buf_u32(buf *b, uint32_t v) {
  unsigned char c[4];
  c[0] = (unsigned char)(v >> 24);
  c[1] = (unsigned char)(v >> 16);
  c[2] = (unsigned char)(v >> 8);
  c[3] = (unsigned char)v;
  buf_put(b, c, 4);
}

static void buf_u64(buf *b, uint64_t v) {
  buf_u32(b, (uint32_t)(v >> 32));
  buf_u32(b, (uint32_t)v);
}

static void buf_free(buf *b) {
  sqlite3_free(b->p);
  memset(b, 0, sizeof *b);
}

/* ---- statement cache ------------------------------------------------------- */

#ifndef SQLITE_OMIT_VIRTUALTABLE
static int anchor(sqlite3 *db, immu_conn *cs) {
  sqlite3_stmt *st;
  if (cs->anchored) return 1;
  /* Preparing a statement that names the eponymous table connects it; it
     stays connected until the connection closes or the module goes away. */
  if (sqlite3_prepare_v2(db, "SELECT 1 FROM main._immu_stmt_cache", -1, &st, 0) == SQLITE_OK)
    sqlite3_finalize(st);
  return cs->anchored;
}
#endif

/* Get a prepared statement for sql, which MUST be a string literal: its
   address is the cache key. Dynamic SQL (sqlite3_mprintf and the like) must
   use query_int_dyn or sqlite3_prepare directly, because a freed string's
   address can be reused for different SQL. Release with stmt_put(). */
static int stmt_get(immu_conn *cs, const char *sql, sqlite3_stmt **st) {
  sqlite3 *db = cs->db;
  int i, rc;
#ifndef SQLITE_OMIT_VIRTUALTABLE
  if (cs && anchor(db, cs)) {
    for (i = 0; i < cs->ncache; i++) {
      if (cs->cache[i].sql == sql && !cs->cache[i].in_use) {
        cs->cache[i].in_use = 1;
        *st = cs->cache[i].st;
        return SQLITE_OK;
      }
    }
    if (cs->ncache < (int)(sizeof cs->cache / sizeof cs->cache[0])) {
      for (i = 0; i < cs->ncache && cs->cache[i].sql != sql; i++) {
      }
      if (i == cs->ncache) { /* not cached yet (a busy entry means re-entry) */
        rc = sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, st, 0);
        if (rc != SQLITE_OK) return rc;
        cs->cache[i].sql = sql;
        cs->cache[i].st = *st;
        cs->cache[i].in_use = 1;
        cs->ncache++;
        return SQLITE_OK;
      }
    }
  }
#else
  (void)cs;
  (void)i;
#endif
  rc = sqlite3_prepare_v2(db, sql, -1, st, 0);
  return rc;
}

static void stmt_put(immu_conn *cs, sqlite3_stmt *st) {
  int i;
  if (!st) return;
  if (cs)
    for (i = 0; i < cs->ncache; i++)
      if (cs->cache[i].st == st) {
        sqlite3_reset(st);
        sqlite3_clear_bindings(st);
        cs->cache[i].in_use = 0;
        return;
      }
  sqlite3_finalize(st); /* not cached (cache full or no cache): owned by the caller */
}

/* Prepare sql and bind arguments described by fmt: 'i' int64, 'b' blob
   (pointer, int length; a NULL pointer binds SQL NULL), 't' text. */
static int prep(immu_conn *cs, sqlite3_stmt **st, const char *sql, const char *fmt, va_list ap) {
  int rc = stmt_get(cs, sql, st), i;
  if (rc != SQLITE_OK) return rc;
  for (i = 1; fmt && *fmt; fmt++, i++) {
    switch (*fmt) {
      case 'i': rc = sqlite3_bind_int64(*st, i, va_arg(ap, sqlite3_int64)); break;
      case 'b': {
        const void *p = va_arg(ap, const void *);
        int n = va_arg(ap, int);
        rc = p ? sqlite3_bind_blob(*st, i, p, n, SQLITE_TRANSIENT) : sqlite3_bind_null(*st, i);
        break;
      }
      case 't': rc = sqlite3_bind_text(*st, i, va_arg(ap, const char *), -1, SQLITE_TRANSIENT); break;
      default: rc = SQLITE_MISUSE; break;
    }
    if (rc != SQLITE_OK) {
      stmt_put(cs, *st);
      *st = 0;
      return rc;
    }
  }
  return SQLITE_OK;
}

/* Run a statement to completion. Returns SQLITE_OK or an error code. */
static int exec_args(immu_conn *cs, const char *sql, const char *fmt, ...) {
  sqlite3_stmt *st;
  va_list ap;
  int rc;
  va_start(ap, fmt);
  rc = prep(cs, &st, sql, fmt, ap);
  va_end(ap);
  if (rc != SQLITE_OK) return rc;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
  }
  stmt_put(cs, st);
  return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

/* Run a query and read column 0 of the first row as an integer.
   Returns SQLITE_ROW (value in *out), SQLITE_DONE (no row) or an error. */
static int query_int(immu_conn *cs, sqlite3_int64 *out, const char *sql, const char *fmt, ...) {
  sqlite3_stmt *st;
  va_list ap;
  int rc;
  va_start(ap, fmt);
  rc = prep(cs, &st, sql, fmt, ap);
  va_end(ap);
  if (rc != SQLITE_OK) return rc;
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) *out = sqlite3_column_int64(st, 0);
  stmt_put(cs, st);
  return rc;
}

/* query_int for dynamic SQL (never cached). */
static int query_int_dyn(sqlite3 *db, sqlite3_int64 *out, const char *sql) {
  sqlite3_stmt *st;
  int rc = sqlite3_prepare_v2(db, sql, -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) *out = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return rc;
}

/* Read a 32-byte hash from column 0 of the first row. */
static int query_hash(immu_conn *cs, uint8_t out[IMMU_HASH_SIZE], const char *sql, sqlite3_int64 a) {
  sqlite3_stmt *st;
  int rc = stmt_get(cs, sql, &st);
  if (rc != SQLITE_OK) return rc;
  sqlite3_bind_int64(st, 1, a);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) {
    if (sqlite3_column_bytes(st, 0) != IMMU_HASH_SIZE) rc = SQLITE_CORRUPT;
    else memcpy(out, sqlite3_column_blob(st, 0), IMMU_HASH_SIZE);
  }
  stmt_put(cs, st);
  return rc;
}

static sqlite3_int64 meta_int(immu_conn *cs, const char *key, sqlite3_int64 dflt) {
  sqlite3_int64 v = dflt;
  if (query_int(cs, &v, "SELECT value FROM main._immu_meta WHERE key = ?1", "t", key) != SQLITE_ROW)
    v = dflt;
  return v;
}

/* ---- shadow tables ----------------------------------------------------------- */

/* Plan, "Shadow-table schema", with the protection triggers and their complete
   list of exceptions. The triggers stop accidents and ordinary SQL, not an
   attacker; anything they miss is the audit's job. */
static const char *const SCHEMA_SQL[] = {
    "CREATE TABLE main._immu_meta (key TEXT PRIMARY KEY, value) WITHOUT ROWID;"
    /* One row per enabled table; a disabled table keeps its row and id
       (immudb never reuses table ids), re-enabling adds a new row. */
    "CREATE TABLE main._immu_tables ("
    "  table_id INTEGER PRIMARY KEY, name TEXT NOT NULL,"
    "  mode TEXT NOT NULL CHECK (mode IN ('append_only','versioned')),"
    "  enabled_tx INTEGER NOT NULL, options TEXT, disabled_tx INTEGER, backfill_after BLOB);"
    "CREATE UNIQUE INDEX main._immu_tables_active ON _immu_tables (name) WHERE disabled_tx IS NULL;"
    "CREATE TABLE main._immu_columns ("
    "  table_id INTEGER NOT NULL REFERENCES _immu_tables(table_id),"
    "  col_id INTEGER NOT NULL, from_tx INTEGER NOT NULL, to_tx INTEGER,"
    "  name TEXT NOT NULL, type TEXT NOT NULL CHECK (type IN ('INTEGER','FLOAT','VARCHAR','BLOB')),"
    "  max_len INTEGER, nullable INTEGER NOT NULL, pk_pos INTEGER,"
    "  dropped INTEGER NOT NULL DEFAULT 0,"
    "  PRIMARY KEY (table_id, col_id, from_tx)) WITHOUT ROWID;"
    "CREATE TABLE main._immu_tx ("
    "  tx_id INTEGER PRIMARY KEY, ts INTEGER NOT NULL, owner BLOB NOT NULL,"
    "  n_entries INTEGER NOT NULL, bl_tx_id INTEGER NOT NULL, bl_root BLOB NOT NULL,"
    "  prev_alh BLOB NOT NULL, eh BLOB, alh BLOB, index_root BLOB);"
    /* Keyed by (tx_id, key), not (tx_id, idx) as in the plan: finalizing then
       sets idx in place instead of deleting and reinserting every entry
       (plan-changes item 14). idx is the insertion position until the
       transaction is finalized, then its position in key order. */
    "CREATE TABLE main._immu_entries ("
    "  tx_id INTEGER NOT NULL REFERENCES _immu_tx(tx_id), key BLOB NOT NULL,"
    "  idx INTEGER NOT NULL, md BLOB, value BLOB NOT NULL, hvalue BLOB NOT NULL,"
    "  table_id INTEGER, PRIMARY KEY (tx_id, key)) WITHOUT ROWID;"
    "CREATE INDEX main._immu_entries_key ON _immu_entries (key, tx_id);"
    "CREATE TABLE main._immu_nodes ("
    "  level INTEGER NOT NULL, idx INTEGER NOT NULL, hash BLOB NOT NULL,"
    "  PRIMARY KEY (level, idx)) WITHOUT ROWID;"
    "CREATE TABLE main._immu_states ("
    "  tx_id INTEGER PRIMARY KEY, alh BLOB NOT NULL, signature BLOB, anchor TEXT);"
    /* Current-value index (src/immu_index.c): the shadow tables updated in
       place, one row per chunk of the tree; empty while the index is off.
       _immu_index_deep holds chunks below 56 bits of shared prefix, which
       only constructed key sets reach. */
    "CREATE TABLE main._immu_index (id INTEGER PRIMARY KEY, data BLOB NOT NULL);"
    "CREATE TABLE main._immu_index_deep (path BLOB NOT NULL PRIMARY KEY, data BLOB NOT NULL) WITHOUT ROWID;",
    /* _immu_tx: update and delete while alh IS NULL (setting eh, alh and
       index_root once is the last such update). */
    "CREATE TRIGGER main._immu_tx_bu BEFORE UPDATE ON _immu_tx WHEN OLD.alh IS NOT NULL BEGIN"
    "  SELECT RAISE(ABORT, 'immu: _immu_tx rows are immutable once finalized'); END;"
    "CREATE TRIGGER main._immu_tx_bd BEFORE DELETE ON _immu_tx WHEN OLD.alh IS NOT NULL BEGIN"
    "  SELECT RAISE(ABORT, 'immu: _immu_tx rows are immutable once finalized'); END;"
    /* _immu_entries: update and delete while the owning transaction is not
       finalized. */
    "CREATE TRIGGER main._immu_entries_bu BEFORE UPDATE ON _immu_entries"
    "  WHEN (SELECT alh FROM _immu_tx WHERE tx_id = OLD.tx_id) IS NOT NULL"
    "    OR NEW.tx_id IS NOT OLD.tx_id BEGIN"
    "  SELECT RAISE(ABORT, 'immu: entries of a finalized transaction are immutable'); END;"
    "CREATE TRIGGER main._immu_entries_bd BEFORE DELETE ON _immu_entries"
    "  WHEN (SELECT alh FROM _immu_tx WHERE tx_id = OLD.tx_id) IS NOT NULL BEGIN"
    "  SELECT RAISE(ABORT, 'immu: entries of a finalized transaction are immutable'); END;"
    /* _immu_columns: only setting to_tx once. */
    "CREATE TRIGGER main._immu_columns_bu BEFORE UPDATE ON _immu_columns"
    "  WHEN OLD.to_tx IS NOT NULL OR NEW.to_tx IS NULL"
    "    OR NEW.table_id IS NOT OLD.table_id OR NEW.col_id IS NOT OLD.col_id"
    "    OR NEW.from_tx IS NOT OLD.from_tx OR NEW.name IS NOT OLD.name"
    "    OR NEW.type IS NOT OLD.type OR NEW.max_len IS NOT OLD.max_len"
    "    OR NEW.nullable IS NOT OLD.nullable OR NEW.pk_pos IS NOT OLD.pk_pos"
    "    OR NEW.dropped IS NOT OLD.dropped BEGIN"
    "  SELECT RAISE(ABORT, 'immu: _immu_columns only allows setting to_tx once'); END;"
    "CREATE TRIGGER main._immu_columns_bd BEFORE DELETE ON _immu_columns BEGIN"
    "  SELECT RAISE(ABORT, 'immu: _immu_columns rows cannot be deleted'); END;",
    /* _immu_tables: only the name may change. */
    /* _immu_tables: the name may change; disabled_tx is set once; the
       backfill cursor only moves forward or ends (NULL). */
    "CREATE TRIGGER main._immu_tables_bu BEFORE UPDATE ON _immu_tables"
    "  WHEN NEW.table_id IS NOT OLD.table_id OR NEW.mode IS NOT OLD.mode"
    "    OR NEW.enabled_tx IS NOT OLD.enabled_tx OR NEW.options IS NOT OLD.options"
    "    OR (NEW.disabled_tx IS NOT OLD.disabled_tx AND OLD.disabled_tx IS NOT NULL)"
    "    OR (NEW.backfill_after IS NOT OLD.backfill_after AND (OLD.backfill_after IS NULL"
    "        OR (NEW.backfill_after IS NOT NULL AND NEW.backfill_after <= OLD.backfill_after))) BEGIN"
    "  SELECT RAISE(ABORT, 'immu: _immu_tables only allows renaming'); END;"
    "CREATE TRIGGER main._immu_tables_bd BEFORE DELETE ON _immu_tables BEGIN"
    "  SELECT RAISE(ABORT, 'immu: _immu_tables rows cannot be deleted'); END;"
    /* _immu_nodes: never updated. */
    "CREATE TRIGGER main._immu_nodes_bu BEFORE UPDATE ON _immu_nodes BEGIN"
    "  SELECT RAISE(ABORT, 'immu: _immu_nodes is append-only'); END;"
    "CREATE TRIGGER main._immu_nodes_bd BEFORE DELETE ON _immu_nodes BEGIN"
    "  SELECT RAISE(ABORT, 'immu: _immu_nodes is append-only'); END;"
    /* _immu_states: setting anchor once. */
    "CREATE TRIGGER main._immu_states_bu BEFORE UPDATE ON _immu_states"
    "  WHEN OLD.anchor IS NOT NULL OR NEW.tx_id IS NOT OLD.tx_id OR NEW.alh IS NOT OLD.alh"
    "    OR NEW.signature IS NOT OLD.signature BEGIN"
    "  SELECT RAISE(ABORT, 'immu: _immu_states only allows setting anchor once'); END;"
    "CREATE TRIGGER main._immu_states_bd BEFORE DELETE ON _immu_states BEGIN"
    "  SELECT RAISE(ABORT, 'immu: _immu_states rows cannot be deleted'); END;"
    /* _immu_meta: only the frozen flag may be set and cleared. */
    "CREATE TRIGGER main._immu_meta_bu BEFORE UPDATE ON _immu_meta"
    "  WHEN NOT (OLD.key = NEW.key AND OLD.key IN ('frozen', 'frozen_reason', 'frozen_at', 'catalog_version')) BEGIN"
    "  SELECT RAISE(ABORT, 'immu: _immu_meta only allows changing the frozen flag'); END;"
    "CREATE TRIGGER main._immu_meta_bd BEFORE DELETE ON _immu_meta BEGIN"
    "  SELECT RAISE(ABORT, 'immu: _immu_meta rows cannot be deleted'); END;",
    /* catalog_version: a new random value on every catalog or limit change;
       it invalidates the per-connection catalog cache. */
    "CREATE TRIGGER main._immu_tables_cv_ai AFTER INSERT ON _immu_tables BEGIN"
    "  UPDATE _immu_meta SET value = random() WHERE key = 'catalog_version'; END;"
    "CREATE TRIGGER main._immu_tables_cv_au AFTER UPDATE ON _immu_tables BEGIN"
    "  UPDATE _immu_meta SET value = random() WHERE key = 'catalog_version'; END;"
    "CREATE TRIGGER main._immu_columns_cv_ai AFTER INSERT ON _immu_columns BEGIN"
    "  UPDATE _immu_meta SET value = random() WHERE key = 'catalog_version'; END;"
    "CREATE TRIGGER main._immu_columns_cv_au AFTER UPDATE ON _immu_columns BEGIN"
    "  UPDATE _immu_meta SET value = random() WHERE key = 'catalog_version'; END;"
    "CREATE TRIGGER main._immu_meta_cv_ai AFTER INSERT ON _immu_meta"
    "  WHEN NEW.key NOT IN ('frozen', 'frozen_reason', 'frozen_at', 'catalog_version') BEGIN"
    "  UPDATE _immu_meta SET value = random() WHERE key = 'catalog_version'; END;"
    "CREATE TRIGGER main._immu_meta_cv_au AFTER UPDATE ON _immu_meta"
    "  WHEN NEW.key NOT IN ('frozen', 'frozen_reason', 'frozen_at', 'catalog_version') BEGIN"
    "  UPDATE _immu_meta SET value = random() WHERE key = 'catalog_version'; END;",
    0};

/* _immu_meta_bu once immu_group_commit('on') was called on the file: the
   switch may be changed too. A file that never used group commit keeps the
   trigger above, byte for byte. */
#define META_BU_GC_SQL                                                                                    \
  "CREATE TRIGGER main._immu_meta_bu BEFORE UPDATE ON _immu_meta"                                         \
  "  WHEN NOT (OLD.key = NEW.key AND OLD.key IN ('frozen', 'frozen_reason', 'frozen_at', 'catalog_version'," \
  " 'deferred_flush')) BEGIN"                                                                             \
  "  SELECT RAISE(ABORT, 'immu: _immu_meta only allows changing the frozen flag and the group-commit switch'); END;"

static int is_initialized(immu_conn *cs) {
  sqlite3_int64 n = 0;
  return query_int(cs, &n,
                   "SELECT count(*) FROM main.sqlite_schema WHERE type = 'table' AND name = '_immu_meta'",
                   0) == SQLITE_ROW &&
         n > 0;
}

/* immu_init(db_name [, options]): create the shadow tables in one
   savepoint; 1 when created, 0 when the file is already initialised with
   this name. Options: a JSON object; the only key is "index" (true/false),
   which turns on the current-value index from transaction 1. Unknown keys
   and other values are rejected. */
static void fn_init(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  const char *name = (const char *)sqlite3_value_text(argv[0]);
  int rc, i, index = 0, index_given = 0;
  if (argc < 1 || argc > 2 || sqlite3_value_type(argv[0]) != SQLITE_TEXT || !name || !*name ||
      sqlite3_value_bytes(argv[0]) > 128) {
    sqlite3_result_error(ctx, "immu: immu_init(db_name [, options]) needs a database name of 1 to 128 bytes (immudb's limit)", -1);
    return;
  }
  {
    sqlite3_int64 utf8 = 0;
    if (query_int_dyn(db, &utf8, "SELECT encoding = 'UTF-8' FROM pragma_encoding") != SQLITE_ROW || !utf8) {
      sqlite3_result_error(ctx, "immu: immu_init needs a UTF-8 database (PRAGMA encoding); keys are ordered by their UTF-8 bytes", -1);
      return;
    }
  }
  if (argc == 2 && sqlite3_value_type(argv[1]) != SQLITE_NULL) {
    const char *opts = (const char *)sqlite3_value_text(argv[1]);
    sqlite3_stmt *st;
    sqlite3_int64 isobj = 0;
    const char *bad = 0;
    if (!opts || query_int(cs, &isobj, "SELECT json_valid(?1) AND json_type(?1) = 'object'", "t", opts) != SQLITE_ROW ||
        !isobj) {
      sqlite3_result_error(ctx, "immu: immu_init options must be a JSON object", -1);
      return;
    }
    if (sqlite3_prepare_v2(db, "SELECT key, type FROM json_each(?1)", -1, &st, 0) != SQLITE_OK) {
      sqlite3_result_error(ctx, sqlite3_errmsg(db), -1);
      return;
    }
    sqlite3_bind_text(st, 1, opts, -1, SQLITE_TRANSIENT);
    while (!bad && sqlite3_step(st) == SQLITE_ROW) {
      const char *k = (const char *)sqlite3_column_text(st, 0), *t = (const char *)sqlite3_column_text(st, 1);
      if (!k || strcmp(k, "index")) bad = "immu: immu_init: unknown option (only \"index\")";
      else if (t && !strcmp(t, "true")) index = index_given = 1;
      else if (t && !strcmp(t, "false")) index = 0, index_given = 1;
      else bad = "immu: immu_init: option \"index\" must be true or false";
    }
    sqlite3_finalize(st);
    if (bad) {
      sqlite3_result_error(ctx, bad, -1);
      return;
    }
  }
  /* Idempotent (decisions phase5.md §6): apps run setup at every start. The
     same name returns 0 and changes nothing; another name, or an explicit
     index option that differs from the file, fails. */
  if (is_initialized(cs)) {
    sqlite3_stmt *st;
    char *msg = 0;
    if (stmt_get(cs, "SELECT value FROM main._immu_meta WHERE key = 'db_name'", &st) != SQLITE_OK) {
      sqlite3_result_error(ctx, sqlite3_errmsg(db), -1);
      return;
    }
    if (sqlite3_step(st) == SQLITE_ROW) {
      const char *have = (const char *)sqlite3_column_text(st, 0);
      if (!have || strcmp(have, name))
        msg = sqlite3_mprintf("immu: already initialised as '%s'; the name is part of every signed state and cannot"
                              " change (call SELECT immu_init('%q'))",
                              have ? have : "", have ? have : "");
    } else {
      msg = sqlite3_mprintf("immu: _immu_meta has no db_name; the file is damaged (SELECT * FROM immu_audit)");
    }
    stmt_put(cs, st);
    if (!msg && index_given && (meta_int(cs, "index", 0) == 1) != index)
      msg = sqlite3_mprintf(index ? "immu: already initialised without the current-value index; turn it on with"
                                    " SELECT immu_index_enable()"
                                  : "immu: already initialised with the current-value index, which cannot be turned"
                                    " off (v1); drop the option");
    if (msg) {
      sqlite3_result_error(ctx, msg, -1);
      sqlite3_free(msg);
    } else {
      sqlite3_result_int(ctx, 0);
    }
    return;
  }
  rc = sqlite3_exec(db, "SAVEPOINT immu_init", 0, 0, 0);
  for (i = 0; rc == SQLITE_OK && SCHEMA_SQL[i]; i++) rc = sqlite3_exec(db, SCHEMA_SQL[i], 0, 0, 0);
  if (rc == SQLITE_OK)
    rc = exec_args(cs,
                   "INSERT INTO main._immu_meta (key, value) VALUES"
                   " ('format_version', ?1), ('db_name', ?2), ('sql_db_id', 1),"
                   " ('max_entries', ?3), ('max_key_len', ?4), ('max_value_len', ?5),"
                   " ('frozen', 0), ('frozen_reason', ''), ('frozen_at', 0), ('catalog_version', random())",
                   "itiii", (sqlite3_int64)IMMU_FORMAT_VERSION, name,
                   (sqlite3_int64)IMMU_DEFAULT_MAX_ENTRIES, (sqlite3_int64)IMMU_DEFAULT_MAX_KEY_LEN,
                   (sqlite3_int64)IMMU_DEFAULT_MAX_VALUE_LEN);
  if (rc == SQLITE_OK && index)
    rc = exec_args(cs, "INSERT INTO main._immu_meta (key, value) VALUES ('index', 1), ('index_from_tx', 1)", 0);
  if (rc != SQLITE_OK) {
    sqlite3_result_error(ctx, sqlite3_errmsg(db), -1);
    sqlite3_exec(db, "ROLLBACK TO immu_init; RELEASE immu_init", 0, 0, 0);
    return;
  }
  sqlite3_exec(db, "RELEASE immu_init", 0, 0, 0);
  sqlite3_result_int(ctx, 1);
}

/* ---- tree over Alh, stored as complete subtrees in _immu_nodes ---------------- */

static void node_combine(const uint8_t l[IMMU_HASH_SIZE], const uint8_t r[IMMU_HASH_SIZE],
                         uint8_t out[IMMU_HASH_SIZE]) {
  uint8_t b[1 + 2 * IMMU_HASH_SIZE];
  b[0] = 0x01;
  memcpy(b + 1, l, IMMU_HASH_SIZE);
  memcpy(b + 1 + IMMU_HASH_SIZE, r, IMMU_HASH_SIZE);
  immu_sha256(b, sizeof b, out);
}

static int node_get(immu_conn *cs, int level, sqlite3_int64 idx, uint8_t out[IMMU_HASH_SIZE]) {
  sqlite3_stmt *st;
  int rc = stmt_get(cs, "SELECT hash FROM main._immu_nodes WHERE level = ?1 AND idx = ?2", &st);
  if (rc != SQLITE_OK) return rc;
  sqlite3_bind_int(st, 1, level);
  sqlite3_bind_int64(st, 2, idx);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW && sqlite3_column_bytes(st, 0) == IMMU_HASH_SIZE) {
    memcpy(out, sqlite3_column_blob(st, 0), IMMU_HASH_SIZE);
    rc = SQLITE_OK;
  } else if (rc == SQLITE_ROW || rc == SQLITE_DONE) {
    rc = SQLITE_CORRUPT; /* a node the tree must have is missing or malformed */
  }
  stmt_put(cs, st);
  return rc;
}

/* Root over leaves 0..n-1 (Alh of transactions 1..n); 32 zero bytes for n 0. */
static int tree_root(immu_conn *cs, sqlite3_int64 n, uint8_t out[IMMU_HASH_SIZE]) {
  uint8_t acc[IMMU_HASH_SIZE], node[IMMU_HASH_SIZE];
  int level, have = 0, rc;
  if (n == 0) {
    memset(out, 0, IMMU_HASH_SIZE);
    return SQLITE_OK;
  }
  for (level = 0; level < 63; level++) {
    if (!(((uint64_t)n >> level) & 1)) continue;
    rc = node_get(cs, level, (sqlite3_int64)(((uint64_t)n >> level) - 1), node);
    if (rc != SQLITE_OK) return rc;
    if (!have) {
      memcpy(acc, node, IMMU_HASH_SIZE);
      have = 1;
    } else {
      node_combine(node, acc, acc);
    }
  }
  memcpy(out, acc, IMMU_HASH_SIZE);
  return SQLITE_OK;
}

/* Append leaf idx (= tx_id - 1) and every subtree it completes. */
static int tree_append(immu_conn *cs, sqlite3_int64 idx, const uint8_t alh[IMMU_HASH_SIZE]) {
  uint8_t cur[IMMU_HASH_SIZE], left[IMMU_HASH_SIZE], b[1 + IMMU_HASH_SIZE];
  int level = 0, rc;
  b[0] = 0x00;
  memcpy(b + 1, alh, IMMU_HASH_SIZE);
  immu_sha256(b, sizeof b, cur);
  for (;;) {
    rc = exec_args(cs, "INSERT INTO main._immu_nodes (level, idx, hash) VALUES (?1, ?2, ?3)", "iib",
                   (sqlite3_int64)level, idx, cur, IMMU_HASH_SIZE);
    if (rc != SQLITE_OK || !(idx & 1)) return rc;
    rc = node_get(cs, level, idx - 1, left);
    if (rc != SQLITE_OK) return rc;
    node_combine(left, cur, cur);
    idx >>= 1;
    level++;
  }
}

/* ---- current-value index (src/immu_index.c) --------------------------------- */

#include "immu_index.c"

/* ---- transactions ---------------------------------------------------------- */

/* A computed header with storage for its metadata (h.md points into md:
   never copy this struct). has_root: the header carries the index root. */
typedef struct {
  immu_tx_header h;
  uint8_t md[IMMU_INDEX_MD_LEN];
  int has_root;
  uint8_t root[IMMU_HASH_SIZE];
} tx_hdr;

#define PM_TX 4
#define PM_RANGE 96
struct proof_memo {
  int ntx, nrange, next_tx;
  struct {
    sqlite3_int64 tx;
    tx_hdr h;
    uint8_t alh[IMMU_HASH_SIZE];
    int has_ents;
    buf ents; /* the Tx message's entries (field 2 each), if has_ents */
  } tx[PM_TX];
  struct {
    uint64_t a, b;
    uint8_t h[IMMU_HASH_SIZE];
  } range[PM_RANGE];
  sqlite3_stmt *pin;
};

static int stmt_get(immu_conn *cs, const char *sql, sqlite3_stmt **st);
static void stmt_put(immu_conn *cs, sqlite3_stmt *st);
static void buf_free(buf *b);

/* Starts the memo and pins one read transaction for the whole call: in
   autocommit mode each statement would otherwise open and close its own (the
   calling SELECT reads no table), so a commit by another connection could
   land between two reads of one proof, and every statement pays for the WAL
   read lock. A stepped, unreset statement keeps the read transaction open. */
static void pm_begin(immu_conn *cs, struct proof_memo *pm) {
  int i;
  pm->ntx = pm->nrange = pm->next_tx = 0;
  for (i = 0; i < PM_TX; i++) pm->tx[i].has_ents = 0;
  pm->pin = 0;
  if (stmt_get(cs, "SELECT 1 FROM main._immu_meta", &pm->pin) == SQLITE_OK && sqlite3_step(pm->pin) != SQLITE_ROW) {
    stmt_put(cs, pm->pin);
    pm->pin = 0;
  }
  cs->pm = pm;
}

static void pm_end(immu_conn *cs) {
  struct proof_memo *pm = cs->pm;
  int i;
  if (!pm) return;
  for (i = 0; i < pm->ntx; i++)
    if (pm->tx[i].has_ents) buf_free(&pm->tx[i].ents);
  if (pm->pin) stmt_put(cs, pm->pin);
  cs->pm = 0;
}

static void tx_hdr_copy(tx_hdr *dst, const tx_hdr *src) {
  *dst = *src;
  if (dst->h.md) dst->h.md = dst->md; /* h.md points into md */
}

/* Compute the header of transaction tx from its committed entries in key order
   (the order finalizing assigns). Used by finalizing and, for a transaction
   not finalized yet, by publication. With the index on, the metadata carries
   the root: the stored index_root once finalized, else (only the last
   transaction, from index_from_tx on) the current tree root, which is the
   root after that transaction because the next transaction finalizes it
   before touching the tree. Returns SQLITE_OK or an error code.
   With key: also the position of that entry (0 if absent) and its audit
   path in Eh (path holds 64 hashes, *path_len gets their count). Results
   are memoized while a publication call runs (cs->pm). */
static int tx_compute_ex(immu_conn *cs, sqlite3_int64 tx, tx_hdr *th, uint8_t alh[IMMU_HASH_SIZE], const buf *key,
                         sqlite3_int64 *pos, uint8_t (*path)[IMMU_HASH_SIZE], size_t *path_len, int want_ents);
static void pb_bytes(buf *b, int field, const void *p, size_t n);
static void pb_uint(buf *b, int field, uint64_t v);
static void pb_msg(buf *b, int field, buf *m);
static int pb_kv_metadata(buf *b, int field, const unsigned char *md, int md_len);

static int tx_compute(immu_conn *cs, sqlite3_int64 tx, tx_hdr *th, uint8_t alh[IMMU_HASH_SIZE]) {
  int i;
  if (cs && cs->pm)
    for (i = 0; i < cs->pm->ntx; i++)
      if (cs->pm->tx[i].tx == tx) {
        tx_hdr_copy(th, &cs->pm->tx[i].h);
        memcpy(alh, cs->pm->tx[i].alh, IMMU_HASH_SIZE);
        return SQLITE_OK;
      }
  return tx_compute_ex(cs, tx, th, alh, 0, 0, 0, 0, 0);
}

static int tx_compute_ex(immu_conn *cs, sqlite3_int64 tx, tx_hdr *th, uint8_t alh[IMMU_HASH_SIZE], const buf *key,
                         sqlite3_int64 *pos, uint8_t (*path)[IMMU_HASH_SIZE], size_t *path_len, int want_ents) {
  buf ents = {0, 0, 0, 0};
  sqlite3_stmt *st;
  uint8_t(*digests)[IMMU_HASH_SIZE] = 0, (*scratch)[IMMU_HASH_SIZE] = 0;
  sqlite3_int64 n = 0, i = 0, at = 0;
  immu_tx_header *h = &th->h;
  int rc, unfinal = 0;

  memset(th, 0, sizeof *th);
  rc = stmt_get(cs, "SELECT ts, n_entries, bl_tx_id, bl_root, prev_alh, index_root, alh IS NULL FROM main._immu_tx WHERE tx_id = ?1", &st);
  if (rc != SQLITE_OK) return rc;
  sqlite3_bind_int64(st, 1, tx);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) {
    h->id = (uint64_t)tx;
    h->ts = sqlite3_column_int64(st, 0);
    n = sqlite3_column_int64(st, 1);
    h->bl_tx_id = (uint64_t)sqlite3_column_int64(st, 2);
    if (sqlite3_column_bytes(st, 3) != IMMU_HASH_SIZE || sqlite3_column_bytes(st, 4) != IMMU_HASH_SIZE)
      rc = SQLITE_CORRUPT;
    else {
      memcpy(h->bl_root, sqlite3_column_blob(st, 3), IMMU_HASH_SIZE);
      memcpy(h->prev_alh, sqlite3_column_blob(st, 4), IMMU_HASH_SIZE);
      rc = SQLITE_OK;
      if (sqlite3_column_type(st, 5) != SQLITE_NULL) {
        if (sqlite3_column_bytes(st, 5) != IMMU_HASH_SIZE) rc = SQLITE_CORRUPT;
        else {
          memcpy(th->root, sqlite3_column_blob(st, 5), IMMU_HASH_SIZE);
          th->has_root = 1;
        }
      }
      unfinal = sqlite3_column_int(st, 6);
    }
  } else if (rc == SQLITE_DONE) {
    rc = SQLITE_NOTFOUND;
  }
  stmt_put(cs, st);
  if (rc != SQLITE_OK) return rc;
  if (n < 1 || n > 0xffffffffLL || h->bl_tx_id != (uint64_t)tx - 1) return SQLITE_CORRUPT;
  h->version = 1;
  h->nentries = (uint32_t)n;
  if (unfinal && !th->has_root) {
    sqlite3_int64 from = 0;
    rc = query_int(cs, &from, "SELECT value FROM main._immu_meta WHERE key = 'index_from_tx'", 0);
    if (rc == SQLITE_ROW && from >= 1 && tx >= from) {
      if ((rc = index_root(cs, th->root)) != SQLITE_OK) return rc;
      th->has_root = 1;
    } else if (rc != SQLITE_ROW && rc != SQLITE_DONE) {
      return rc;
    }
  }
  if (th->has_root) {
    immu_index_md(th->root, th->md);
    h->md = th->md;
    h->md_len = IMMU_INDEX_MD_LEN;
  }

  digests = sqlite3_malloc64((sqlite3_uint64)n * IMMU_HASH_SIZE);
  scratch = sqlite3_malloc64((sqlite3_uint64)n * IMMU_HASH_SIZE);
  if (!digests || !scratch) {
    rc = SQLITE_NOMEM;
    goto done;
  }
  want_ents = want_ents && cs->pm;
  rc = want_ents ? stmt_get(cs,
                            "SELECT key, md, hvalue, length(value) FROM main._immu_entries"
                            " WHERE tx_id = CAST(?1 AS INTEGER) ORDER BY key",
                            &st)
                 : stmt_get(cs, "SELECT key, md, hvalue FROM main._immu_entries WHERE tx_id = CAST(?1 AS INTEGER) ORDER BY key",
                            &st);
  if (rc != SQLITE_OK) goto done;
  sqlite3_bind_int64(st, 1, tx);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    if (i >= n || sqlite3_column_bytes(st, 2) != IMMU_HASH_SIZE ||
        !immu_entry_digest(sqlite3_column_blob(st, 1), (size_t)sqlite3_column_bytes(st, 1),
                           sqlite3_column_blob(st, 0), (size_t)sqlite3_column_bytes(st, 0),
                           sqlite3_column_blob(st, 2), digests[i])) {
      rc = SQLITE_CORRUPT;
      break;
    }
    if (want_ents) { /* the Tx message's entry: key, hValue, vLen, metadata (pb_tx) */
      buf e = {0, 0, 0, 0};
      pb_bytes(&e, 1, sqlite3_column_blob(st, 0), (size_t)sqlite3_column_bytes(st, 0));
      pb_bytes(&e, 2, sqlite3_column_blob(st, 2), (size_t)sqlite3_column_bytes(st, 2));
      pb_uint(&e, 3, (uint64_t)sqlite3_column_int64(st, 3));
      if (pb_kv_metadata(&e, 4, sqlite3_column_blob(st, 1), sqlite3_column_bytes(st, 1)) != SQLITE_OK) {
        buf_free(&e);
        rc = SQLITE_CORRUPT;
        break;
      }
      pb_msg(&ents, 2, &e);
    }
    if (key && (size_t)sqlite3_column_bytes(st, 0) == key->n && memcmp(sqlite3_column_blob(st, 0), key->p, key->n) == 0)
      at = i;
    i++;
  }
  stmt_put(cs, st);
  if (rc == SQLITE_DONE) rc = i == n ? SQLITE_OK : SQLITE_CORRUPT;
  if (rc != SQLITE_OK) goto done;
  if (key) {
    immu_tree_root_path((const uint8_t(*)[IMMU_HASH_SIZE])digests, (size_t)n, (size_t)at, scratch, h->eh, path,
                        path_len);
    *pos = at;
  } else {
    immu_tree_root((const uint8_t(*)[IMMU_HASH_SIZE])digests, (size_t)n, scratch, h->eh);
  }
  if (!immu_tx_alh(h, alh)) rc = SQLITE_CORRUPT;
  if (rc == SQLITE_OK && want_ents && ents.oom) rc = SQLITE_NOMEM;
  if (rc == SQLITE_OK && cs->pm) {
    struct proof_memo *pm = cs->pm;
    int slot = pm->ntx < PM_TX ? pm->ntx++ : (pm->next_tx++ % PM_TX);
    if (pm->tx[slot].has_ents) buf_free(&pm->tx[slot].ents); /* evicted */
    pm->tx[slot].tx = tx;
    tx_hdr_copy(&pm->tx[slot].h, th);
    memcpy(pm->tx[slot].alh, alh, IMMU_HASH_SIZE);
    pm->tx[slot].has_ents = want_ents;
    if (want_ents) {
      pm->tx[slot].ents = ents;
      memset(&ents, 0, sizeof ents);
    }
  }
done:
  buf_free(&ents);
  sqlite3_free(digests);
  sqlite3_free(scratch);
  return rc;
}

/* Finalize a committed transaction: renumber entries in key order, store Eh
   and Alh, append its leaf. A cache step: the values follow from the entries.
   No-op if already finalized. */
static int tx_finalize(immu_conn *cs, sqlite3_int64 tx) {
  tx_hdr h;
  uint8_t alh[IMMU_HASH_SIZE];
  sqlite3_int64 done = 0;
  int rc = query_int(cs, &done, "SELECT alh IS NOT NULL FROM main._immu_tx WHERE tx_id = ?1", "i", tx);
  if (rc != SQLITE_ROW) return rc == SQLITE_DONE ? SQLITE_CORRUPT : rc;
  if (done) return SQLITE_OK;
  /* One pass, touching only entries whose position changes (none when the
     rows were written in key order). */
  rc = exec_args(cs,
                 "UPDATE main._immu_entries SET idx = r.pos FROM"
                 " (SELECT key AS k, row_number() OVER (ORDER BY key) - 1 AS pos"
                 "  FROM main._immu_entries WHERE tx_id = CAST(?1 AS INTEGER)) AS r"
                 " WHERE _immu_entries.tx_id = CAST(?1 AS INTEGER) AND _immu_entries.key = r.k"
                 "   AND _immu_entries.idx IS NOT r.pos",
                 "i", tx);
  if (rc == SQLITE_OK) rc = tx_compute(cs, tx, &h, alh);
  if (rc == SQLITE_OK)
    rc = exec_args(cs, "UPDATE main._immu_tx SET eh = ?2, alh = ?3, index_root = ?4 WHERE tx_id = ?1", "ibbb", tx,
                   h.h.eh, IMMU_HASH_SIZE, alh, IMMU_HASH_SIZE, h.has_root ? h.root : 0, IMMU_HASH_SIZE);
  if (rc == SQLITE_OK) rc = tree_append(cs, tx - 1, alh);
  return rc;
}

static unsigned int data_version(sqlite3 *db) {
  unsigned int v = 0;
  sqlite3_file_control(db, "main", SQLITE_FCNTL_DATA_VERSION, &v);
  return v;
}

/* Make sure the current SQLite transaction has its _immu_tx row (plan,
   "Transaction boundary"). Returns SQLITE_OK with cs->cur_tx set. */
static int ensure_tx(sqlite3 *db, immu_conn *cs, sqlite3_int64 *n_entries) {
  unsigned int dv = data_version(db);
  sqlite3_int64 next = 0, prev;
  uint8_t prev_alh[IMMU_HASH_SIZE], bl_root[IMMU_HASH_SIZE];
  int64_t ts;
  int rc;

  if (cs->have_tx && cs->dv == dv) {
    /* Same data version: still the same SQLite transaction, if its row
       survived ROLLBACK TO and failed statements. */
    rc = query_int(cs, n_entries,
                   "SELECT n_entries FROM main._immu_tx WHERE tx_id = ?1 AND owner = ?2 AND alh IS NULL", "ib",
                   cs->cur_tx, cs->owner, (int)sizeof cs->owner);
    if (rc == SQLITE_ROW) return SQLITE_OK;
    if (rc != SQLITE_DONE) return rc;
  }
  /* First change in this SQLite transaction, or its row was rolled back. */
  rc = query_int(cs, &next, "SELECT coalesce(max(tx_id), 0) + 1 FROM main._immu_tx", 0);
  if (rc != SQLITE_ROW) return rc;
  prev = next - 1;
  if (prev > 0) {
    rc = tx_finalize(cs, prev); /* committed by definition: visible to this writer */
    if (rc != SQLITE_OK) return rc;
    rc = query_hash(cs, prev_alh, "SELECT alh FROM main._immu_tx WHERE tx_id = ?1", prev);
    if (rc != SQLITE_ROW) return rc == SQLITE_DONE ? SQLITE_CORRUPT : rc;
  } else {
    immu_genesis_prev_alh(prev_alh);
  }
  rc = tree_root(cs, prev, bl_root);
  if (rc != SQLITE_OK) return rc;
  ts = cs->clock ? cs->clock(cs->clock_ctx) : (int64_t)time(0);
  rc = exec_args(cs,
                 "INSERT INTO main._immu_tx (tx_id, ts, owner, n_entries, bl_tx_id, bl_root, prev_alh)"
                 " VALUES (?1, ?2, ?3, 0, ?4, ?5, ?6)",
                 "iibibb", next, (sqlite3_int64)ts, cs->owner, (int)sizeof cs->owner, prev, bl_root,
                 IMMU_HASH_SIZE, prev_alh, IMMU_HASH_SIZE);
  if (rc != SQLITE_OK) return rc;
  cs->cur_tx = next;
  cs->dv = dv;
  cs->have_tx = 1;
  *n_entries = 0;
  return SQLITE_OK;
}

/* ---- row encoding (immudb SQL engine, pinned by tests/vectors) ------------------ */

enum { T_INTEGER = 1, T_FLOAT, T_VARCHAR, T_BLOB };

typedef struct {
  sqlite3_int64 col_id;
  int type;
  sqlite3_int64 max_len; /* 0 = none */
  int nullable;
  int pk_pos;            /* -1 if not a key column */
  char *name;            /* current column name (sqlite3_malloc) */
} col_def;

struct table_def {
  sqlite3_int64 table_id;
  int versioned;
  int ncols, npk;
  col_def *cols;         /* current columns in col_id order */
  char *name;            /* SQLite table name in main */
  sqlite3_stmt *row_stmt; /* SELECT columns FROM main.<name> WHERE key (P1) */
};

static void table_def_free(struct table_def *t) {
  int i;
  if (t->cols)
    for (i = 0; i < t->ncols; i++) sqlite3_free(t->cols[i].name);
  sqlite3_free(t->cols);
  sqlite3_free(t->name);
  sqlite3_finalize(t->row_stmt);
  memset(t, 0, sizeof *t);
}

static int type_code(const char *t) {
  if (!t) return 0;
  if (!strcmp(t, "INTEGER")) return T_INTEGER;
  if (!strcmp(t, "FLOAT")) return T_FLOAT;
  if (!strcmp(t, "VARCHAR")) return T_VARCHAR;
  if (!strcmp(t, "BLOB")) return T_BLOB;
  return 0;
}

/* Check one value against its column; on success returns NULL. */
static const char *check_value(const col_def *c, sqlite3_value *v) {
  int t = sqlite3_value_type(v);
  if (t == SQLITE_NULL) return c->nullable && c->pk_pos < 0 ? 0 : "NULL in a NOT NULL or key column";
  switch (c->type) {
    case T_INTEGER: return t == SQLITE_INTEGER ? 0 : "INTEGER column holds a non-integer";
    case T_FLOAT:
      if (t == SQLITE_INTEGER) {
        sqlite3_int64 n = sqlite3_value_int64(v);
        double d = (double)n;
        if (d >= 9223372036854775808.0 || (sqlite3_int64)d != n) return "FLOAT column holds an integer that a float cannot hold exactly";
        return 0;
      }
      return t == SQLITE_FLOAT ? 0 : "FLOAT column holds a non-number";
    case T_VARCHAR:
      if (t != SQLITE_TEXT) return "VARCHAR column holds a non-text value";
      if (c->max_len > 0 && sqlite3_value_bytes(v) > c->max_len) return "text longer than the column's maximum length";
      return 0;
    case T_BLOB:
      if (t != SQLITE_BLOB) return "BLOB column holds a non-blob";
      if (c->max_len > 0 && sqlite3_value_bytes(v) > c->max_len) return "blob longer than the column's maximum length";
      return 0;
  }
  return "unknown column type";
}

static void put_value_bytes(buf *b, const col_def *c, sqlite3_value *v) {
  switch (c->type) {
    case T_INTEGER: buf_u32(b, 8); buf_u64(b, (uint64_t)sqlite3_value_int64(v)); break;
    case T_FLOAT: {
      double d = sqlite3_value_double(v);
      uint64_t bits;
      memcpy(&bits, &d, 8);
      buf_u32(b, 8);
      buf_u64(b, bits);
      break;
    }
    default: {
      int n = sqlite3_value_bytes(v);
      const void *p = c->type == T_VARCHAR ? (const void *)sqlite3_value_text(v) : sqlite3_value_blob(v);
      buf_u32(b, (uint32_t)n);
      buf_put(b, p, (size_t)n);
    }
  }
}

/* Sortable key encoding of one primary-key value. */
static const char *put_key_value(buf *b, const col_def *c, sqlite3_value *v) {
  buf_u8(b, 0x80);
  if (c->type == T_INTEGER) {
    buf_u64(b, (uint64_t)sqlite3_value_int64(v) ^ ((uint64_t)1 << 63));
    return 0;
  }
  if (c->type == T_VARCHAR) {
    int n = sqlite3_value_bytes(v);
    if (c->max_len <= 0) return "VARCHAR key column without a maximum length";
    buf_put(b, sqlite3_value_text(v), (size_t)n);
    while (n++ < c->max_len) buf_u8(b, 0);
    buf_u32(b, (uint32_t)sqlite3_value_bytes(v));
    return 0;
  }
  return "key column type not supported (INTEGER and VARCHAR only)";
}

/* Values are equal in type and bytes (the key argument must repeat the column). */
static int same_value(sqlite3_value *a, sqlite3_value *b) {
  int t = sqlite3_value_type(a);
  if (t != sqlite3_value_type(b)) return 0;
  switch (t) {
    case SQLITE_NULL: return 1;
    case SQLITE_INTEGER: return sqlite3_value_int64(a) == sqlite3_value_int64(b);
    case SQLITE_FLOAT: {
      double x = sqlite3_value_double(a), y = sqlite3_value_double(b);
      return memcmp(&x, &y, sizeof x) == 0;
    }
    default:
      return sqlite3_value_bytes(a) == sqlite3_value_bytes(b) &&
             memcmp(t == SQLITE_TEXT ? (const void *)sqlite3_value_text(a) : sqlite3_value_blob(a),
                    t == SQLITE_TEXT ? (const void *)sqlite3_value_text(b) : sqlite3_value_blob(b),
                    (size_t)sqlite3_value_bytes(a)) == 0;
  }
}

/* ---- immu_record ------------------------------------------------------------------ */

static void catalog_clear(immu_conn *cs) {
  int i;
  for (i = 0; i < cs->ntables; i++) table_def_free(&cs->tables[i]);
  sqlite3_free(cs->tables);
  cs->tables = 0;
  cs->ntables = 0;
  cs->have_catalog = 0;
}

/* The index tables of development builds before plan-changes 50 held one
   row per node. Nothing was released with that layout, so it is not read or
   converted: it is refused, with what to do. 1 if the tables are not the
   ones this build writes. */
static const char INDEX_OLD_MSG[] =
    "immu: the current-value index of this file has the layout of an older development build (one row per node);"
    " this build stores one row per chunk and cannot read it. Recreate the file with this build, or keep using"
    " the build that wrote it";

static int index_layout_old(sqlite3 *db) {
  static const char *const probe[2] = {"SELECT id, data FROM main._immu_index WHERE 0",
                                       "SELECT path, data FROM main._immu_index_deep WHERE 0"};
  int i;
  for (i = 0; i < 2; i++) {
    sqlite3_stmt *st = 0;
    int rc = sqlite3_prepare_v2(db, probe[i], -1, &st, 0);
    sqlite3_finalize(st);
    if (rc == SQLITE_ERROR) return 1; /* no such table or column */
  }
  return 0;
}

/* Make the catalog cache match catalog_version catver. */
static void catalog_sync(immu_conn *cs, sqlite3_int64 catver) {
  if (cs->have_catalog && cs->catver == catver) return;
  catalog_clear(cs);
  cs->sql_db_id = meta_int(cs, "sql_db_id", 1);
  cs->max_key = meta_int(cs, "max_key_len", IMMU_DEFAULT_MAX_KEY_LEN);
  cs->max_value = meta_int(cs, "max_value_len", IMMU_DEFAULT_MAX_VALUE_LEN);
  cs->max_entries = meta_int(cs, "max_entries", IMMU_DEFAULT_MAX_ENTRIES);
  cs->index_on = meta_int(cs, "index", 0) == 1;
  cs->index_old = cs->index_on && index_layout_old(cs->db);
  cs->gc_on = meta_int(cs, "deferred_flush", 0) == 1;
  cs->features = meta_int(cs, "required_features", 0);
  cs->catver = catver;
  cs->have_catalog = 1;
}

/* Per-call checks (plan, "Durable only", "REPLACE conflicts", frozen flag)
   and the catalog version, in one statement. Reloads the limits when the
   catalog changed. Returns NULL or an error message. */
static const char *check_settings(immu_conn *cs);
static unsigned int data_version(sqlite3 *db);
static int gc_is_wal(sqlite3 *db);

/* Features a file can require (_immu_meta required_features, a bit set). A
   build refuses ledgered writes and publication on a file that requires a
   bit it does not know: an older build would publish without the sync that
   group commit needs. Overridable only so the test suite can exercise the
   refusal. */
#define IMMU_FEATURE_DEFERRED_FLUSH 1
#ifndef IMMU_FEATURES_KNOWN
#define IMMU_FEATURES_KNOWN IMMU_FEATURE_DEFERRED_FLUSH
#endif
#define FEATURES_MSG                                                                                            \
  "immu: this file requires a feature this build of immu-sqlite does not know (_immu_meta required_features);" \
  " use the newer build that set it"

static const char *check_connection(sqlite3 *db, immu_conn *cs) {
  if (sqlite3_txn_state(db, "main") != SQLITE_TXN_WRITE)
    return "immu: immu_record must run inside a write transaction (from the generated triggers)";
  return check_settings(cs);
}

/* Durability, recursive_triggers, frozen flag; syncs the catalog cache. */
static const char *check_settings(immu_conn *cs) {
  sqlite3_stmt *st;
  sqlite3_int64 sync = -1, rec = -1, frozen = 1, catver = 0;
  int have_cv = 0;
  /* Table-valued pragmas: a cached PRAGMA statement would be re-prepared on
     every run, these are not, and they read the current values. */
  if (stmt_get(cs,
               "SELECT (SELECT synchronous FROM pragma_synchronous('main')),"
               " (SELECT recursive_triggers FROM pragma_recursive_triggers),"
               " (SELECT value FROM main._immu_meta WHERE key = 'frozen'),"
               " (SELECT value FROM main._immu_meta WHERE key = 'catalog_version')",
               &st) == SQLITE_OK) {
    if (sqlite3_step(st) == SQLITE_ROW) {
      sync = sqlite3_column_int64(st, 0);
      rec = sqlite3_column_int64(st, 1);
      if (sqlite3_column_type(st, 2) != SQLITE_NULL) frozen = sqlite3_column_int64(st, 2);
      have_cv = sqlite3_column_type(st, 3) == SQLITE_INTEGER;
      catver = sqlite3_column_int64(st, 3);
    }
    stmt_put(cs, st);
  } else {
    return "immu: the file is not initialised; run SELECT immu_init('<name>') first";
  }
  if (sync != 2 && sync != 3) {
    /* NORMAL is accepted on a connection that called immu_defer_flush(1),
       while the file's switch is on (group commit). */
    if (sync != 1 || !cs->defer)
      return "immu: ledgered writes require PRAGMA synchronous = FULL or EXTRA (the extension sets FULL when it is"
             " loaded; something lowered it: run PRAGMA synchronous = FULL)";
    if (have_cv) catalog_sync(cs, catver);
    if (!have_cv || !cs->gc_on)
      return "immu: group commit was switched off for this file (immu_group_commit('off')) while this connection"
             " defers its flush; run SELECT immu_defer_flush(0)";
    /* Once per transaction: a deferred flush is safe in WAL mode only. */
    if (!(cs->have_tx && cs->dv == data_version(cs->db)) && !gc_is_wal(cs->db))
      return "immu: this connection defers its flush, which needs WAL mode; the journal mode was changed (run"
             " SELECT immu_defer_flush(0), or PRAGMA journal_mode = WAL)";
  }
  if (rec != 1)
    return "immu: ledgered writes require PRAGMA recursive_triggers = ON (the extension turns it on when it is"
           " loaded; something turned it off: run PRAGMA recursive_triggers = ON)";
  if (frozen != 0)
    return "immu: the ledger is frozen (see _immu_meta frozen_reason and immu-ship status; an operator"
           " resolves it and calls immu_unfreeze)";
  if (!have_cv) return "immu: _immu_meta has no catalog_version; the file is damaged (SELECT * FROM immu_audit)";
  catalog_sync(cs, catver);
  if (cs->features & ~(sqlite3_int64)IMMU_FEATURES_KNOWN) return FEATURES_MSG;
  if (cs->index_old) return INDEX_OLD_MSG;
  return 0;
}

/* The table's definition from the catalog cache, loading it on a miss.
   On failure returns NULL and sets *err (static) or *rc (SQLite error). */
static struct table_def *table_of(immu_conn *cs, sqlite3_int64 table_id, const char **err,
                                  int *rc) {
  struct table_def t, *grown;
  sqlite3_stmt *st;
  sqlite3_int64 ncols = 0;
  int i, found = 0;
  for (i = 0; i < cs->ntables; i++)
    if (cs->tables[i].table_id == table_id) return &cs->tables[i];

  memset(&t, 0, sizeof t);
  t.table_id = table_id;
  *rc = stmt_get(cs, "SELECT mode, name FROM main._immu_tables WHERE table_id = ?1 AND disabled_tx IS NULL", &st);
  if (*rc != SQLITE_OK) return 0;
  sqlite3_bind_int64(st, 1, table_id);
  *rc = sqlite3_step(st);
  if (*rc == SQLITE_ROW) {
    const char *m = (const char *)sqlite3_column_text(st, 0);
    t.versioned = m && strcmp(m, "versioned") == 0;
    t.name = sqlite3_mprintf("%s", (const char *)sqlite3_column_text(st, 1));
    found = 1;
  }
  stmt_put(cs, st);
  if (!found) {
    if (*rc == SQLITE_DONE) {
      *rc = SQLITE_OK;
      *err = "immu: immu_record: table is not ledgered";
    }
    return 0;
  }
  if (!t.name) {
    *rc = SQLITE_NOMEM;
    return 0;
  }
  *rc = query_int(cs, &ncols,
                  "SELECT count(*) FROM main._immu_columns WHERE table_id = ?1 AND to_tx IS NULL AND dropped = 0",
                  "i", table_id);
  if (*rc != SQLITE_ROW) {
    table_def_free(&t);
    return 0;
  }
  *rc = SQLITE_OK;
  if (ncols < 1 || ncols > 32767) {
    *err = "immu: table has no current columns";
    table_def_free(&t);
    return 0;
  }
  t.cols = sqlite3_malloc64((sqlite3_uint64)ncols * sizeof *t.cols);
  if (!t.cols) {
    *rc = SQLITE_NOMEM;
    table_def_free(&t);
    return 0;
  }
  memset(t.cols, 0, (size_t)ncols * sizeof *t.cols);
  t.ncols = (int)ncols;
  *rc = stmt_get(cs, "SELECT col_id, type, coalesce(max_len, 0), nullable, coalesce(pk_pos, -1), name"
                     " FROM main._immu_columns WHERE table_id = CAST(?1 AS INTEGER)"
                     " AND to_tx IS NULL AND dropped = 0 ORDER BY col_id"
                     /* CAST: with a bare ?1 and ORDER BY, SQLite's planner uses
                        the bound value and re-prepares the statement on every
                        bind. */,
                 &st);
  if (*rc != SQLITE_OK) {
    table_def_free(&t);
    return 0;
  }
  sqlite3_bind_int64(st, 1, table_id);
  for (i = 0; i < ncols && (*rc = sqlite3_step(st)) == SQLITE_ROW; i++) {
    col_def *c = &t.cols[i];
    c->col_id = sqlite3_column_int64(st, 0);
    c->type = type_code((const char *)sqlite3_column_text(st, 1));
    c->max_len = sqlite3_column_int64(st, 2);
    c->nullable = sqlite3_column_int(st, 3);
    c->pk_pos = sqlite3_column_int(st, 4);
    c->name = sqlite3_mprintf("%s", (const char *)sqlite3_column_text(st, 5));
    if (c->pk_pos >= 0) t.npk++;
    if (!c->name) {
      *err = 0;
      *rc = SQLITE_NOMEM;
      break;
    }
    if (!c->type || c->col_id < 1 || c->col_id > 0xffffffffLL || c->pk_pos >= ncols) {
      *err = "immu: _immu_columns holds an invalid column definition";
      break;
    }
  }
  stmt_put(cs, st);
  if (*err || i != ncols) {
    if (!*err && (*rc == SQLITE_ROW || *rc == SQLITE_DONE)) *rc = SQLITE_CORRUPT;
    else if (*err) *rc = SQLITE_OK;
    table_def_free(&t);
    return 0;
  }
  *rc = SQLITE_OK;
  grown = sqlite3_realloc64(cs->tables, (sqlite3_uint64)(cs->ntables + 1) * sizeof *cs->tables);
  if (!grown) {
    table_def_free(&t);
    *rc = SQLITE_NOMEM;
    return 0;
  }
  cs->tables = grown;
  cs->tables[cs->ntables] = t;
  return &cs->tables[cs->ntables++];
}

/* The row statement of a table (P1): SELECT its current columns from
   main.<table> by primary key, prepared once per catalog version. */
static int row_stmt(sqlite3 *db, struct table_def *td, sqlite3_stmt **out) {
  sqlite3_str *q;
  char *sql;
  int i, j, rc;
  if (td->row_stmt) {
    *out = td->row_stmt;
    return SQLITE_OK;
  }
  q = sqlite3_str_new(db);
  /* Columns qualified through an alias: a bare "name" that no longer exists
     (renamed behind the ledger) would silently become a string literal. */
  sqlite3_str_appendall(q, "SELECT ");
  for (i = 0; i < td->ncols; i++) sqlite3_str_appendf(q, "%simmu_t.\"%w\"", i ? ", " : "", td->cols[i].name);
  sqlite3_str_appendf(q, " FROM main.\"%w\" AS immu_t WHERE ", td->name);
  for (j = 0; j < td->npk; j++)
    for (i = 0; i < td->ncols; i++)
      if (td->cols[i].pk_pos == j)
        sqlite3_str_appendf(q, "%simmu_t.\"%w\" = ?%d", j ? " AND " : "", td->cols[i].name, j + 1);
  sql = sqlite3_str_finish(q);
  if (!sql) return SQLITE_NOMEM;
  rc = sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &td->row_stmt, 0);
  sqlite3_free(sql);
  if (rc != SQLITE_OK) return rc;
  *out = td->row_stmt;
  return SQLITE_OK;
}

/* Release the row statement after use. Without the statement-cache virtual
   table nothing finalizes it before sqlite3_close(), so it is not kept. */
static void row_stmt_done(struct table_def *td) {
  sqlite3_reset(td->row_stmt);
  sqlite3_clear_bindings(td->row_stmt);
#ifdef SQLITE_OMIT_VIRTUALTABLE
  sqlite3_finalize(td->row_stmt);
  td->row_stmt = 0;
#endif
}

/* Upsert one entry into the current immudb transaction: the shared write
   step of row changes, catalog entries and backfill. Starts the transaction
   at the first change (plan, "Transaction boundary"), enforces the entry
   limit, and replaces an earlier entry for the same key (immudb allows each
   key once per transaction). table_id 0 = catalog entry (NULL). */
static int put_entry(sqlite3 *db, immu_conn *cs, const buf *key, int deleted, const buf *val, sqlite3_int64 table_id,
                     char **msg) {
  static const unsigned char deleted_md[1] = {0x00}; /* immudb's deleted attribute */
  uint8_t hv[IMMU_HASH_SIZE];
  sqlite3_stmt *st;
  sqlite3_int64 n_entries = 0, idx = -1;
  int rc;
  immu_sha256(val->p ? (const void *)val->p : (const void *)"", val->n, hv);
  rc = ensure_tx(db, cs, &n_entries);
  if (rc != SQLITE_OK) return rc;
  if (n_entries >= cs->max_entries) {
    /* At the limit only a replacement of an existing entry is allowed. */
    sqlite3_int64 have = 0;
    rc = query_int(cs, &have, "SELECT count(*) FROM main._immu_entries WHERE tx_id = ?1 AND key = ?2", "ib",
                   cs->cur_tx, key->p, (int)key->n);
    if (rc != SQLITE_ROW) return rc;
    if (!have) {
      *msg = sqlite3_mprintf("immu: transaction would exceed %lld entries; commit smaller transactions",
                             (long long)cs->max_entries);
      return SQLITE_CONSTRAINT;
    }
  }
  /* RETURNING idx tells a new entry (idx = n_entries, the next insertion
     position) from a replaced one (its earlier, smaller position). */
  rc = stmt_get(cs,
                "INSERT INTO main._immu_entries (tx_id, key, idx, md, value, hvalue, table_id)"
                " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)"
                " ON CONFLICT (tx_id, key) DO UPDATE SET md = excluded.md, value = excluded.value,"
                " hvalue = excluded.hvalue RETURNING idx",
                &st);
  if (rc != SQLITE_OK) return rc;
  sqlite3_bind_int64(st, 1, cs->cur_tx);
  sqlite3_bind_blob(st, 2, key->p, (int)key->n, SQLITE_STATIC);
  sqlite3_bind_int64(st, 3, n_entries);
  if (deleted) sqlite3_bind_blob(st, 4, deleted_md, 1, SQLITE_STATIC);
  sqlite3_bind_blob(st, 5, val->p ? (const void *)val->p : (const void *)"", (int)val->n, SQLITE_STATIC);
  sqlite3_bind_blob(st, 6, hv, IMMU_HASH_SIZE, SQLITE_STATIC);
  if (table_id) sqlite3_bind_int64(st, 7, table_id);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) idx = sqlite3_column_int64(st, 0);
  stmt_put(cs, st);
  if (rc != SQLITE_DONE) return rc;
  /* Index every key, rows and catalog alike; a second change of the key in
     this transaction sets the leaf again (decisions phase3-4 §6). */
  if (cs->index_on && (rc = index_update(cs, key->p, key->n, cs->cur_tx, hv, deleted)) != SQLITE_OK) return rc;
  if (idx == n_entries)
    return exec_args(cs, "UPDATE main._immu_tx SET n_entries = n_entries + 1 WHERE tx_id = ?1", "i", cs->cur_tx);
  return idx >= 0 && idx < n_entries ? SQLITE_OK : SQLITE_CORRUPT;
}

/* Record one change of a row in the current immudb transaction (plan,
   "Write path"): encode the R. key and the row value, apply the limits and
   upsert the entry. pkv are the key values in key order. colv are the
   current column values (insert, update); for a delete colv is NULL and the
   value is the key's latest entry value, which is the row's last state
   because every change of a ledgered row is recorded. Returns SQLITE_OK, or
   an error with *msg (sqlite3_malloc) set. */
static int record_change(sqlite3 *db, immu_conn *cs, struct table_def *td, int op, sqlite3_value **pkv,
                         sqlite3_value **colv, char **msg) {
  col_def *cols = td->cols;
  buf key = {0, 0, 0, 0}, val = {0, 0, 0, 0};
  sqlite3_stmt *st = 0;
  sqlite3_int64 i;
  const char *e;
  int rc = SQLITE_OK, j;

  *msg = 0;
  /* Key values and, for inserts and updates, every column value. */
  for (i = 0; i < td->ncols; i++) {
    if (cols[i].pk_pos >= 0 && (e = check_value(&cols[i], pkv[cols[i].pk_pos])) != 0) {
      *msg = sqlite3_mprintf("immu: %s.%s: %s", td->name, cols[i].name, e);
      goto fail;
    }
    if (colv && (e = check_value(&cols[i], colv[i])) != 0) {
      *msg = sqlite3_mprintf("immu: %s.%s: %s", td->name, cols[i].name, e);
      goto fail;
    }
  }

  /* Row key: 0x02 'R.' dbID(4) tableID(4) indexID(4)=0 {keyval}, in key order. */
  buf_u8(&key, IMMU_SQL_PREFIX);
  buf_put(&key, "R.", 2);
  buf_u32(&key, (uint32_t)cs->sql_db_id);
  buf_u32(&key, (uint32_t)td->table_id);
  buf_u32(&key, 0);
  for (j = 0; j < td->npk; j++)
    for (i = 0; i < td->ncols; i++)
      if (cols[i].pk_pos == j && (e = put_key_value(&key, &cols[i], pkv[j])) != 0) {
        *msg = sqlite3_mprintf("immu: %s.%s: %s", td->name, cols[i].name, e);
        goto fail;
      }

  if (colv) {
    /* Row value: count(4) {colID(4) len(4) bytes} for non-NULL columns. */
    for (i = 0, j = 0; i < td->ncols; i++)
      if (sqlite3_value_type(colv[i]) != SQLITE_NULL) j++;
    buf_u32(&val, (uint32_t)j);
    for (i = 0; i < td->ncols; i++) {
      if (sqlite3_value_type(colv[i]) == SQLITE_NULL) continue;
      buf_u32(&val, (uint32_t)cols[i].col_id);
      put_value_bytes(&val, &cols[i], colv[i]);
    }
  } else {
    /* Delete: the latest entry's value, which must be a live one. */
    rc = stmt_get(cs, "SELECT md, value FROM main._immu_entries WHERE key = ?1 ORDER BY tx_id DESC LIMIT 1", &st);
    if (rc != SQLITE_OK) goto sqlerr;
    sqlite3_bind_blob(st, 1, key.p, (int)key.n, SQLITE_STATIC);
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW && sqlite3_column_bytes(st, 0) == 0)
      buf_put(&val, sqlite3_column_blob(st, 1), (size_t)sqlite3_column_bytes(st, 1));
    else if (rc == SQLITE_ROW || rc == SQLITE_DONE) {
      *msg = sqlite3_mprintf("immu: %s: the deleted row has no live ledger entry (backfill pending, or the row was"
                             " changed behind the ledger; see immu_audit)", td->name);
      stmt_put(cs, st);
      goto fail;
    }
    stmt_put(cs, st);
    st = 0;
    if (rc != SQLITE_ROW) goto sqlerr;
  }
  if (key.oom || val.oom) {
    rc = SQLITE_NOMEM;
    goto sqlerr;
  }
  if ((sqlite3_int64)key.n > cs->max_key) {
    *msg = sqlite3_mprintf("immu: %s: row key is %lld bytes, over the limit of %lld", td->name, (long long)key.n,
                           (long long)cs->max_key);
    goto fail;
  }
  if ((sqlite3_int64)val.n > cs->max_value) {
    *msg = sqlite3_mprintf("immu: %s: encoded row is %lld bytes, over the limit of %lld", td->name,
                           (long long)val.n, (long long)cs->max_value);
    goto fail;
  }
  rc = put_entry(db, cs, &key, op == IMMU_OP_DELETE, &val, td->table_id, msg);
  goto out;

sqlerr:
  if (rc == SQLITE_OK || rc == SQLITE_ROW || rc == SQLITE_DONE) rc = SQLITE_ERROR;
  *msg = sqlite3_mprintf("immu: %s", rc == SQLITE_CORRUPT ? "ledger corrupt" : sqlite3_errmsg(db));
  goto out;
fail:
  rc = SQLITE_CONSTRAINT;
out:
  if (st) stmt_put(cs, st);
  buf_free(&key);
  buf_free(&val);
  /* An error without a message of its own keeps SQLite's text for its code:
     "database is locked" must not read as out of memory (issue P6-1). */
  if (rc != SQLITE_OK && !*msg)
    *msg = rc == SQLITE_NOMEM ? sqlite3_mprintf("immu: out of memory") : sqlite3_mprintf("immu: %s", sqlite3_errstr(rc));
  return rc;
}

/* Report an error with its message, keeping SQLite's code where a caller can
   act on it: SQLITE_BUSY and SQLITE_LOCKED are retryable, and an application's
   busy handling must see them as such, not as SQLITE_ERROR (issue P6-1).
   sqlite3_result_error resets the code to SQLITE_ERROR, so the code is set
   after it. */
static void result_error_rc(sqlite3_context *ctx, const char *msg, int rc) {
  sqlite3_result_error(ctx, msg, -1);
  if ((rc & 0xff) == SQLITE_BUSY || (rc & 0xff) == SQLITE_LOCKED) sqlite3_result_error_code(ctx, rc);
}

/* immu_record(table_id, op, pk...): called by the generated triggers with
   the row's primary key (P1). It reads the row itself from main.<table>, so
   a call can only ever record the table's true current state: inserts and
   updates from AFTER triggers, deletes from a BEFORE DELETE trigger (the
   value of a deletion entry is the row's last state, as immudb writes it).
   Returns the tx id. */
static void fn_record(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *err = 0;
  char *msg = 0;
  struct table_def *td;
  sqlite3_value **colv = 0;
  sqlite3_stmt *st;
  sqlite3_int64 table_id, op;
  int rc = SQLITE_OK, i, j;

  if (argc < 3 || sqlite3_value_type(argv[0]) != SQLITE_INTEGER || sqlite3_value_type(argv[1]) != SQLITE_INTEGER) {
    sqlite3_result_error(ctx, "immu: immu_record(table_id, op, pk...)", -1);
    return;
  }
  table_id = sqlite3_value_int64(argv[0]);
  op = sqlite3_value_int64(argv[1]);
  if (op < IMMU_OP_INSERT || op > IMMU_OP_DELETE) {
    sqlite3_result_error(ctx, "immu: immu_record: unknown operation", -1);
    return;
  }
  if ((err = check_connection(db, cs)) != 0) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  td = table_of(cs, table_id, &err, &rc);
  if (!td) {
    if (err) sqlite3_result_error(ctx, err, -1);
    else if (rc == SQLITE_NOMEM) sqlite3_result_error_nomem(ctx);
    else sqlite3_result_error(ctx, sqlite3_errmsg(db), -1);
    return;
  }
  if (op != IMMU_OP_INSERT && !td->versioned) {
    msg = sqlite3_mprintf("immu: %s is append-only", td->name);
    goto done;
  }
  if (argc != 2 + td->npk) {
    msg = sqlite3_mprintf("immu: immu_record for %s needs %d key values (stale trigger?)", td->name, td->npk);
    goto done;
  }
  /* Every operation reads the row: inserts and updates from AFTER triggers,
     deletes from a BEFORE DELETE trigger, while the row still exists. */
  {
    rc = row_stmt(db, td, &st);
    if (rc != SQLITE_OK) {
      msg = sqlite3_mprintf("immu: %s", sqlite3_errmsg(db));
      goto done;
    }
    for (j = 0; j < td->npk; j++) sqlite3_bind_value(st, j + 1, argv[2 + j]);
    rc = sqlite3_step(st);
    if (rc != SQLITE_ROW) {
      if (rc != SQLITE_DONE) msg = sqlite3_mprintf("immu: %s", sqlite3_errmsg(db));
      row_stmt_done(td);
      if (!msg)
        msg = sqlite3_mprintf("immu: %s: row not found in the main database (ledgered tables must"
                              " be in main; a trigger on an attached table cannot record)",
                              td->name);
      goto done;
    }
    colv = sqlite3_malloc64((sqlite3_uint64)td->ncols * sizeof *colv);
    if (colv) memset(colv, 0, (size_t)td->ncols * sizeof *colv);
    for (i = 0; colv && i < td->ncols; i++)
      if (!(colv[i] = sqlite3_value_dup(sqlite3_column_value(st, i)))) break;
    row_stmt_done(td);
    if (!colv || i < td->ncols) {
      rc = SQLITE_NOMEM;
      msg = sqlite3_mprintf("immu: out of memory");
      goto done;
    }
    /* The key arguments must be the row's key (they selected it). */
    for (i = 0; i < td->ncols; i++)
      if (td->cols[i].pk_pos >= 0 && !same_value(argv[2 + td->cols[i].pk_pos], colv[i])) {
        msg = sqlite3_mprintf("immu: %s: key argument differs from the row's key", td->name);
        goto done;
      }
  }
  rc = record_change(db, cs, td, (int)op, argv + 2, colv, &msg);
done:
  if (colv) {
    for (i = 0; i < td->ncols; i++) sqlite3_value_free(colv[i]);
    sqlite3_free(colv);
  }
  if (msg) result_error_rc(ctx, msg, rc);
  else sqlite3_result_int64(ctx, cs->cur_tx);
  sqlite3_free(msg);
}

/* ---- publication: states and proofs (plan, "Publication", "Proof formats") ---------
   Publication functions never write, fail inside a write transaction and
   require synchronous FULL or EXTRA. They read one snapshot: the statement
   that calls them holds a read transaction. Messages are immudb's
   schema.proto messages, encoded canonically (fields in number order,
   proto3 defaults omitted), as Go's deterministic marshal does. */

/* -- protobuf encoding -- */

static void pb_varint(buf *b, uint64_t v) {
  unsigned char c[10];
  int n = 0;
  do {
    c[n] = (unsigned char)(v & 0x7f);
    v >>= 7;
    if (v) c[n] |= 0x80;
    n++;
  } while (v);
  buf_put(b, c, (size_t)n);
}

static void pb_tag(buf *b, int field, int wire) { pb_varint(b, ((uint64_t)field << 3) | (uint64_t)wire); }

/* Scalar varint field; proto3 omits zero. */
static void pb_uint(buf *b, int field, uint64_t v) {
  if (!v) return;
  pb_tag(b, field, 0);
  pb_varint(b, v);
}

/* Length-delimited field, always written (repeated elements, set messages). */
static void pb_len(buf *b, int field, const void *p, size_t n) {
  pb_tag(b, field, 2);
  pb_varint(b, n);
  buf_put(b, p, n);
}

/* Singular bytes or string; proto3 omits empty. */
static void pb_bytes(buf *b, int field, const void *p, size_t n) {
  if (n) pb_len(b, field, p, n);
}

static void pb_msg(buf *b, int field, buf *inner) {
  pb_len(b, field, inner->p, inner->n);
  if (inner->oom) b->oom = 1;
  buf_free(inner);
}

/* -- hash lists -- */

typedef struct {
  uint8_t (*h)[IMMU_HASH_SIZE];
  size_t n, cap;
} hlist;

static int hl_push(hlist *l, const uint8_t h[IMMU_HASH_SIZE]) {
  if (l->n == l->cap) {
    size_t cap = l->cap ? 2 * l->cap : 16;
    void *p = sqlite3_realloc64(l->h, cap * IMMU_HASH_SIZE);
    if (!p) return SQLITE_NOMEM;
    l->h = p;
    l->cap = cap;
  }
  memcpy(l->h[l->n++], h, IMMU_HASH_SIZE);
  return SQLITE_OK;
}

static void hl_free(hlist *l) {
  sqlite3_free(l->h);
  memset(l, 0, sizeof *l);
}

static void pb_hlist(buf *b, int field, const hlist *l) {
  size_t i;
  for (i = 0; i < l->n; i++) pb_len(b, field, l->h[i], IMMU_HASH_SIZE);
}

/* Largest power of two strictly below n (n >= 2). */
static uint64_t split_point(uint64_t n) {
  uint64_t k = 1;
  while ((k << 1) < n) k <<= 1;
  return k;
}

/* -- RFC 6962 proofs over a tree of leaves, two sources: the stored
   append-only tree over Alh (_immu_nodes) and an in-memory list of entry
   digests. Term order is immudb's: bottom-up. -- */

typedef struct {
  immu_conn *cs;                       /* stored tree, or */
  const uint8_t (*items)[IMMU_HASH_SIZE]; /* in-memory leaf inputs */
} tree_src;

/* Hash of leaves [a, b). */
static int range_hash(const tree_src *t, uint64_t a, uint64_t b, uint8_t out[IMMU_HASH_SIZE]) {
  uint64_t n = b - a, k;
  uint8_t l[IMMU_HASH_SIZE], r[IMMU_HASH_SIZE];
  int rc, level = 0;
  struct proof_memo *pm = t->items ? 0 : t->cs->pm;
  if (pm) {
    int i;
    for (i = 0; i < pm->nrange; i++)
      if (pm->range[i].a == a && pm->range[i].b == b) {
        memcpy(out, pm->range[i].h, IMMU_HASH_SIZE);
        return SQLITE_OK;
      }
  }
  if (!t->items && (n & (n - 1)) == 0 && a % n == 0) {
    while (((uint64_t)1 << level) < n) level++;
    rc = node_get(t->cs, level, (sqlite3_int64)(a >> level), out);
    if (rc == SQLITE_OK && pm && pm->nrange < PM_RANGE) {
      pm->range[pm->nrange].a = a;
      pm->range[pm->nrange].b = b;
      memcpy(pm->range[pm->nrange++].h, out, IMMU_HASH_SIZE);
    }
    return rc;
  }
  if (n == 1) { /* in-memory leaf */
    uint8_t lb[1 + IMMU_HASH_SIZE];
    lb[0] = 0x00;
    memcpy(lb + 1, t->items[a], IMMU_HASH_SIZE);
    immu_sha256(lb, sizeof lb, out);
    return SQLITE_OK;
  }
  k = split_point(n);
  if ((rc = range_hash(t, a, a + k, l)) != SQLITE_OK) return rc;
  if ((rc = range_hash(t, a + k, b, r)) != SQLITE_OK) return rc;
  node_combine(l, r, out);
  if (pm && pm->nrange < PM_RANGE) {
    pm->range[pm->nrange].a = a;
    pm->range[pm->nrange].b = b;
    memcpy(pm->range[pm->nrange++].h, out, IMMU_HASH_SIZE);
  }
  return SQLITE_OK;
}

/* Audit path of leaf m in leaves [a, b). */
static int audit_path(const tree_src *t, uint64_t m, uint64_t a, uint64_t b, hlist *out) {
  uint8_t h[IMMU_HASH_SIZE];
  uint64_t k;
  int rc;
  if (b - a <= 1) return SQLITE_OK;
  k = split_point(b - a);
  if (m < a + k) {
    if ((rc = audit_path(t, m, a, a + k, out)) != SQLITE_OK) return rc;
    if ((rc = range_hash(t, a + k, b, h)) != SQLITE_OK) return rc;
  } else {
    if ((rc = audit_path(t, m, a + k, b, out)) != SQLITE_OK) return rc;
    if ((rc = range_hash(t, a, a + k, h)) != SQLITE_OK) return rc;
  }
  return hl_push(out, h);
}

/* Consistency proof from the first m leaves to leaves [a, b), RFC 6962
   SUBPROOF. immudb always carries the first term, which is SUBPROOF with
   the flag false from the start. */
static int consistency_path(const tree_src *t, uint64_t m, uint64_t a, uint64_t b, int flag, hlist *out) {
  uint8_t h[IMMU_HASH_SIZE];
  uint64_t k;
  int rc;
  if (m == b) {
    if (flag) return SQLITE_OK;
    if ((rc = range_hash(t, a, b, h)) != SQLITE_OK) return rc;
    return hl_push(out, h);
  }
  k = split_point(b - a);
  if (m <= a + k) {
    if ((rc = consistency_path(t, m, a, a + k, flag, out)) != SQLITE_OK) return rc;
    if ((rc = range_hash(t, a + k, b, h)) != SQLITE_OK) return rc;
  } else {
    if ((rc = consistency_path(t, m, a + k, b, 0, out)) != SQLITE_OK) return rc;
    if ((rc = range_hash(t, a, a + k, h)) != SQLITE_OK) return rc;
  }
  return hl_push(out, h);
}

/* -- messages -- */

/* TxHeader. Metadata (field 9, TxMetadata { extra = 2 }) only when the
   header carries the index root; otherwise omitted, as immudb does. */
static void pb_tx_header(buf *b, int field, const immu_tx_header *h) {
  buf m = {0, 0, 0, 0};
  pb_uint(&m, 1, h->id);
  pb_bytes(&m, 2, h->prev_alh, IMMU_HASH_SIZE);
  pb_uint(&m, 3, (uint64_t)h->ts);
  pb_uint(&m, 4, h->nentries);
  pb_bytes(&m, 5, h->eh, IMMU_HASH_SIZE);
  pb_uint(&m, 6, h->bl_tx_id);
  pb_bytes(&m, 7, h->bl_root, IMMU_HASH_SIZE);
  pb_uint(&m, 8, h->version);
  if (h->md_len >= 3 && h->md[0] == 0x01) { /* extra attribute; the only one this extension writes */
    buf md = {0, 0, 0, 0};
    pb_bytes(&md, 2, h->md + 3, h->md_len - 3);
    pb_msg(&m, 9, &md);
  }
  pb_msg(b, field, &m);
}

/* KVMetadata from stored md bytes: only the deleted attribute is written by
   this extension. */
static int pb_kv_metadata(buf *b, int field, const unsigned char *md, int md_len) {
  buf m = {0, 0, 0, 0};
  if (md_len == 0) return SQLITE_OK;
  if (md_len != 1 || md[0] != 0x00) return SQLITE_CORRUPT;
  pb_uint(&m, 1, 1); /* deleted = true */
  pb_msg(b, field, &m);
  return SQLITE_OK;
}

static sqlite3_int64 last_tx_id(immu_conn *cs) {
  sqlite3_int64 n = 0;
  if (query_int(cs, &n, "SELECT coalesce(max(tx_id), 0) FROM main._immu_tx", 0) != SQLITE_ROW) return -1;
  return n;
}

/* Tx: header and entries in key order (key, hValue, vLen, metadata; values
   are not included, as immudb's VerifiableTx). */
static int pb_tx(immu_conn *cs, buf *b, int field, sqlite3_int64 tx, const immu_tx_header *h) {
  buf m = {0, 0, 0, 0};
  sqlite3_stmt *st;
  int rc, i;
  pb_tx_header(&m, 1, h);
  if (cs->pm)
    for (i = 0; i < cs->pm->ntx; i++)
      if (cs->pm->tx[i].tx == tx && cs->pm->tx[i].has_ents) { /* read with the header (pb_sql_entry) */
        buf_put(&m, cs->pm->tx[i].ents.p, cs->pm->tx[i].ents.n);
        pb_msg(b, field, &m);
        return SQLITE_OK;
      }
  rc = stmt_get(cs,
                "SELECT key, hvalue, length(value), md FROM main._immu_entries"
                " WHERE tx_id = CAST(?1 AS INTEGER) ORDER BY key",
                &st);
  if (rc != SQLITE_OK) {
    buf_free(&m);
    return rc;
  }
  sqlite3_bind_int64(st, 1, tx);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    buf e = {0, 0, 0, 0};
    pb_bytes(&e, 1, sqlite3_column_blob(st, 0), (size_t)sqlite3_column_bytes(st, 0));
    pb_bytes(&e, 2, sqlite3_column_blob(st, 1), (size_t)sqlite3_column_bytes(st, 1));
    pb_uint(&e, 3, (uint64_t)sqlite3_column_int64(st, 2));
    if (pb_kv_metadata(&e, 4, sqlite3_column_blob(st, 3), sqlite3_column_bytes(st, 3)) != SQLITE_OK) {
      buf_free(&e);
      rc = SQLITE_CORRUPT;
      break;
    }
    pb_msg(&m, 2, &e);
  }
  stmt_put(cs, st);
  if (rc != SQLITE_DONE) {
    buf_free(&m);
    return rc;
  }
  pb_msg(b, field, &m);
  return SQLITE_OK;
}

/* DualProof from source s to target t (1 <= s <= t), as immudb's
   store.VerifyDualProof checks it. With BlTxID = id - 1 the linear proof has
   at most two terms and no linear-advance proof is needed. */
static int pb_dual_proof(immu_conn *cs, buf *b, int field, sqlite3_int64 s, sqlite3_int64 t) {
  tx_hdr hs, ht;
  uint8_t alh_s[IMMU_HASH_SIZE], alh_t[IMMU_HASH_SIZE], alh_b[IMMU_HASH_SIZE], inner_t[IMMU_HASH_SIZE];
  tree_src tree;
  hlist incl = {0, 0, 0}, cons = {0, 0, 0}, last = {0, 0, 0};
  buf m = {0, 0, 0, 0}, lin = {0, 0, 0, 0};
  int rc;

  tree.cs = cs;
  tree.items = 0;
  if ((rc = tx_compute(cs, s, &hs, alh_s)) != SQLITE_OK) return rc;
  if ((rc = tx_compute(cs, t, &ht, alh_t)) != SQLITE_OK) return rc;
  if (!immu_tx_inner_hash(&ht.h, inner_t)) return SQLITE_CORRUPT;
  /* Alh of t-1 (the target's BlTxID) is the target's PrevAlh, which its Alh
     commits to. */
  if (t > 1) memcpy(alh_b, ht.h.prev_alh, IMMU_HASH_SIZE);

  /* Inclusion of source in the target's BlRoot tree (Alh 1..t-1). */
  if (s < t - 1) rc = audit_path(&tree, (uint64_t)s - 1, 0, (uint64_t)t - 1, &incl);
  /* Consistency of the source's BlRoot tree with the target's. */
  if (rc == SQLITE_OK && s > 1 && s < t) rc = consistency_path(&tree, (uint64_t)s - 1, 0, (uint64_t)t - 1, 0, &cons);
  /* Alh of t-1 is the last leaf of the target's BlRoot tree. */
  if (rc == SQLITE_OK && t > 1) rc = audit_path(&tree, (uint64_t)t - 2, 0, (uint64_t)t - 1, &last);
  if (rc == SQLITE_OK) {
    pb_tx_header(&m, 1, &hs.h);
    pb_tx_header(&m, 2, &ht.h);
    pb_hlist(&m, 3, &incl);
    pb_hlist(&m, 4, &cons);
    if (t > 1) pb_bytes(&m, 5, alh_b, IMMU_HASH_SIZE);
    pb_hlist(&m, 6, &last);
    if (s < t - 1) { /* linear proof from t-1, the target's BlTxID */
      pb_uint(&lin, 1, (uint64_t)t - 1);
      pb_uint(&lin, 2, (uint64_t)t);
      pb_len(&lin, 3, alh_b, IMMU_HASH_SIZE);
      pb_len(&lin, 3, inner_t, IMMU_HASH_SIZE);
    } else {
      pb_uint(&lin, 1, (uint64_t)s);
      pb_uint(&lin, 2, (uint64_t)t);
      pb_len(&lin, 3, alh_s, IMMU_HASH_SIZE);
      if (s < t) pb_len(&lin, 3, inner_t, IMMU_HASH_SIZE);
    }
    pb_msg(&m, 7, &lin);
    pb_msg(b, field, &m);
  } else {
    buf_free(&m);
  }
  hl_free(&incl);
  hl_free(&cons);
  hl_free(&last);
  return rc;
}

/* The pinned signer key from _immu_meta, if any. Returns 1 and fills pub,
   0 if none is pinned, -1 on error. */
static int pinned_key(immu_conn *cs, uint8_t pub[IMMU_P256_PUBKEY_SIZE]) {
  sqlite3_stmt *st;
  int r = 0;
  if (stmt_get(cs, "SELECT value FROM main._immu_meta WHERE key = 'signer_public_key'", &st) != SQLITE_OK) return -1;
  if (sqlite3_step(st) == SQLITE_ROW) {
    if (sqlite3_column_bytes(st, 0) == IMMU_P256_PUBKEY_SIZE) {
      memcpy(pub, sqlite3_column_blob(st, 0), IMMU_P256_PUBKEY_SIZE);
      r = 1;
    } else {
      r = -1;
    }
  }
  stmt_put(cs, st);
  return r;
}

/* Sign a digest through the host's signer and check the result: a valid
   signature, under the pinned key if one is pinned. Errors: SQLITE_AUTH
   (signer failed, invalid signature, or no signer while a key is pinned),
   SQLITE_PERM (signed by another key than the pinned one). */
static int sign_digest(immu_conn *cs, const uint8_t digest[IMMU_HASH_SIZE],
                       uint8_t sig[IMMU_P256_SIG_MAX], size_t *sig_len, uint8_t pub[IMMU_P256_PUBKEY_SIZE]) {
  uint8_t pinned[IMMU_P256_PUBKEY_SIZE];
  int pin = pinned_key(cs, pinned);
  if (pin < 0) return SQLITE_CORRUPT;
  if (!cs || !cs->signer) return SQLITE_AUTH;
  {
    int i;
    for (i = 0; i < 4; i++)
      if (cs->sigcache[i].valid && memcmp(cs->sigcache[i].digest, digest, IMMU_HASH_SIZE) == 0) {
        memcpy(sig, cs->sigcache[i].sig, cs->sigcache[i].sig_len);
        *sig_len = cs->sigcache[i].sig_len;
        memcpy(pub, cs->sigcache[i].pub, IMMU_P256_PUBKEY_SIZE);
        if (pin && memcmp(pub, pinned, IMMU_P256_PUBKEY_SIZE) != 0) return SQLITE_PERM;
        return SQLITE_OK;
      }
  }
  *sig_len = IMMU_P256_SIG_MAX;
  if (cs->signer(cs->signer_ctx, digest, sig, sig_len, pub) != 0 || *sig_len > IMMU_P256_SIG_MAX ||
      !immu_ecdsa_verify(pub, digest, sig, *sig_len))
    return SQLITE_AUTH;
  if (pin && memcmp(pub, pinned, IMMU_P256_PUBKEY_SIZE) != 0) return SQLITE_PERM;
  {
    int i = cs->sigcache_next;
    cs->sigcache_next = (i + 1) % 4;
    cs->sigcache[i].valid = 1;
    memcpy(cs->sigcache[i].digest, digest, IMMU_HASH_SIZE);
    memcpy(cs->sigcache[i].sig, sig, *sig_len);
    cs->sigcache[i].sig_len = *sig_len;
    memcpy(cs->sigcache[i].pub, pub, IMMU_P256_PUBKEY_SIZE);
  }
  return SQLITE_OK;
}

/* Signature {publicKey = 1, signature = 2} over the state (tx, alh). States
   are signed when the connection has a signer, and must be when a signer key
   is pinned (immu_pin_signer). */
static int pb_signature(immu_conn *cs, buf *b, int field, sqlite3_int64 tx,
                        const uint8_t alh[IMMU_HASH_SIZE]) {
  sqlite3_stmt *st;
  uint8_t digest[IMMU_HASH_SIZE], sig[IMMU_P256_SIG_MAX], pub[IMMU_P256_PUBKEY_SIZE];
  size_t sig_len = sizeof sig;
  buf m = {0, 0, 0, 0};
  int rc;
  if (!cs || !cs->signer) {
    int pin = pinned_key(cs, pub);
    if (pin < 0) return SQLITE_CORRUPT;
    return pin ? SQLITE_AUTH : SQLITE_OK; /* a pinned key requires signatures */
  }
  rc = stmt_get(cs, "SELECT value FROM main._immu_meta WHERE key = 'db_name'", &st);
  if (rc != SQLITE_OK) return rc;
  if (sqlite3_step(st) != SQLITE_ROW) {
    stmt_put(cs, st);
    return SQLITE_CORRUPT;
  }
  immu_state_digest((const char *)sqlite3_column_text(st, 0), (size_t)sqlite3_column_bytes(st, 0), (uint64_t)tx,
                    alh, digest);
  stmt_put(cs, st);
  if ((rc = sign_digest(cs, digest, sig, &sig_len, pub)) != SQLITE_OK) return rc;
  pb_bytes(&m, 1, pub, sizeof pub);
  pb_bytes(&m, 2, sig, sig_len);
  pb_msg(b, field, &m);
  return SQLITE_OK;
}

/* VerifiableTx for tx with a dual proof from the verifier's trusted tx
   (0 = none), with source and target chosen as immudb's client does. The
   signature, if any, is over the target state, which is what immudb's client
   checks after verifying. */
static int pb_verifiable_tx(immu_conn *cs, buf *b, int field, sqlite3_int64 tx,
                            sqlite3_int64 since) {
  tx_hdr h, ht;
  uint8_t alh[IMMU_HASH_SIZE], alh_t[IMMU_HASH_SIZE];
  buf m = {0, 0, 0, 0};
  sqlite3_int64 s, t;
  int rc;
  if ((rc = tx_compute(cs, tx, &h, alh)) != SQLITE_OK) return rc;
  if (since == 0) s = t = tx;
  else if (since <= tx) s = since, t = tx;
  else s = tx, t = since;
  rc = pb_tx(cs, &m, 1, tx, &h.h);
  if (rc == SQLITE_OK) rc = pb_dual_proof(cs, &m, 2, s, t);
  if (rc == SQLITE_OK) rc = tx_compute(cs, t, &ht, alh_t);
  if (rc == SQLITE_OK) rc = pb_signature(cs, &m, 3, t, alh_t);
  if (rc != SQLITE_OK) {
    buf_free(&m);
    return rc;
  }
  pb_msg(b, field, &m);
  return SQLITE_OK;
}

/* Common preconditions of every publication function. with_frozen = 0 skips
   the frozen test (immu_head: an operator needs the exact head to unfreeze). */
/* ---- structure check (P5, decisions phase5.md §3) --------------------------------
   For every ledgered table: the table exists, its generated triggers exist,
   and its columns are the ledger's current columns. Publication refuses
   otherwise, so DROP TABLE, a migration tool that recreates the table, or an
   ALTER TABLE that bypassed immu_alter fail loudly instead of waiting for
   immu_audit. It runs only when the schema cookie or the catalog version
   changed since the last run on this connection, so it costs one cached
   statement per publication call and nothing on the write path. immu_check
   reports the same findings. */

typedef struct {
  const char *check, *status; /* static */
  char *table, *detail, *fix;
} check_row;

typedef struct {
  check_row *r;
  int n, cap, oom;
} check_list;

static void cl_add(check_list *cl, const char *check, const char *status, const char *table, char *detail,
                   char *fix) {
  check_row *r;
  if (cl->n == cl->cap) {
    int cap = cl->cap ? 2 * cl->cap : 8;
    void *p = sqlite3_realloc64(cl->r, (sqlite3_uint64)cap * sizeof *cl->r);
    if (!p) {
      cl->oom = 1;
      sqlite3_free(detail);
      sqlite3_free(fix);
      return;
    }
    cl->r = p;
    cl->cap = cap;
  }
  r = &cl->r[cl->n++];
  r->check = check;
  r->status = status;
  r->table = table ? sqlite3_mprintf("%s", table) : 0;
  r->detail = detail;
  r->fix = fix;
  if ((table && !r->table) || !detail) cl->oom = 1;
}

static void cl_free(check_list *cl) {
  int i;
  for (i = 0; i < cl->n; i++) {
    sqlite3_free(cl->r[i].table);
    sqlite3_free(cl->r[i].detail);
    sqlite3_free(cl->r[i].fix);
  }
  sqlite3_free(cl->r);
  memset(cl, 0, sizeof *cl);
}

/* Read one text column of every row of a query with one text parameter into
   a comma-separated list. */
static int list_names(sqlite3 *db, const char *sql, const char *arg, sqlite3_int64 iarg, int lower, sqlite3_str *out,
                      int *count) {
  sqlite3_stmt *st;
  int rc = sqlite3_prepare_v2(db, sql, -1, &st, 0);
  *count = 0;
  if (rc != SQLITE_OK) return rc;
  if (arg) sqlite3_bind_text(st, 1, arg, -1, SQLITE_TRANSIENT);
  else sqlite3_bind_int64(st, 1, iarg);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    const char *n = (const char *)sqlite3_column_text(st, 0);
    char lc[256];
    size_t i;
    for (i = 0; n && n[i] && i + 1 < sizeof lc; i++) lc[i] = (char)(lower && n[i] >= 'A' && n[i] <= 'Z' ? n[i] + 32 : n[i]);
    lc[i] = 0;
    sqlite3_str_appendf(out, "%s%s", (*count)++ ? ", " : "", lc);
  }
  sqlite3_finalize(st);
  return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

/* Append the structural findings for all ledgered tables to cl. */
static int struct_check(immu_conn *cs, check_list *cl) {
  sqlite3 *db = cs->db;
  sqlite3_stmt *t;
  int rc = sqlite3_prepare_v2(db,
                              "SELECT table_id, name, mode, json(options) FROM main._immu_tables"
                              " WHERE disabled_tx IS NULL ORDER BY table_id",
                              -1, &t, 0);
  if (rc != SQLITE_OK) return rc;
  while (rc == SQLITE_OK && sqlite3_step(t) == SQLITE_ROW) {
    sqlite3_int64 id = sqlite3_column_int64(t, 0), n = 0;
    const char *name = (const char *)sqlite3_column_text(t, 1), *mode = (const char *)sqlite3_column_text(t, 2);
    const char *opts = (const char *)sqlite3_column_text(t, 3);
    int versioned = mode && !strcmp(mode, "versioned"), i, nlive = 0, nled = 0;
    const char *const trig[3] = {"_immu_ai_", versioned ? "_immu_au_" : "_immu_bu_", "_immu_bd_"};
    char *reenable;
    sqlite3_str *live, *led;
    if (!name || !mode) continue;
    reenable = sqlite3_mprintf("SELECT immu_disable('%q'); SELECT immu_enable('%q', '%q'%s%q%s)", name, name, mode,
                               opts && strcmp(opts, "{}") ? ", '" : "", opts && strcmp(opts, "{}") ? opts : "",
                               opts && strcmp(opts, "{}") ? "'" : "");
    if (!reenable) {
      rc = SQLITE_NOMEM;
      break;
    }
    {
      char *q = sqlite3_mprintf("SELECT count(*) FROM main.sqlite_schema WHERE type = 'table' AND lower(name) = '%q'",
                                name);
      rc = q ? query_int_dyn(db, &n, q) : SQLITE_NOMEM;
      sqlite3_free(q);
      if (rc != SQLITE_ROW) {
        sqlite3_free(reenable);
        break;
      }
      rc = SQLITE_OK;
    }
    if (!n) {
      cl_add(cl, "missing_table", "error", name,
             sqlite3_mprintf("ledgered table %s does not exist in the main database (dropped, or renamed outside"
                             " the extension)",
                             name),
             sqlite3_mprintf("restore the table, or if it was dropped on purpose: SELECT immu_disable('%q')", name));
      sqlite3_free(reenable);
      continue;
    }
    for (i = 0; i < 3; i++) {
      char *q = sqlite3_mprintf("SELECT count(*) FROM main.sqlite_schema WHERE type = 'trigger' AND name = '%q%q'"
                                " AND lower(tbl_name) = '%q'",
                                trig[i], name, name);
      rc = q ? query_int_dyn(db, &n, q) : SQLITE_NOMEM;
      sqlite3_free(q);
      if (rc != SQLITE_ROW) break;
      rc = SQLITE_OK;
      if (!n)
        cl_add(cl, "missing_trigger", "error", name,
               sqlite3_mprintf("trigger %s%s of ledgered table %s is missing (dropped, or the table was recreated,"
                               " for example by a migration tool); changes to %s since then are not in the ledger",
                               trig[i], name, name, name),
               sqlite3_mprintf("re-enable the table (records its current rows under a new table id): %s; then"
                               " check SELECT * FROM immu_audit",
                               reenable));
    }
    live = sqlite3_str_new(db);
    led = sqlite3_str_new(db);
    if (rc == SQLITE_OK)
      rc = list_names(db, "SELECT name FROM pragma_table_xinfo(?1, 'main') ORDER BY cid", name, 0, 1, live, &nlive);
    if (rc == SQLITE_OK)
      rc = list_names(db,
                      "SELECT name FROM main._immu_columns WHERE table_id = ?1 AND to_tx IS NULL AND dropped = 0"
                      " ORDER BY col_id",
                      0, id, 0, led, &nled);
    if (rc == SQLITE_OK && (sqlite3_str_errcode(live) || sqlite3_str_errcode(led))) rc = SQLITE_NOMEM;
    if (rc == SQLITE_OK && (nlive != nled || strcmp(sqlite3_str_value(live) ? sqlite3_str_value(live) : "",
                                                    sqlite3_str_value(led) ? sqlite3_str_value(led) : "")))
      cl_add(cl, "schema_drift", "error", name,
             sqlite3_mprintf("%s has the columns (%s), the ledger records (%s): the table was changed without"
                             " immu_alter",
                             name, sqlite3_str_value(live) ? sqlite3_str_value(live) : "",
                             sqlite3_str_value(led) ? sqlite3_str_value(led) : ""),
             sqlite3_mprintf("undo the change and apply it with SELECT immu_alter('%q', 'ALTER TABLE %q ...'), or"
                             " accept the table as it is now: %s",
                             name, name, reenable));
    sqlite3_free(sqlite3_str_finish(live));
    sqlite3_free(sqlite3_str_finish(led));
    sqlite3_free(reenable);
  }
  sqlite3_finalize(t);
  if (rc == SQLITE_OK && cl->oom) rc = SQLITE_NOMEM;
  return rc;
}

/* NULL if the structure is intact, else the message for the first problem
   (owned by cs, valid until the next call). */
static const char *check_structure(immu_conn *cs) {
  sqlite3_stmt *st;
  sqlite3_int64 sv = 0, cv = 0;
  check_list cl;
  int rc;
  if (stmt_get(cs,
               "SELECT (SELECT schema_version FROM pragma_schema_version),"
               " (SELECT value FROM main._immu_meta WHERE key = 'catalog_version')",
               &st) != SQLITE_OK)
    return "immu: the file is not initialised; run SELECT immu_init('<name>') first";
  if (sqlite3_step(st) == SQLITE_ROW) {
    sv = sqlite3_column_int64(st, 0);
    cv = sqlite3_column_int64(st, 1);
  }
  stmt_put(cs, st);
  if (cs->struct_valid && cs->struct_sv == sv && cs->struct_cv == cv) return cs->struct_err;
  sqlite3_free(cs->struct_err);
  cs->struct_err = 0;
  cs->struct_valid = 0;
  memset(&cl, 0, sizeof cl);
  rc = struct_check(cs, &cl);
  if (rc != SQLITE_OK) {
    cl_free(&cl);
    return "immu: publication refused: the structure check failed to run";
  }
  if (cl.n) {
    cs->struct_err = sqlite3_mprintf("immu: publication refused: %s. Fix: %s%s", cl.r[0].detail, cl.r[0].fix,
                                     cl.n > 1 ? " (more problems: SELECT * FROM immu_check)" : "");
    if (!cs->struct_err) {
      cl_free(&cl);
      return "immu: out of memory";
    }
  }
  cl_free(&cl);
  cs->struct_valid = 1;
  cs->struct_sv = sv;
  cs->struct_cv = cv;
  return cs->struct_err;
}

static const char *check_publication_ex(immu_conn *cs, int with_frozen);
static const char *check_publication(immu_conn *cs) { return check_publication_ex(cs, 1); }
static const char *check_publication_ex(immu_conn *cs, int with_frozen) {
  sqlite3 *db = cs->db;
  sqlite3_stmt *st;
  sqlite3_int64 sync = -1;
  if (sqlite3_txn_state(db, "main") == SQLITE_TXN_WRITE)
    return "immu: publication is not allowed inside a write transaction (COMMIT first, then publish)";
  if (stmt_get(cs, "SELECT synchronous FROM pragma_synchronous('main')", &st) == SQLITE_OK) {
    if (sqlite3_step(st) == SQLITE_ROW) sync = sqlite3_column_int64(st, 0);
    stmt_put(cs, st);
  }
  if (sync != 2 && sync != 3)
    return "immu: publication requires PRAGMA synchronous = FULL or EXTRA (run PRAGMA synchronous = FULL; the"
           " extension sets it when it is loaded)";
  /* A frozen ledger publishes nothing: after a detected fork or rollback the
     file's states would spread a conflicting history (decisions phase3-4 §3). */
  if (meta_int(cs, "required_features", 0) & ~(sqlite3_int64)IMMU_FEATURES_KNOWN) return FEATURES_MSG;
  if (with_frozen && meta_int(cs, "frozen", 0) != 0)
    return "immu: the ledger is frozen (the file diverged from a published state; see immu-ship status; an"
           " operator resolves it and calls immu_unfreeze)";
  /* immu_head (with_frozen = 0) skips the structure check too: an operator
     needs the head during recovery, and it publishes no new content. */
  if (with_frozen) return check_structure(cs);
  return 0;
}

static void result_buf(sqlite3_context *ctx, buf *b, int rc) {
  if (rc == SQLITE_OK && b->oom) rc = SQLITE_NOMEM;
  if (rc == SQLITE_NOMEM) sqlite3_result_error_nomem(ctx);
  else if (rc == SQLITE_AUTH)
    sqlite3_result_error(ctx,
                         "immu: signer missing, failed or returned an invalid signature (a key is pinned, so every"
                         " state must be signed: set a signer with immu_set_signer in C, or sign"
                         " immu_state_digest(immu_state('unsigned')) yourself and call immu_attach_signature)",
                         -1);
  else if (rc == SQLITE_PERM)
    sqlite3_result_error(ctx, "immu: the signer's public key is not the pinned signer key (sign with the key"
                              " pinned by immu_pin_signer)", -1);
  else if (rc != SQLITE_OK) {
    char *msg = sqlite3_mprintf("immu: %s", sqlite3_errstr(rc));
    sqlite3_result_error(ctx, msg, -1);
    sqlite3_free(msg);
  } else {
    sqlite3_result_blob64(ctx, b->p, b->n, SQLITE_TRANSIENT);
  }
  buf_free(b);
}

/* immu_state(): ImmutableState of the last committed transaction (unsigned
   until signing is implemented). */
static void fn_state(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *err = check_publication(cs);
  tx_hdr h;
  uint8_t alh[IMMU_HASH_SIZE];
  buf b = {0, 0, 0, 0};
  sqlite3_stmt *st;
  sqlite3_int64 last;
  int rc, unsigned_only = 0;
  /* immu_state('unsigned'): the state without a signature, also when a key
     is pinned, for a host that signs immu_state_digest() itself and then
     calls immu_attach_signature (P4). Not for publishing as it is. */
  if (argc == 1) {
    const char *a = (const char *)sqlite3_value_text(argv[0]);
    if (!a || strcmp(a, "unsigned")) {
      sqlite3_result_error(ctx, "immu: immu_state([ 'unsigned' ]): the only argument is 'unsigned'", -1);
      return;
    }
    unsigned_only = 1;
  }
  if (err) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  last = last_tx_id(cs);
  if (last <= 0) {
    sqlite3_result_error(ctx, last < 0 ? "immu: not initialised; run SELECT immu_init('<name>') first"
                                       : "immu: no committed transactions yet (enable a table and write to it first)",
                         -1);
    return;
  }
  rc = tx_compute(cs, last, &h, alh);
  if (rc == SQLITE_OK) rc = stmt_get(cs, "SELECT value FROM main._immu_meta WHERE key = 'db_name'", &st);
  if (rc == SQLITE_OK) {
    if (sqlite3_step(st) == SQLITE_ROW)
      pb_bytes(&b, 1, sqlite3_column_text(st, 0), (size_t)sqlite3_column_bytes(st, 0));
    stmt_put(cs, st);
    pb_uint(&b, 2, (uint64_t)last);
    pb_bytes(&b, 3, alh, IMMU_HASH_SIZE);
    if (!unsigned_only) rc = pb_signature(cs, &b, 4, last, alh);
  }
  result_buf(ctx, &b, rc);
}

/* immu_verifiable_tx(tx_id, prove_since_tx): VerifiableTx. */
static void fn_verifiable_tx_body(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *err = check_publication(cs);
  sqlite3_int64 tx, since, last;
  buf b = {0, 0, 0, 0}, inner = {0, 0, 0, 0};
  int rc;
  (void)argc;
  if (err) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  tx = sqlite3_value_int64(argv[0]);
  since = sqlite3_value_int64(argv[1]);
  last = last_tx_id(cs);
  if (sqlite3_value_type(argv[0]) != SQLITE_INTEGER || sqlite3_value_type(argv[1]) != SQLITE_INTEGER ||
      tx < 1 || tx > last || since < 0 || since > last) {
    sqlite3_result_error(ctx, "immu: immu_verifiable_tx(tx_id, prove_since_tx): no such transaction", -1);
    return;
  }
  rc = pb_verifiable_tx(cs, &inner, 1, tx, since);
  /* pb_verifiable_tx wraps the message as field 1; unwrap it. */
  if (rc == SQLITE_OK) {
    size_t off = 1;
    uint64_t len = 0;
    int shift = 0;
    while (off < inner.n) {
      len |= (uint64_t)(inner.p[off] & 0x7f) << shift;
      shift += 7;
      if (!(inner.p[off++] & 0x80)) break;
    }
    buf_put(&b, inner.p + off, (size_t)len);
  }
  if (inner.oom) b.oom = 1;
  buf_free(&inner);
  result_buf(ctx, &b, rc);
}

/* fn_verifiable_tx with the per-call proof memo (cs->pm) active. */
static void fn_verifiable_tx(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  struct proof_memo pm;
  if (cs) pm_begin(cs, &pm);
  fn_verifiable_tx_body(ctx, argc, argv);
  if (cs) pm_end(cs);
}

static const char *type_name(int t) {
  switch (t) {
    case T_INTEGER: return "INTEGER";
    case T_FLOAT: return "FLOAT";
    case T_VARCHAR: return "VARCHAR";
    default: return "BLOB";
  }
}

/* R. key of a row of an active ledgered table from its key values (pkv, in
   key order, npk of them). Returns SQLITE_OK with *table_id and *tdp, an
   SQLite error, or SQLITE_ERROR with *err set. */
static int row_key(immu_conn *cs, const char *tname, sqlite3_value **pkv, int npk, buf *rkey,
                   sqlite3_int64 *table_id, struct table_def **tdp, const char **err) {
  struct table_def *td;
  sqlite3_int64 catver = 0;
  int rc = query_int(cs, table_id, "SELECT table_id FROM main._immu_tables WHERE name = lower(?1) AND disabled_tx IS NULL",
                     "t", tname),
      i, j;
  if (rc == SQLITE_DONE) {
    *err = "immu: table is not ledgered";
    return SQLITE_ERROR;
  }
  if (rc == SQLITE_ROW) rc = query_int(cs, &catver, "SELECT value FROM main._immu_meta WHERE key = 'catalog_version'", 0);
  if (rc != SQLITE_ROW) return rc;
  catalog_sync(cs, catver);
  td = table_of(cs, *table_id, err, &rc);
  if (!td) return *err ? SQLITE_ERROR : rc;
  if (npk != td->npk) {
    *err = "immu: wrong number of primary-key values for this table";
    return SQLITE_ERROR;
  }
  buf_u8(rkey, IMMU_SQL_PREFIX);
  buf_put(rkey, "R.", 2);
  buf_u32(rkey, (uint32_t)cs->sql_db_id);
  buf_u32(rkey, (uint32_t)*table_id);
  buf_u32(rkey, 0);
  for (j = 0; j < td->npk; j++)
    for (i = 0; i < td->ncols; i++)
      if (td->cols[i].pk_pos == j)
        if ((*err = check_value(&td->cols[i], pkv[j])) != 0 || (*err = put_key_value(rkey, &td->cols[i], pkv[j])) != 0)
          return SQLITE_ERROR;
  *tdp = td;
  return rkey->oom ? SQLITE_NOMEM : SQLITE_OK;
}

/* Latest committed entry of an R. key. SQLITE_ROW with its tx, deleted flag
   and value hash; SQLITE_DONE if the key was never written. */
static int latest_entry(immu_conn *cs, const buf *rkey, sqlite3_int64 *etx, int *deleted, uint8_t hv[IMMU_HASH_SIZE]) {
  sqlite3_stmt *st;
  int rc = stmt_get(cs, "SELECT tx_id, md, hvalue FROM main._immu_entries WHERE key = CAST(?1 AS BLOB) ORDER BY tx_id DESC LIMIT 1", &st);
  if (rc != SQLITE_OK) return rc;
  sqlite3_bind_blob(st, 1, rkey->p, (int)rkey->n, SQLITE_STATIC);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) {
    *etx = sqlite3_column_int64(st, 0);
    *deleted = sqlite3_column_bytes(st, 1) == 1;
    if (sqlite3_column_bytes(st, 2) != IMMU_HASH_SIZE) rc = SQLITE_CORRUPT;
    else memcpy(hv, sqlite3_column_blob(st, 2), IMMU_HASH_SIZE);
  }
  stmt_put(cs, st);
  return rc;
}

/* VerifiableSQLEntry for the most recent committed entry of rkey (a row of
   table td, named tname by the caller), with the dual proof from since.
   field 0 appends the message's fields to out, else it is field `field`.
   SQLITE_NOTFOUND if the key has no entry. */
static int pb_sql_entry(immu_conn *cs, buf *out, int field, const char *tname, struct table_def *td,
                        sqlite3_int64 table_id, const buf *rkey, sqlite3_int64 since) {
  sqlite3_stmt *st = 0;
  sqlite3_int64 etx = 0, pos = 0, n = 0, max_col = 0;
  buf mkey = {0, 0, 0, 0}, b = {0, 0, 0, 0}, se = {0, 0, 0, 0}, ip = {0, 0, 0, 0};
  hlist terms = {0, 0, 0};
  int rc, i;

  /* M. key, reported as immudb does: 0x02 'M.' tableID(4) indexID(4) then
     the encoded key values twice. */
  buf_u8(&mkey, IMMU_SQL_PREFIX);
  buf_put(&mkey, "M.", 2);
  buf_u32(&mkey, (uint32_t)table_id);
  buf_u32(&mkey, 0);
  buf_put(&mkey, rkey->p + 15, rkey->n - 15);
  buf_put(&mkey, rkey->p + 15, rkey->n - 15);

  /* Latest committed entry for the key. */
  rc = stmt_get(cs, "SELECT tx_id, md, value FROM main._immu_entries WHERE key = CAST(?1 AS BLOB) ORDER BY tx_id DESC LIMIT 1", &st);
  if (rc != SQLITE_OK) goto out;
  sqlite3_bind_blob(st, 1, rkey->p, (int)rkey->n, SQLITE_STATIC);
  rc = sqlite3_step(st);
  if (rc == SQLITE_DONE) {
    rc = SQLITE_NOTFOUND;
    goto out;
  }
  if (rc != SQLITE_ROW) goto out;
  etx = sqlite3_column_int64(st, 0);
  pb_uint(&se, 1, (uint64_t)etx);
  pb_bytes(&se, 2, mkey.p, mkey.n);
  pb_bytes(&se, 3, sqlite3_column_blob(st, 2), (size_t)sqlite3_column_bytes(st, 2));
  rc = pb_kv_metadata(&se, 4, sqlite3_column_blob(st, 1), sqlite3_column_bytes(st, 1));
  stmt_put(cs, st);
  st = 0;
  if (rc != SQLITE_OK) goto out;

  /* Inclusion proof of the entry in its transaction's Eh: the entry's
     position and audit path come with the transaction's header (memoized
     for the VerifiableTx below). */
  {
    tx_hdr eth;
    uint8_t ealh[IMMU_HASH_SIZE], path[64][IMMU_HASH_SIZE];
    size_t plen = 0, k;
    rc = tx_compute_ex(cs, etx, &eth, ealh, rkey, &pos, path, &plen, 1);
    if (rc != SQLITE_OK) goto out;
    n = (sqlite3_int64)eth.h.nentries;
    for (k = 0; k < plen; k++)
      if ((rc = hl_push(&terms, path[k])) != SQLITE_OK) goto out;
  }
  pb_uint(&ip, 1, (uint64_t)pos);
  pb_uint(&ip, 2, (uint64_t)n);
  pb_hlist(&ip, 3, &terms);

  /* VerifiableSQLEntry, fields in number order. */
  pb_msg(&b, 1, &se);
  rc = pb_verifiable_tx(cs, &b, 2, etx, since);
  if (rc != SQLITE_OK) goto out;
  pb_msg(&b, 3, &ip);
  pb_uint(&b, 4, (uint64_t)cs->sql_db_id);
  pb_uint(&b, 5, (uint64_t)table_id);
  /* Maps, entries ordered by key as Go's deterministic marshal orders them. */
  for (i = 0; i < td->ncols; i++) { /* 8: ColNamesById, col_id order */
    buf e = {0, 0, 0, 0};
    const char *cname = 0;
    sqlite3_stmt *q;
    pb_uint(&e, 1, (uint64_t)td->cols[i].col_id);
    if (stmt_get(cs, "SELECT name FROM main._immu_columns WHERE table_id = ?1 AND col_id = ?2 AND to_tx IS NULL", &q) ==
        SQLITE_OK) {
      sqlite3_bind_int64(q, 1, table_id);
      sqlite3_bind_int64(q, 2, td->cols[i].col_id);
      if (sqlite3_step(q) == SQLITE_ROW) cname = (const char *)sqlite3_column_text(q, 0);
      if (cname) pb_bytes(&e, 2, cname, strlen(cname));
      stmt_put(cs, q);
    }
    pb_msg(&b, 8, &e);
  }
  { /* 9: ColIdsByName, keyed "(table.column)", in byte order of the key */
    rc = stmt_get(cs,
                  "SELECT '(' || CAST(?2 AS TEXT) || '.' || name || ')' AS k, col_id FROM main._immu_columns"
                  " WHERE table_id = CAST(?1 AS INTEGER) AND to_tx IS NULL AND dropped = 0 ORDER BY k",
                  &st);
    if (rc != SQLITE_OK) goto out;
    sqlite3_bind_int64(st, 1, table_id);
    sqlite3_bind_text(st, 2, tname, -1, SQLITE_STATIC);
    while (sqlite3_step(st) == SQLITE_ROW) {
      buf e = {0, 0, 0, 0};
      pb_bytes(&e, 1, sqlite3_column_text(st, 0), (size_t)sqlite3_column_bytes(st, 0));
      pb_uint(&e, 2, (uint64_t)sqlite3_column_int64(st, 1));
      pb_msg(&b, 9, &e);
    }
    stmt_put(cs, st);
    st = 0;
  }
  for (i = 0; i < td->ncols; i++) { /* 10: ColTypesById */
    buf e = {0, 0, 0, 0};
    const char *tn = type_name(td->cols[i].type);
    pb_uint(&e, 1, (uint64_t)td->cols[i].col_id);
    pb_bytes(&e, 2, tn, strlen(tn));
    pb_msg(&b, 10, &e);
  }
  for (i = 0; i < td->ncols; i++) { /* 11: ColLenById; map entries keep zero values */
    buf e = {0, 0, 0, 0};
    sqlite3_int64 len = td->cols[i].type == T_INTEGER || td->cols[i].type == T_FLOAT ? 8 : td->cols[i].max_len;
    pb_uint(&e, 1, (uint64_t)td->cols[i].col_id);
    pb_tag(&e, 2, 0);
    pb_varint(&e, (uint64_t)len);
    pb_msg(&b, 11, &e);
  }
  rc = query_int(cs, &max_col, "SELECT coalesce(max(col_id), 0) FROM main._immu_columns WHERE table_id = CAST(?1 AS INTEGER)", "i",
                 table_id);
  if (rc != SQLITE_ROW) goto out;
  pb_uint(&b, 12, (uint64_t)max_col);
  { /* 16: PKIDs, packed, in key order */
    buf pk = {0, 0, 0, 0};
    int j;
    for (j = 0; j < td->npk; j++)
      for (i = 0; i < td->ncols; i++)
        if (td->cols[i].pk_pos == j) pb_varint(&pk, (uint64_t)td->cols[i].col_id);
    pb_len(&b, 16, pk.p, pk.n);
    buf_free(&pk);
  }
  rc = SQLITE_OK;
  if (field) pb_msg(out, field, &b);
  else {
    buf_put(out, b.p, b.n);
    if (b.oom) out->oom = 1;
  }
out:
  if (st) stmt_put(cs, st);
  hl_free(&terms);
  buf_free(&mkey);
  buf_free(&b);
  buf_free(&se);
  buf_free(&ip);
  return rc;
}

/* immu_verifiable_sql_get(table, pk..., prove_since_tx): VerifiableSQLEntry
   for the most recent committed entry of a row (selected by the prover; plan,
   "What a proof establishes"). */
static void fn_verifiable_sql_get_body(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *err = check_publication(cs);
  const char *tname = argc >= 1 ? (const char *)sqlite3_value_text(argv[0]) : 0;
  struct table_def *td;
  sqlite3_int64 table_id = 0, since = argc >= 3 ? sqlite3_value_int64(argv[argc - 1]) : -1, last;
  buf rkey = {0, 0, 0, 0}, b = {0, 0, 0, 0};
  int rc;

  if (err) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  last = last_tx_id(cs);
  if (argc < 3 || !tname || since < 0 || since > last) {
    sqlite3_result_error(ctx, "immu: immu_verifiable_sql_get(table, pk..., prove_since_tx): bad arguments", -1);
    return;
  }
  rc = row_key(cs, tname, argv + 1, argc - 2, &rkey, &table_id, &td, &err);
  if (rc == SQLITE_OK) rc = pb_sql_entry(cs, &b, 0, tname, td, table_id, &rkey, since);
  buf_free(&rkey);
  if (rc == SQLITE_ERROR && err) {
    sqlite3_result_error(ctx, err, -1);
    buf_free(&b);
    return;
  }
  if (rc == SQLITE_NOTFOUND) {
    sqlite3_result_error(ctx, "immu: no entry for this key", -1);
    buf_free(&b);
    return;
  }
  if (rc == SQLITE_ROW || rc == SQLITE_DONE) rc = SQLITE_ERROR;
  result_buf(ctx, &b, rc);
}

/* fn_verifiable_sql_get with the per-call proof memo (cs->pm) active. */
static void fn_verifiable_sql_get(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  struct proof_memo pm;
  if (cs) pm_begin(cs, &pm);
  fn_verifiable_sql_get_body(ctx, argc, argv);
  if (cs) pm_end(cs);
}

/* ImmuLatestClaim for an R. key as of state (last, alh), as field `field`
   of b (0 = the message itself): 1 db, 2 key, 3 tx of the latest entry (0 =
   never written), 4 deleted, 5 state tx, 6 state Alh, 7 Signature. */
static int pb_claim(immu_conn *cs, buf *out, int field, const buf *key, sqlite3_int64 last,
                    const uint8_t alh[IMMU_HASH_SIZE]) {
  buf b = {0, 0, 0, 0}, sg = {0, 0, 0, 0};
  sqlite3_stmt *st;
  sqlite3_int64 etx = 0;
  uint8_t digest[IMMU_HASH_SIZE], sig[IMMU_P256_SIG_MAX], pub[IMMU_P256_PUBKEY_SIZE], hv[IMMU_HASH_SIZE];
  size_t sig_len = 0;
  char name[256] = "";
  int deleted = 0, dbn_len = 0, rc;
  rc = latest_entry(cs, key, &etx, &deleted, hv);
  if (rc == SQLITE_DONE) etx = deleted = 0;
  else if (rc != SQLITE_ROW) return rc;
  rc = stmt_get(cs, "SELECT value FROM main._immu_meta WHERE key = 'db_name'", &st);
  if (rc != SQLITE_OK) return rc;
  if (sqlite3_step(st) == SQLITE_ROW) {
    dbn_len = sqlite3_column_bytes(st, 0);
    if (dbn_len >= (int)sizeof name) dbn_len = 0;
    memcpy(name, sqlite3_column_text(st, 0), (size_t)dbn_len);
  }
  stmt_put(cs, st);
  immu_claim_digest(name, (size_t)dbn_len, key->p, key->n, (uint64_t)etx, deleted, (uint64_t)last, alh, digest);
  rc = sign_digest(cs, digest, sig, &sig_len, pub);
  if (rc != SQLITE_OK) return rc;
  pb_bytes(&b, 1, name, (size_t)dbn_len);
  pb_bytes(&b, 2, key->p, key->n);
  pb_uint(&b, 3, (uint64_t)etx);
  pb_uint(&b, 4, (uint64_t)deleted);
  pb_uint(&b, 5, (uint64_t)last);
  pb_bytes(&b, 6, alh, IMMU_HASH_SIZE);
  pb_bytes(&sg, 1, pub, sizeof pub);
  pb_bytes(&sg, 2, sig, sig_len);
  pb_msg(&b, 7, &sg);
  if (field) pb_msg(out, field, &b);
  else {
    buf_put(out, b.p, b.n);
    if (b.oom) out->oom = 1;
    buf_free(&b);
  }
  return SQLITE_OK;
}

/* immu_latest_claim(table, pk): ImmuLatestClaim, an immu-sqlite message
   (not immudb's). Requires a signer: an unsigned claim proves nothing.
   Accountability, not proof: a false claim is disproved by one inclusion
   proof of a newer entry. */
static void fn_latest_claim(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *err = check_publication(cs);
  const char *tname = argc >= 1 ? (const char *)sqlite3_value_text(argv[0]) : 0;
  buf key = {0, 0, 0, 0}, b = {0, 0, 0, 0};
  sqlite3_int64 table_id = 0, last;
  tx_hdr h;
  uint8_t alh[IMMU_HASH_SIZE];
  struct table_def *td = 0;
  int rc;
  if (err) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  if (!cs->signer) {
    sqlite3_result_error(ctx, "immu: immu_latest_claim needs a signer (immu_set_signer)", -1);
    return;
  }
  last = last_tx_id(cs);
  if (!tname || last <= 0) {
    sqlite3_result_error(ctx, last <= 0 ? "immu: no committed transactions yet" : "immu: bad arguments", -1);
    return;
  }
  rc = row_key(cs, tname, argv + 1, argc - 1, &key, &table_id, &td, &err);
  if (rc == SQLITE_OK) rc = tx_compute(cs, last, &h, alh);
  if (rc == SQLITE_OK) rc = pb_claim(cs, &b, 0, &key, last, alh);
  buf_free(&key);
  if (err && rc == SQLITE_ERROR) {
    sqlite3_result_error(ctx, err, -1);
    buf_free(&b);
    return;
  }
  result_buf(ctx, &b, rc);
}

/* immu_verifiable_latest(table, pk..., trusted_tx): ImmuVerifiableLatest
   (decisions phase3-4 §7), an immu-sqlite message:
     1 state         ImmutableState S = last committed state, signed if a signer is set
     2 state_header  TxHeader of S
     3 consistency   DualProof trusted_tx -> S; absent if trusted_tx is 0 or S
     4 entry         VerifiableSQLEntry of the key's latest entry, dual proof to S;
                     absent if never written
     5 index         ImmuIndexProof against S's root, iff S carries a root
     6 claim         ImmuLatestClaim, iff S carries no root and a signer is set
   Without either 5 or 6 the verifier rejects the answer. "As of S": whether
   S is the newest state needs a freshness source the verifier trusts. */
static void fn_verifiable_latest_body(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *err = check_publication(cs);
  const char *tname = argc >= 1 ? (const char *)sqlite3_value_text(argv[0]) : 0;
  struct table_def *td = 0;
  sqlite3_int64 table_id = 0, trusted = argc >= 3 ? sqlite3_value_int64(argv[argc - 1]) : -1, last, etx = 0;
  buf rkey = {0, 0, 0, 0}, b = {0, 0, 0, 0}, sb = {0, 0, 0, 0};
  sqlite3_stmt *st;
  tx_hdr hs;
  uint8_t alh[IMMU_HASH_SIZE], hv[IMMU_HASH_SIZE];
  int rc, deleted = 0, have;

  if (err) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  last = last_tx_id(cs);
  if (last <= 0) {
    sqlite3_result_error(ctx, last < 0 ? "immu: not initialized" : "immu: no committed transactions yet", -1);
    return;
  }
  if (argc < 3 || !tname || sqlite3_value_type(argv[argc - 1]) != SQLITE_INTEGER || trusted < 0 || trusted > last) {
    sqlite3_result_error(ctx, "immu: immu_verifiable_latest(table, pk..., trusted_tx): bad arguments", -1);
    return;
  }
  rc = row_key(cs, tname, argv + 1, argc - 2, &rkey, &table_id, &td, &err);
  if (rc == SQLITE_OK) rc = tx_compute(cs, last, &hs, alh);
  /* 1 state */
  if (rc == SQLITE_OK) rc = stmt_get(cs, "SELECT value FROM main._immu_meta WHERE key = 'db_name'", &st);
  if (rc == SQLITE_OK) {
    if (sqlite3_step(st) == SQLITE_ROW)
      pb_bytes(&sb, 1, sqlite3_column_text(st, 0), (size_t)sqlite3_column_bytes(st, 0));
    stmt_put(cs, st);
    pb_uint(&sb, 2, (uint64_t)last);
    pb_bytes(&sb, 3, alh, IMMU_HASH_SIZE);
    rc = pb_signature(cs, &sb, 4, last, alh);
    pb_msg(&b, 1, &sb);
  }
  /* 2 state_header, 3 consistency */
  if (rc == SQLITE_OK) {
    pb_tx_header(&b, 2, &hs.h);
    if (trusted > 0 && trusted < last) rc = pb_dual_proof(cs, &b, 3, trusted, last);
  }
  /* 4 entry */
  if (rc == SQLITE_OK) {
    rc = latest_entry(cs, &rkey, &etx, &deleted, hv);
    have = rc == SQLITE_ROW;
    if (rc == SQLITE_ROW || rc == SQLITE_DONE) rc = have ? pb_sql_entry(cs, &b, 4, tname, td, table_id, &rkey, last) : SQLITE_OK;
    /* 5 index or 6 claim */
    if (rc == SQLITE_OK && hs.has_root) rc = index_prove(cs, &b, 5, rkey.p, rkey.n, have, etx, hv, deleted);
    else if (rc == SQLITE_OK && cs->signer) rc = pb_claim(cs, &b, 6, &rkey, last, alh);
  }
  buf_free(&rkey);
  buf_free(&sb);
  if (rc == SQLITE_ERROR && err) {
    sqlite3_result_error(ctx, err, -1);
    buf_free(&b);
    return;
  }
  if (rc == SQLITE_ROW || rc == SQLITE_DONE || rc == SQLITE_NOTFOUND) rc = SQLITE_CORRUPT;
  result_buf(ctx, &b, rc);
}

/* fn_verifiable_latest with the per-call proof memo (cs->pm) active. */
static void fn_verifiable_latest(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  struct proof_memo pm;
  if (cs) pm_begin(cs, &pm);
  fn_verifiable_latest_body(ctx, argc, argv);
  if (cs) pm_end(cs);
}

/* immu_pin_signer(public_key): record the signer's 65-byte public key once.
   From then on publication must be signed, and only by that key. A write;
   the pinned key cannot be changed through SQL (protection triggers). */
static void fn_pin_signer(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  const unsigned char *k = sqlite3_value_blob(argv[0]);
  int rc;
  (void)argc;
  if (sqlite3_value_type(argv[0]) != SQLITE_BLOB || sqlite3_value_bytes(argv[0]) != IMMU_P256_PUBKEY_SIZE ||
      k[0] != 0x04) {
    sqlite3_result_error(ctx, "immu: immu_pin_signer needs a 65-byte uncompressed P-256 public key", -1);
    return;
  }
  rc = exec_args(cs, "INSERT INTO main._immu_meta (key, value) VALUES ('signer_public_key', ?1)", "b", k,
                 IMMU_P256_PUBKEY_SIZE);
  if (rc == SQLITE_CONSTRAINT) {
    sqlite3_result_error(ctx, "immu: a signer key is already pinned", -1);
    return;
  }
  if (rc != SQLITE_OK) {
    sqlite3_result_error(ctx, sqlite3_errmsg(db), -1);
    return;
  }
  sqlite3_result_int(ctx, 1);
}

/* ---- _immu_stmt_cache: eponymous virtual table that owns the statement cache --- */

#ifndef SQLITE_OMIT_VIRTUALTABLE
static void cache_clear(immu_conn *cs) {
  int i;
  for (i = 0; i < cs->ncache; i++) sqlite3_finalize(cs->cache[i].st);
  cs->ncache = 0;
}

typedef struct {
  sqlite3_vtab base;
  immu_conn *cs;
} cache_vtab;

static int cache_connect(sqlite3 *db, void *aux, int argc, const char *const *argv, sqlite3_vtab **pp,
                         char **err) {
  cache_vtab *v;
  int rc;
  (void)argc;
  (void)argv;
  (void)err;
  rc = sqlite3_declare_vtab(db, "CREATE TABLE x(unused)");
  if (rc != SQLITE_OK) return rc;
  sqlite3_vtab_config(db, SQLITE_VTAB_DIRECTONLY);
  v = sqlite3_malloc(sizeof *v);
  if (!v) return SQLITE_NOMEM;
  memset(v, 0, sizeof *v);
  v->cs = aux;
  v->cs->anchored = 1;
  *pp = &v->base;
  return SQLITE_OK;
}

static int cache_disconnect(sqlite3_vtab *p) {
  cache_vtab *v = (cache_vtab *)p;
  cache_clear(v->cs);
  catalog_clear(v->cs); /* finalizes the per-table row statements before close */
  v->cs->anchored = 0;
  sqlite3_free(v);
  return SQLITE_OK;
}

static int cache_best_index(sqlite3_vtab *p, sqlite3_index_info *info) {
  (void)p;
  info->estimatedCost = 1;
  return SQLITE_OK;
}

static int cache_open(sqlite3_vtab *p, sqlite3_vtab_cursor **pc) {
  sqlite3_vtab_cursor *c = sqlite3_malloc(sizeof *c);
  (void)p;
  if (!c) return SQLITE_NOMEM;
  memset(c, 0, sizeof *c);
  *pc = c;
  return SQLITE_OK;
}

static int cache_close(sqlite3_vtab_cursor *c) {
  sqlite3_free(c);
  return SQLITE_OK;
}

static int cache_filter(sqlite3_vtab_cursor *c, int n, const char *s, int argc, sqlite3_value **argv) {
  (void)c;
  (void)n;
  (void)s;
  (void)argc;
  (void)argv;
  return SQLITE_OK;
}

static int cache_next(sqlite3_vtab_cursor *c) {
  (void)c;
  return SQLITE_OK;
}

static int cache_eof(sqlite3_vtab_cursor *c) {
  (void)c;
  return 1; /* always empty */
}

static int cache_column(sqlite3_vtab_cursor *c, sqlite3_context *ctx, int i) {
  (void)c;
  (void)i;
  sqlite3_result_null(ctx);
  return SQLITE_OK;
}

static int cache_rowid(sqlite3_vtab_cursor *c, sqlite3_int64 *r) {
  (void)c;
  *r = 0;
  return SQLITE_OK;
}

/* Eponymous-only (no xCreate). */
static sqlite3_module cache_module = {
    .xConnect = cache_connect,
    .xBestIndex = cache_best_index,
    .xDisconnect = cache_disconnect,
    .xDestroy = cache_disconnect,
    .xOpen = cache_open,
    .xClose = cache_close,
    .xFilter = cache_filter,
    .xNext = cache_next,
    .xEof = cache_eof,
    .xColumn = cache_column,
    .xRowid = cache_rowid,
    /* xCreate 0: eponymous-only. Members not named stay 0; designated
       initializers also compile against older sqlite3.h (3.37 has fewer
       sqlite3_module members). */
};
#endif


/* ---- catalog: immu_enable, immu_backfill, immu_disable, immu_alter --------
   Catalog entries are written exactly as immudb writes them (pinned by
   tests/vectors/sql2.json): CTL.INDEX for the primary key, one CTL.COLUMN
   per column, CTL.TABLE; ALTER writes one CTL.COLUMN; DROP TABLE deletes
   them. Decisions: docs/decisions/phase2.md. */

/* 0x02 'CTL.' kind '.' dbID(4) tableID(4) */
static void ctl_key(buf *b, const char *kind, sqlite3_int64 db_id, sqlite3_int64 table_id) {
  buf_u8(b, IMMU_SQL_PREFIX);
  buf_put(b, "CTL.", 4);
  buf_put(b, kind, strlen(kind));
  buf_u8(b, '.');
  buf_u32(b, (uint32_t)db_id);
  buf_u32(b, (uint32_t)table_id);
}

static const char *type_name(int t);

/* Catalog maxLen: 8 for INTEGER and FLOAT, the declared maximum or 0. */
static sqlite3_int64 cat_max_len(int type, sqlite3_int64 max_len) {
  return type == T_INTEGER || type == T_FLOAT ? 8 : max_len;
}

/* CTL.COLUMN entry: key ... colID(4) TYPE, value flags(1) maxLen(4) name.
   Flag bit 0 = NOT NULL, never set on key columns (as immudb). */
static int put_column_entry(sqlite3 *db, immu_conn *cs, sqlite3_int64 table_id, sqlite3_int64 col_id, int type,
                            sqlite3_int64 max_len, int not_null, const char *name, int deleted, char **msg) {
  buf k = {0, 0, 0, 0}, v = {0, 0, 0, 0};
  int rc;
  ctl_key(&k, "COLUMN", cs->sql_db_id, table_id);
  buf_u32(&k, (uint32_t)col_id);
  buf_put(&k, type_name(type), strlen(type_name(type)));
  if (!deleted) {
    buf_u8(&v, not_null ? 1 : 0);
    buf_u32(&v, (uint32_t)cat_max_len(type, max_len));
    buf_put(&v, name, strlen(name));
  }
  rc = k.oom || v.oom ? SQLITE_NOMEM : put_entry(db, cs, &k, deleted, &v, 0, msg);
  buf_free(&k);
  buf_free(&v);
  return rc;
}

/* All catalog entries of a table from _immu_columns, as CREATE TABLE writes
   them, or (deleted) as DROP TABLE deletes them. */
static int put_table_entries(sqlite3 *db, immu_conn *cs, sqlite3_int64 table_id, const char *name, int deleted,
                             char **msg) {
  buf k = {0, 0, 0, 0}, v = {0, 0, 0, 0};
  sqlite3_stmt *st;
  int rc;
  /* CTL.INDEX: unique(1) then {colID(4) order(1)=0} in key order. */
  ctl_key(&k, "INDEX", cs->sql_db_id, table_id);
  buf_u32(&k, 0);
  if (!deleted) buf_u8(&v, 1);
  rc = stmt_get(cs,
                "SELECT col_id FROM main._immu_columns WHERE table_id = CAST(?1 AS INTEGER) AND to_tx IS NULL"
                " AND dropped = 0 AND pk_pos IS NOT NULL ORDER BY pk_pos",
                &st);
  if (rc != SQLITE_OK) goto out;
  sqlite3_bind_int64(st, 1, table_id);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW)
    if (!deleted) {
      buf_u32(&v, (uint32_t)sqlite3_column_int64(st, 0));
      buf_u8(&v, 0);
    }
  stmt_put(cs, st);
  if (rc != SQLITE_DONE) goto out;
  rc = put_entry(db, cs, &k, deleted, &v, 0, msg);
  if (rc != SQLITE_OK) goto out;
  /* CTL.COLUMN per current column. */
  rc = stmt_get(cs,
                "SELECT col_id, type, coalesce(max_len, 0), nullable, pk_pos IS NOT NULL, name FROM main._immu_columns"
                " WHERE table_id = CAST(?1 AS INTEGER) AND to_tx IS NULL AND dropped = 0 ORDER BY col_id",
                &st);
  if (rc != SQLITE_OK) goto out;
  sqlite3_bind_int64(st, 1, table_id);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    rc = put_column_entry(db, cs, table_id, sqlite3_column_int64(st, 0),
                          type_code((const char *)sqlite3_column_text(st, 1)), sqlite3_column_int64(st, 2),
                          !sqlite3_column_int(st, 3) && !sqlite3_column_int(st, 4),
                          (const char *)sqlite3_column_text(st, 5), deleted, msg);
    if (rc != SQLITE_OK) break;
  }
  stmt_put(cs, st);
  if (rc != SQLITE_DONE) goto out;
  /* CTL.TABLE: the table name. */
  buf_free(&k);
  buf_free(&v);
  ctl_key(&k, "TABLE", cs->sql_db_id, table_id);
  if (!deleted) buf_put(&v, name, strlen(name));
  rc = put_entry(db, cs, &k, deleted, &v, 0, msg);
out:
  buf_free(&k);
  buf_free(&v);
  return rc;
}

/* immudb identifiers: [A-Za-z_][A-Za-z0-9_]*, lower-cased into lc. */
static int ident_ok(const char *n, char *lc, size_t cap) {
  size_t i;
  if (!n || !*n || strlen(n) >= cap) return 0;
  for (i = 0; n[i]; i++) {
    char c = n[i];
    int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || (i > 0 && c >= '0' && c <= '9');
    if (!ok) return 0;
    lc[i] = (char)(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  }
  lc[i] = 0;
  return 1;
}

/* SQLite column -> immudb type. STRICT: exact names. Otherwise SQLite's
   affinity rules (datatype3 section 3.1); override from column_types.
   Returns T_* or 0 (no mapping). */
static int map_type(const char *decl, int strict) {
  char up[64];
  size_t i;
  if (!decl) decl = "";
  for (i = 0; decl[i] && i < sizeof up - 1; i++) up[i] = (char)(decl[i] >= 'a' && decl[i] <= 'z' ? decl[i] - 32 : decl[i]);
  up[i] = 0;
  if (strict) {
    if (!strcmp(up, "INTEGER") || !strcmp(up, "INT")) return T_INTEGER;
    if (!strcmp(up, "REAL")) return T_FLOAT;
    if (!strcmp(up, "TEXT")) return T_VARCHAR;
    if (!strcmp(up, "BLOB")) return T_BLOB;
    return 0;
  }
  if (strstr(up, "INT")) return T_INTEGER;
  if (strstr(up, "CHAR") || strstr(up, "CLOB") || strstr(up, "TEXT")) return T_VARCHAR;
  if (!strcmp(up, "BLOB")) return T_BLOB;
  if (strstr(up, "REAL") || strstr(up, "FLOA") || strstr(up, "DOUB")) return T_FLOAT;
  return 0;
}

/* Run fn inside a savepoint: all or nothing, in autocommit or inside the
   caller's transaction. */
static int savepoint_begin(sqlite3 *db) { return sqlite3_exec(db, "SAVEPOINT immu_admin", 0, 0, 0); }
/* The rollback clears SQLite's message: keep it first. */
static void keep_errmsg(sqlite3 *db, int rc, char **msg) {
  if (rc != SQLITE_OK && rc != SQLITE_NOMEM && !*msg) *msg = sqlite3_mprintf("immu: %s", sqlite3_errmsg(db));
}

static void savepoint_end(sqlite3 *db, int ok) {
  if (!ok) sqlite3_exec(db, "ROLLBACK TO immu_admin", 0, 0, 0);
  sqlite3_exec(db, "RELEASE immu_admin", 0, 0, 0);
}

/* The generated triggers (plan, "Generated triggers"), key-only (P1). */
static int create_triggers(sqlite3 *db, sqlite3_int64 table_id, const char *tname, int versioned,
                           char **const keys, int npk) {
  sqlite3_str *q = sqlite3_str_new(db);
  char *sql;
  int i, rc;
  sqlite3_str_appendf(q, "CREATE TRIGGER main.\"_immu_ai_%w\" AFTER INSERT ON \"%w\" BEGIN SELECT immu_record(%lld, 1",
                      tname, tname, (long long)table_id);
  for (i = 0; i < npk; i++) sqlite3_str_appendf(q, ", NEW.\"%w\"", keys[i]);
  sqlite3_str_appendall(q, "); END;");
  if (versioned) {
    sqlite3_str_appendf(q, "CREATE TRIGGER main.\"_immu_au_%w\" AFTER UPDATE ON \"%w\" BEGIN SELECT RAISE(ABORT,"
                           " 'immu: primary key change not supported') WHERE ", tname, tname);
    for (i = 0; i < npk; i++) sqlite3_str_appendf(q, "%sOLD.\"%w\" IS NOT NEW.\"%w\"", i ? " OR " : "", keys[i], keys[i]);
    sqlite3_str_appendf(q, "; SELECT immu_record(%lld, 2", (long long)table_id);
    for (i = 0; i < npk; i++) sqlite3_str_appendf(q, ", NEW.\"%w\"", keys[i]);
    sqlite3_str_appendall(q, "); END;");
    sqlite3_str_appendf(q, "CREATE TRIGGER main.\"_immu_bd_%w\" BEFORE DELETE ON \"%w\" BEGIN SELECT immu_record(%lld, 3",
                        tname, tname, (long long)table_id);
    for (i = 0; i < npk; i++) sqlite3_str_appendf(q, ", OLD.\"%w\"", keys[i]);
    sqlite3_str_appendall(q, "); END;");
  } else {
    sqlite3_str_appendf(q, "CREATE TRIGGER main.\"_immu_bu_%w\" BEFORE UPDATE ON \"%w\" BEGIN SELECT RAISE(ABORT,"
                           " 'immu: %w is append-only'); END;", tname, tname, tname);
    sqlite3_str_appendf(q, "CREATE TRIGGER main.\"_immu_bd_%w\" BEFORE DELETE ON \"%w\" BEGIN SELECT RAISE(ABORT,"
                           " 'immu: %w is append-only'); END;", tname, tname, tname);
  }
  sql = sqlite3_str_finish(q);
  if (!sql) return SQLITE_NOMEM;
  rc = sqlite3_exec(db, sql, 0, 0, 0);
  sqlite3_free(sql);
  return rc;
}

static int drop_triggers(sqlite3 *db, const char *tname) {
  char *sql = sqlite3_mprintf("DROP TRIGGER IF EXISTS main.\"_immu_ai_%w\"; DROP TRIGGER IF EXISTS main.\"_immu_au_%w\";"
                              " DROP TRIGGER IF EXISTS main.\"_immu_bu_%w\"; DROP TRIGGER IF EXISTS main.\"_immu_bd_%w\";",
                              tname, tname, tname, tname);
  int rc;
  if (!sql) return SQLITE_NOMEM;
  rc = sqlite3_exec(db, sql, 0, 0, 0);
  sqlite3_free(sql);
  return rc;
}

/* Refresh the catalog cache after this connection changed the catalog. */
static void catalog_refresh(immu_conn *cs) {
  sqlite3_int64 catver = 0;
  if (query_int(cs, &catver, "SELECT value FROM main._immu_meta WHERE key = 'catalog_version'", 0) == SQLITE_ROW)
    catalog_sync(cs, catver);
}

/* Record up to `limit` rows of a table after cursor `after` (NULL = from
   the start) in key order, skipping keys that already have an entry since
   the table was enabled. Sets *last to the encoded key of the last row
   examined (empty when none) and returns the count examined via *examined. */
static int backfill_rows(sqlite3 *db, immu_conn *cs, struct table_def *td, sqlite3_int64 enabled_tx,
                         const buf *after, sqlite3_int64 limit, sqlite3_int64 *examined, buf *last, char **msg) {
  sqlite3_str *q = sqlite3_str_new(db);
  sqlite3_stmt *st = 0;
  sqlite3_value **colv = 0, **pkv = 0;
  char *sql;
  int i, j, rc = SQLITE_OK;
  *examined = 0;
  sqlite3_str_appendall(q, "SELECT ");
  for (i = 0; i < td->ncols; i++) sqlite3_str_appendf(q, "%simmu_t.\"%w\"", i ? ", " : "", td->cols[i].name);
  sqlite3_str_appendf(q, " FROM main.\"%w\" AS immu_t", td->name);
  if (after && after->n) { /* rows after the cursor: (k1, ...) > (?1, ...) */
    sqlite3_str_appendall(q, " WHERE (");
    for (j = 0; j < td->npk; j++)
      for (i = 0; i < td->ncols; i++)
        if (td->cols[i].pk_pos == j) sqlite3_str_appendf(q, "%simmu_t.\"%w\"", j ? ", " : "", td->cols[i].name);
    sqlite3_str_appendall(q, ") > (");
    for (j = 0; j < td->npk; j++) sqlite3_str_appendf(q, "%s?%d", j ? ", " : "", j + 1);
    sqlite3_str_appendall(q, ")");
  }
  sqlite3_str_appendall(q, " ORDER BY ");
  for (j = 0; j < td->npk; j++)
    for (i = 0; i < td->ncols; i++)
      if (td->cols[i].pk_pos == j) sqlite3_str_appendf(q, "%simmu_t.\"%w\"", j ? ", " : "", td->cols[i].name);
  sql = sqlite3_str_finish(q);
  if (!sql) return SQLITE_NOMEM;
  rc = sqlite3_prepare_v2(db, sql, -1, &st, 0);
  sqlite3_free(sql);
  if (rc != SQLITE_OK) return rc;
  if (after && after->n) { /* decode the cursor key: 15-byte prefix, then 0x80 + value per key column */
    size_t off = 15;
    for (j = 0; j < td->npk; j++)
      for (i = 0; i < td->ncols; i++) {
        if (td->cols[i].pk_pos != j) continue;
        if (off >= after->n || after->p[off] != 0x80) {
          sqlite3_finalize(st);
          return SQLITE_CORRUPT;
        }
        off++;
        if (td->cols[i].type == T_INTEGER && off + 8 <= after->n) {
          uint64_t u = 0;
          int b;
          for (b = 0; b < 8; b++) u = (u << 8) | after->p[off + b];
          sqlite3_bind_int64(st, j + 1, (sqlite3_int64)(u ^ ((uint64_t)1 << 63)));
          off += 8;
        } else if (td->cols[i].type == T_VARCHAR && off + (size_t)td->cols[i].max_len + 4 <= after->n) {
          size_t ml = (size_t)td->cols[i].max_len, n = ((size_t)after->p[off + ml] << 24) |
                      ((size_t)after->p[off + ml + 1] << 16) | ((size_t)after->p[off + ml + 2] << 8) | after->p[off + ml + 3];
          if (n > ml) {
            sqlite3_finalize(st);
            return SQLITE_CORRUPT;
          }
          sqlite3_bind_text(st, j + 1, (const char *)after->p + off, (int)n, SQLITE_TRANSIENT);
          off += ml + 4;
        } else {
          sqlite3_finalize(st);
          return SQLITE_CORRUPT;
        }
      }
  }
  /* The chunk's index changes are applied together, before this call
     returns (immu_index.c, "Batching"). */
  index_batch_begin(cs);
  colv = sqlite3_malloc64((sqlite3_uint64)td->ncols * sizeof *colv);
  pkv = sqlite3_malloc64((sqlite3_uint64)td->npk * sizeof *pkv);
  if (!colv || !pkv) {
    rc = SQLITE_NOMEM;
    goto out;
  }
  while (*examined < limit && (rc = sqlite3_step(st)) == SQLITE_ROW) {
    buf key = {0, 0, 0, 0};
    sqlite3_int64 have = 0;
    for (i = 0; i < td->ncols; i++) colv[i] = sqlite3_column_value(st, i);
    for (i = 0; i < td->ncols; i++)
      if (td->cols[i].pk_pos >= 0) pkv[td->cols[i].pk_pos] = colv[i];
    /* The row's encoded key, for the cursor (key order = SQLite order). */
    buf_u8(&key, IMMU_SQL_PREFIX);
    buf_put(&key, "R.", 2);
    buf_u32(&key, (uint32_t)cs->sql_db_id);
    buf_u32(&key, (uint32_t)td->table_id);
    buf_u32(&key, 0);
    for (j = 0; j < td->npk; j++)
      for (i = 0; i < td->ncols; i++)
        if (td->cols[i].pk_pos == j) {
          const char *e = check_value(&td->cols[i], pkv[j]);
          if (!e) e = put_key_value(&key, &td->cols[i], pkv[j]);
          if (e) {
            *msg = sqlite3_mprintf("immu: %s.%s: %s", td->name, td->cols[i].name, e);
            buf_free(&key);
            rc = SQLITE_CONSTRAINT;
            goto out;
          }
        }
    (*examined)++;
    buf_free(last);
    buf_put(last, key.p, key.n);
    rc = query_int(cs, &have, "SELECT count(*) FROM main._immu_entries WHERE key = ?1 AND tx_id >= ?2", "bi", key.p,
                   (int)key.n, enabled_tx);
    buf_free(&key);
    if (rc != SQLITE_ROW) goto out;
    rc = SQLITE_OK;
    if (have) continue; /* a trigger already recorded its current state */
    {
      sqlite3_value **dup = sqlite3_malloc64((sqlite3_uint64)td->ncols * sizeof *dup);
      sqlite3_value **dpk = sqlite3_malloc64((sqlite3_uint64)td->npk * sizeof *dpk);
      int ok = dup && dpk;
      if (dup) memset(dup, 0, (size_t)td->ncols * sizeof *dup);
      for (i = 0; ok && i < td->ncols; i++) ok = (dup[i] = sqlite3_value_dup(colv[i])) != 0;
      if (ok) {
        for (i = 0; i < td->ncols; i++)
          if (td->cols[i].pk_pos >= 0) dpk[td->cols[i].pk_pos] = dup[i];
        rc = record_change(db, cs, td, IMMU_OP_INSERT, dpk, dup, msg);
      } else {
        rc = SQLITE_NOMEM;
      }
      if (dup)
        for (i = 0; i < td->ncols; i++) sqlite3_value_free(dup[i]);
      sqlite3_free(dup);
      sqlite3_free(dpk);
      if (rc != SQLITE_OK) goto out;
    }
  }
  if (rc == SQLITE_DONE || rc == SQLITE_ROW) rc = SQLITE_OK;
out:
  sqlite3_finalize(st);
  sqlite3_free(colv);
  sqlite3_free(pkv);
  return index_batch_end(cs, rc);
}

static int admin_error(sqlite3_context *ctx, sqlite3 *db, int rc, char *msg) {
  if (msg) result_error_rc(ctx, msg, rc);
  else if (rc == SQLITE_NOMEM) sqlite3_result_error_nomem(ctx);
  else {
    char *m = sqlite3_mprintf("immu: %s", sqlite3_errmsg(db));
    result_error_rc(ctx, m ? m : "immu: out of memory", rc);
    sqlite3_free(m);
  }
  sqlite3_free(msg);
  return 0;
}

/* immu_enable(table [, mode [, options]]) -> table_id. Decisions:
   docs/decisions/phase2.md section 1. Idempotent with the same mode and
   options. */
static void fn_enable(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *tname_in = (const char *)sqlite3_value_text(argv[0]);
  const char *mode = argc > 1 && sqlite3_value_type(argv[1]) != SQLITE_NULL ? (const char *)sqlite3_value_text(argv[1])
                                                                          : "versioned";
  const char *opts = argc > 2 && sqlite3_value_type(argv[2]) != SQLITE_NULL ? (const char *)sqlite3_value_text(argv[2])
                                                                          : 0;
  char tname[256], *msg = 0, *opts_norm = 0, *keys[64];
  const char *err;
  sqlite3_str *why = 0;
  sqlite3_stmt *st = 0;
  sqlite3_int64 table_id = 0, existing = 0, nrows = 0, n_entries = 0, examined = 0;
  int rc = SQLITE_OK, strict = 0, ncols = 0, npk = 0, chunked = 0, i, ok = 0, in_sp = 0;
  struct {
    char name[256];
    int type, notnull, pk;
    sqlite3_int64 max_len;
  } col[200];
  buf last = {0, 0, 0, 0};

  if (!tname_in || !ident_ok(tname_in, tname, sizeof tname)) {
    sqlite3_result_error(ctx, "immu: enable: table names must be immudb identifiers [A-Za-z_][A-Za-z0-9_]*", -1);
    return;
  }
  if (!mode || (strcmp(mode, "versioned") && strcmp(mode, "append_only"))) {
    sqlite3_result_error(ctx, "immu: enable: mode must be 'versioned' or 'append_only'", -1);
    return;
  }
  if (!strncmp(tname, "sqlite_", 7) || !strncmp(tname, "_immu_", 6)) {
    sqlite3_result_error(ctx, "immu: enable: internal tables cannot be ledgered", -1);
    return;
  }
  if (!is_initialized(cs)) {
    sqlite3_result_error(ctx, "immu: the file is not initialised; run SELECT immu_init('<name>') first", -1);
    return;
  }
  if ((err = check_settings(cs)) != 0) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  /* Options, normalized with SQLite's json(). */
  if (opts) {
    sqlite3_int64 isobj = 0;
    rc = query_int(cs, &isobj, "SELECT json_valid(?1) AND json_type(?1) = 'object'", "t", opts);
    if (rc != SQLITE_ROW || !isobj) {
      sqlite3_result_error(ctx, "immu: enable: options must be a JSON object", -1);
      return;
    }
  }
  why = sqlite3_str_new(db);

  /* Already enabled? Same mode and options: no-op. */
  rc = stmt_get(cs, "SELECT table_id, mode, json(options) FROM main._immu_tables"
                    " WHERE name = ?1 AND disabled_tx IS NULL", &st);
  if (rc != SQLITE_OK) goto sqlerr;
  sqlite3_bind_text(st, 1, tname, -1, SQLITE_STATIC);
  if (sqlite3_step(st) == SQLITE_ROW) {
    sqlite3_int64 same = 0;
    existing = sqlite3_column_int64(st, 0);
    if (strcmp((const char *)sqlite3_column_text(st, 1), mode) == 0)
      query_int(cs, &same, "SELECT json(?1) = ?2", "tt", opts ? opts : "{}", (const char *)sqlite3_column_text(st, 2));
    stmt_put(cs, st);
    st = 0;
    if (!same) {
      msg = sqlite3_mprintf("immu: enable %s: already enabled with other settings; changing mode or options is"
                            " not supported (immu_disable, then immu_enable)", tname);
      goto fail;
    }
    sqlite3_result_int64(ctx, existing);
    sqlite3_free(sqlite3_str_finish(why));
    return;
  }
  stmt_put(cs, st);
  st = 0;

  /* The table: kind and columns. */
  rc = sqlite3_prepare_v2(db, "SELECT type, strict FROM pragma_table_list WHERE schema = 'main' AND name = ?1 COLLATE NOCASE",
                          -1, &st, 0);
  if (rc != SQLITE_OK) goto sqlerr;
  sqlite3_bind_text(st, 1, tname, -1, SQLITE_STATIC);
  if (sqlite3_step(st) != SQLITE_ROW) {
    sqlite3_finalize(st);
    st = 0;
    msg = sqlite3_mprintf("immu: enable %s: no such table in the main database (create it first; tables in"
                          " attached databases cannot be ledgered)", tname);
    goto fail;
  }
  if (strcmp((const char *)sqlite3_column_text(st, 0), "table") != 0)
    sqlite3_str_appendf(why, "; it is a %s, not an ordinary table (ledger the underlying table instead)",
                        (const char *)sqlite3_column_text(st, 0));
  strict = sqlite3_column_int(st, 1);
  sqlite3_finalize(st);
  st = 0;
  rc = sqlite3_prepare_v2(db, "SELECT name, type, \"notnull\", pk, hidden FROM pragma_table_xinfo(?1, 'main') ORDER BY cid",
                          -1, &st, 0);
  if (rc != SQLITE_OK) goto sqlerr;
  sqlite3_bind_text(st, 1, tname, -1, SQLITE_STATIC);
  while (sqlite3_step(st) == SQLITE_ROW) {
    const char *cn = (const char *)sqlite3_column_text(st, 0), *ct = (const char *)sqlite3_column_text(st, 1);
    if (ncols >= (int)(sizeof col / sizeof col[0])) {
      sqlite3_str_appendf(why, "; more than %d columns (split the table)", (int)(sizeof col / sizeof col[0]));
      break;
    }
    memset(&col[ncols], 0, sizeof col[ncols]);
    if (!ident_ok(cn, col[ncols].name, sizeof col[ncols].name))
      sqlite3_str_appendf(why, "; column \"%s\": immudb identifiers are [A-Za-z_][A-Za-z0-9_]* (rename it with"
                               " ALTER TABLE ... RENAME COLUMN)", cn ? cn : "");
    else if (!strcmp(col[ncols].name, "_rev") || !strcmp(col[ncols].name, "_tx_metadata") ||
             !strcmp(col[ncols].name, "_diff_action"))
      sqlite3_str_appendf(why, "; column %s: reserved by immudb (rename it)", col[ncols].name);
    if (sqlite3_column_int(st, 4) >= 2)
      sqlite3_str_appendf(why, "; column %s: generated columns are not supported (make it an ordinary column)", cn);
    col[ncols].type = map_type(ct, strict);
    col[ncols].notnull = sqlite3_column_int(st, 2);
    col[ncols].pk = sqlite3_column_int(st, 3);
    ncols++;
  }
  sqlite3_finalize(st);
  st = 0;

  /* Options: max_len, backfill, column_types. */
  if (opts) {
    rc = sqlite3_prepare_v2(db, "SELECT key, type, value FROM json_each(?1)", -1, &st, 0);
    if (rc != SQLITE_OK) goto sqlerr;
    sqlite3_bind_text(st, 1, opts, -1, SQLITE_STATIC);
    while (sqlite3_step(st) == SQLITE_ROW) {
      const char *k = (const char *)sqlite3_column_text(st, 0), *ty = (const char *)sqlite3_column_text(st, 1);
      if (!strcmp(k, "backfill")) {
        const char *v = (const char *)sqlite3_column_text(st, 2);
        if (!strcmp(ty, "text") && !strcmp(v, "chunked")) chunked = 1;
        else if (!(!strcmp(ty, "text") && !strcmp(v, "inline")))
          sqlite3_str_appendall(why, "; option backfill must be \"inline\" or \"chunked\"");
      } else if (!strcmp(k, "max_len") || !strcmp(k, "column_types")) {
        sqlite3_stmt *in;
        int is_len = !strcmp(k, "max_len");
        if (strcmp(ty, "object")) {
          sqlite3_str_appendf(why, "; option %s must be an object", k);
          continue;
        }
        if (!is_len && strict) sqlite3_str_appendall(why, "; option column_types is only for non-STRICT tables");
        if (sqlite3_prepare_v2(db, "SELECT key, type, value FROM json_each(?1, ?2)", -1, &in, 0) != SQLITE_OK) continue;
        sqlite3_bind_text(in, 1, opts, -1, SQLITE_STATIC);
        sqlite3_bind_text(in, 2, is_len ? "$.max_len" : "$.column_types", -1, SQLITE_STATIC);
        while (sqlite3_step(in) == SQLITE_ROW) {
          char lc[256];
          const char *cn = (const char *)sqlite3_column_text(in, 0), *vt = (const char *)sqlite3_column_text(in, 1);
          int c = -1;
          if (ident_ok(cn, lc, sizeof lc))
            for (i = 0; i < ncols; i++)
              if (!strcmp(col[i].name, lc)) c = i;
          if (c < 0) {
            sqlite3_str_appendf(why, "; option %s: no column \"%s\"", k, cn);
            continue;
          }
          if (is_len) {
            if (strcmp(vt, "integer") || sqlite3_column_int64(in, 2) < 1)
              sqlite3_str_appendf(why, "; option max_len.%s must be a positive integer", lc);
            else if (sqlite3_column_int64(in, 2) > cs->max_value)
              sqlite3_str_appendf(why, "; option max_len.%s: over immudb's value limit of %lld", lc, (long long)cs->max_value);
            else
              col[c].max_len = sqlite3_column_int64(in, 2);
          } else {
            int t = type_code((const char *)sqlite3_column_text(in, 2));
            if (!t || strcmp(vt, "text")) sqlite3_str_appendf(why, "; option column_types.%s must be INTEGER, FLOAT, VARCHAR or BLOB", lc);
            else col[c].type = t;
          }
        }
        sqlite3_finalize(in);
      } else {
        sqlite3_str_appendf(why, "; unknown option \"%s\"", k);
      }
    }
    sqlite3_finalize(st);
    st = 0;
  }
  opts_norm = sqlite3_mprintf("%s", opts ? opts : "{}");
  if (!opts_norm) {
    rc = SQLITE_NOMEM;
    goto sqlerr;
  }

  /* Columns and key. */
  {
    sqlite3_int64 key_len = 11;
    for (i = 0; i < ncols; i++) {
      if (!col[i].type)
        sqlite3_str_appendf(why, "; column %s: type has no immudb mapping%s", col[i].name,
                            strict ? " (ANY: give the column a type, INTEGER, REAL, TEXT or BLOB)"
                                   : " (name it in the options: '{\"column_types\": {\"<column>\": \"VARCHAR\"}}')");
      if (col[i].max_len && (col[i].type == T_INTEGER || col[i].type == T_FLOAT))
        sqlite3_str_appendf(why, "; option max_len.%s: only for TEXT and BLOB columns", col[i].name);
      if (col[i].pk) {
        if (col[i].pk > npk) npk = col[i].pk;
        if (col[i].type == T_INTEGER) key_len += 2 * 9;
        else if (col[i].type == T_VARCHAR) {
          if (!col[i].max_len)
            sqlite3_str_appendf(why, "; key column %s: a TEXT key needs its maximum length, for example SELECT"
                                     " immu_enable('%s', '%s', '{\"max_len\": {\"%s\": 64}}')",
                                col[i].name, tname, mode, col[i].name);
          if (col[i].max_len > cs->max_key)
            sqlite3_str_appendf(why, "; option max_len.%s: over immudb's key limit of %lld", col[i].name,
                                (long long)cs->max_key);
          else key_len += 2 * (1 + col[i].max_len + 4);
        } else if (col[i].type)
          sqlite3_str_appendf(why, "; key column %s: only INTEGER and TEXT keys are supported (use an INTEGER or"
                                   " TEXT key)", col[i].name);
      }
    }
    if (npk == 0) sqlite3_str_appendall(why, "; no declared PRIMARY KEY (add a PRIMARY KEY; recreate the table)");
    /* immudb MaxNumberOfColumnsInIndex = 8 (embedded/sql/engine.go:136 at the
       pinned commit), enforced for the primary index by CREATE TABLE. */
    if (npk > 8)
      sqlite3_str_appendf(why, "; the primary key has %d key columns, immudb allows at most 8 (use a key of at most"
                               " 8 columns)", npk);
    if (key_len > cs->max_key)
      sqlite3_str_appendf(why, "; the encoded key can reach %lld bytes, over immudb's limit of %lld (lower the"
                               " max_len of the TEXT key columns)", (long long)key_len,
                          (long long)cs->max_key);
    if (ncols + 2 > cs->max_entries) sqlite3_str_appendall(why, "; too many columns for one transaction (split the table)");
  }
  /* Key collation must be BINARY (SQLite would treat keys as equal that
     immudb treats as distinct). */
  {
    sqlite3_int64 bad = 0;
    char *q = sqlite3_mprintf("SELECT count(*) FROM pragma_index_list('%q', 'main') l, pragma_index_xinfo(l.name, 'main') x"
                              " WHERE l.origin = 'pk' AND x.key = 1 AND x.coll IS NOT 'BINARY'", tname);
    if (q && query_int_dyn(db, &bad, q) == SQLITE_ROW && bad)
      sqlite3_str_appendall(why, "; key collation must be BINARY (remove COLLATE from the key columns)");
    sqlite3_free(q);
  }
  /* Foreign-key actions (decisions section 4). */
  {
    char *q = sqlite3_mprintf("SELECT \"from\", on_update, on_delete FROM pragma_foreign_key_list('%q', 'main')", tname);
    if (q && sqlite3_prepare_v2(db, q, -1, &st, 0) == SQLITE_OK) {
      while (sqlite3_step(st) == SQLITE_ROW) {
        const char *from = (const char *)sqlite3_column_text(st, 0);
        const char *ou = (const char *)sqlite3_column_text(st, 1), *od = (const char *)sqlite3_column_text(st, 2);
        int ua = strcmp(ou, "NO ACTION") && strcmp(ou, "RESTRICT"), da = strcmp(od, "NO ACTION") && strcmp(od, "RESTRICT");
        char lc[256];
        if (strcmp(mode, "append_only") == 0 && (ua || da))
          sqlite3_str_appendf(why, "; foreign key on %s has an action that would change an append-only table"
                                   " (use 'versioned' mode, or drop the ON DELETE/ON UPDATE action)", from);
        if (ua && ident_ok(from, lc, sizeof lc))
          for (i = 0; i < ncols; i++)
            if (!strcmp(col[i].name, lc) && col[i].pk)
              sqlite3_str_appendf(why, "; foreign key ON UPDATE action on key column %s (key changes cannot be"
                                       " ledgered; drop the ON UPDATE action)", lc);
      }
      sqlite3_finalize(st);
      st = 0;
    }
    sqlite3_free(q);
  }
  if (sqlite3_str_length(why)) {
    msg = sqlite3_mprintf("immu: enable %s: %s", tname, sqlite3_str_value(why) + 2);
    goto fail;
  }

  /* Write: all in one savepoint, in the caller's immudb transaction. */
  if ((rc = savepoint_begin(db)) != SQLITE_OK) goto sqlerr;
  in_sp = 1;
  rc = ensure_tx(db, cs, &n_entries);
  if (rc != SQLITE_OK) goto sqlerr;
  rc = query_int(cs, &table_id, "SELECT coalesce(max(table_id), 0) + 1 FROM main._immu_tables", 0);
  if (rc != SQLITE_ROW) goto sqlerr;
  /* backfill_after: x'' = chunked backfill pending from the start. */
  rc = exec_args(cs, chunked ? "INSERT INTO main._immu_tables (table_id, name, mode, enabled_tx, options, backfill_after)"
                               " VALUES (?1, ?2, ?3, ?4, json(?5), x'')"
                             : "INSERT INTO main._immu_tables (table_id, name, mode, enabled_tx, options)"
                               " VALUES (?1, ?2, ?3, ?4, json(?5))",
                 "ittit", table_id, tname, mode, cs->cur_tx, opts_norm);
  if (rc != SQLITE_OK) goto sqlerr;
  for (i = 0; i < ncols; i++) {
    rc = exec_args(cs,
                   "INSERT INTO main._immu_columns (table_id, col_id, from_tx, name, type, max_len, nullable, pk_pos)"
                   " VALUES (?1, ?2, ?3, ?4, ?5, NULLIF(?6, 0), ?7, NULLIF(?8, -1))",
                   "iiittiii", table_id, (sqlite3_int64)(i + 1), cs->cur_tx, col[i].name, type_name(col[i].type),
                   col[i].max_len, (sqlite3_int64)(col[i].pk ? 0 : !col[i].notnull), (sqlite3_int64)(col[i].pk - 1));
    if (rc != SQLITE_OK) goto sqlerr;
  }
  catalog_refresh(cs);
  rc = put_table_entries(db, cs, table_id, tname, 0, &msg);
  if (rc != SQLITE_OK) goto fail_rc;
  for (i = 0; i < ncols; i++)
    if (col[i].pk) keys[col[i].pk - 1] = col[i].name;
  rc = create_triggers(db, table_id, tname, strcmp(mode, "versioned") == 0, keys, npk);
  if (rc != SQLITE_OK) goto sqlerr;
  catalog_refresh(cs);
  if (!chunked) {
    struct table_def *td;
    char *q = sqlite3_mprintf("SELECT count(*) FROM main.\"%w\"", tname);
    rc = q ? query_int_dyn(db, &nrows, q) : SQLITE_NOMEM;
    sqlite3_free(q);
    if (rc != SQLITE_ROW) goto sqlerr;
    rc = ensure_tx(db, cs, &n_entries);
    if (rc != SQLITE_OK) goto sqlerr;
    if (n_entries + nrows > cs->max_entries) {
      msg = sqlite3_mprintf("immu: enable %s: %lld existing rows do not fit in one transaction (limit %lld entries,"
                            " %lld left); pass '{\"backfill\":\"chunked\"}' and then call immu_backfill('%s') until it"
                            " returns 0", tname, (long long)nrows, (long long)cs->max_entries,
                            (long long)(cs->max_entries - n_entries), tname);
      goto fail;
    }
    td = table_of(cs, table_id, &err, &rc);
    if (!td) {
      if (err) msg = sqlite3_mprintf("%s", err);
      goto fail_rc;
    }
    rc = backfill_rows(db, cs, td, cs->cur_tx, 0, nrows + 1, &examined, &last, &msg);
    if (rc != SQLITE_OK) goto fail_rc;
  }
  ok = 1;
  savepoint_end(db, 1);
  sqlite3_result_int64(ctx, table_id);
  goto out;

sqlerr:
fail_rc:
  keep_errmsg(db, rc, &msg);
  if (in_sp) savepoint_end(db, 0);
  in_sp = 0;
  admin_error(ctx, db, rc, msg);
  msg = 0;
  goto out;
fail:
  if (in_sp) savepoint_end(db, 0);
  in_sp = 0;
  sqlite3_result_error(ctx, msg ? msg : "immu: enable failed", -1);
out:
  (void)ok;
  if (st) sqlite3_finalize(st);
  sqlite3_free(msg);
  sqlite3_free(opts_norm);
  sqlite3_free(sqlite3_str_finish(why));
  buf_free(&last);
}


/* Entries already in this SQLite transaction's immudb transaction, without
   starting one (an immudb transaction is only ever started by an entry, so
   none can be committed empty). */
static int current_tx_entries(sqlite3 *db, immu_conn *cs, sqlite3_int64 *n) {
  int rc;
  *n = 0;
  if (!cs->have_tx || cs->dv != data_version(db)) return SQLITE_OK;
  rc = query_int(cs, n, "SELECT n_entries FROM main._immu_tx WHERE tx_id = ?1 AND owner = ?2 AND alh IS NULL", "ib",
                 cs->cur_tx, cs->owner, (int)sizeof cs->owner);
  if (rc == SQLITE_DONE) *n = 0;
  return rc == SQLITE_ROW || rc == SQLITE_DONE ? SQLITE_OK : rc;
}

/* immu_backfill(table) -> rows examined (0 = done). Records the next chunk
   of a table enabled with '{"backfill":"chunked"}', as many rows as fit in
   the current immudb transaction; run in autocommit until it returns 0. */
static void fn_backfill(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *tname = (const char *)sqlite3_value_text(argv[0]), *err;
  struct table_def *td;
  sqlite3_stmt *st;
  sqlite3_int64 table_id = 0, enabled_tx = 0, n_entries = 0, examined = 0;
  buf after = {0, 0, 0, 0}, last = {0, 0, 0, 0};
  char *msg = 0;
  int rc, pending = 0;
  (void)argc;
  if ((err = check_settings(cs)) != 0) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  rc = stmt_get(cs, "SELECT table_id, enabled_tx, backfill_after FROM main._immu_tables WHERE name = lower(?1)"
                    " AND disabled_tx IS NULL", &st);
  if (rc != SQLITE_OK) goto sqlerr;
  sqlite3_bind_text(st, 1, tname ? tname : "", -1, SQLITE_STATIC);
  if (sqlite3_step(st) == SQLITE_ROW) {
    table_id = sqlite3_column_int64(st, 0);
    enabled_tx = sqlite3_column_int64(st, 1);
    pending = sqlite3_column_type(st, 2) != SQLITE_NULL;
    buf_put(&after, sqlite3_column_blob(st, 2), (size_t)sqlite3_column_bytes(st, 2));
  }
  stmt_put(cs, st);
  if (!table_id || !pending) {
    buf_free(&after);
    sqlite3_result_error(ctx, table_id ? "immu: backfill: nothing pending for this table" : "immu: backfill: table is not ledgered", -1);
    return;
  }
  if ((rc = savepoint_begin(db)) != SQLITE_OK) goto sqlerr;
  rc = current_tx_entries(db, cs, &n_entries);
  if (rc == SQLITE_OK && n_entries >= cs->max_entries) {
    msg = sqlite3_mprintf("immu: backfill: the current transaction is full; commit and call again");
    rc = SQLITE_FULL;
  }
  td = rc == SQLITE_OK ? table_of(cs, table_id, &err, &rc) : 0;
  if (rc == SQLITE_OK && !td) {
    msg = sqlite3_mprintf("%s", err ? err : "immu: backfill: the table definition could not be loaded");
    rc = SQLITE_ERROR;
  }
  if (rc == SQLITE_OK)
    rc = backfill_rows(db, cs, td, enabled_tx, &after, cs->max_entries - n_entries, &examined, &last, &msg);
  if (rc == SQLITE_OK)
    rc = examined ? exec_args(cs, "UPDATE main._immu_tables SET backfill_after = ?2 WHERE table_id = ?1", "ib",
                              table_id, last.p, (int)last.n)
                  : exec_args(cs, "UPDATE main._immu_tables SET backfill_after = NULL WHERE table_id = ?1", "i", table_id);
  keep_errmsg(db, rc, &msg);
  savepoint_end(db, rc == SQLITE_OK);
  buf_free(&after);
  buf_free(&last);
  if (rc != SQLITE_OK) {
    admin_error(ctx, db, rc, msg);
    return;
  }
  sqlite3_result_int64(ctx, examined);
  return;
sqlerr:
  buf_free(&after);
  admin_error(ctx, db, rc, msg);
}

/* immu_disable(table) -> tx id. Drops the table on the immudb side exactly
   like immudb's DROP TABLE (deletes its catalog entries) and stops
   recording; its entries stay. Works after the SQLite table was dropped.
   Re-enabling the same name gives a new table id. */
static void fn_disable(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *tname = (const char *)sqlite3_value_text(argv[0]), *err;
  sqlite3_int64 table_id = 0, n_entries = 0;
  char lc[256], *msg = 0;
  int rc;
  (void)argc;
  if (!tname || !ident_ok(tname, lc, sizeof lc)) {
    sqlite3_result_error(ctx, "immu: disable: not a ledgered table", -1);
    return;
  }
  if ((err = check_settings(cs)) != 0) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  rc = query_int(cs, &table_id, "SELECT table_id FROM main._immu_tables WHERE name = ?1 AND disabled_tx IS NULL", "t", lc);
  if (rc == SQLITE_DONE) {
    sqlite3_result_error(ctx, "immu: disable: not a ledgered table", -1);
    return;
  }
  if (rc != SQLITE_ROW || (rc = savepoint_begin(db)) != SQLITE_OK) {
    admin_error(ctx, db, rc, 0);
    return;
  }
  rc = drop_triggers(db, lc);
  if (rc == SQLITE_OK) rc = ensure_tx(db, cs, &n_entries);
  if (rc == SQLITE_OK) rc = put_table_entries(db, cs, table_id, lc, 1, &msg);
  if (rc == SQLITE_OK)
    rc = exec_args(cs, "UPDATE main._immu_tables SET disabled_tx = ?2, backfill_after = NULL WHERE table_id = ?1", "ii", table_id, cs->cur_tx);
  keep_errmsg(db, rc, &msg);
  savepoint_end(db, rc == SQLITE_OK);
  if (rc != SQLITE_OK) {
    admin_error(ctx, db, rc, msg);
    return;
  }
  catalog_refresh(cs);
  sqlite3_result_int64(ctx, cs->cur_tx);
}

typedef struct {
  char name[256];
  char type[64];
  int notnull, pk, hidden, has_default;
} sql_col;

static int read_columns(sqlite3 *db, const char *tname, sql_col *c, int cap, int *n) {
  sqlite3_stmt *st;
  int rc = sqlite3_prepare_v2(db, "SELECT name, type, \"notnull\", pk, hidden, dflt_value IS NOT NULL AND"
                                  " upper(dflt_value) <> 'NULL' FROM pragma_table_xinfo(?1, 'main') ORDER BY cid",
                              -1, &st, 0);
  *n = 0;
  if (rc != SQLITE_OK) return rc;
  sqlite3_bind_text(st, 1, tname, -1, SQLITE_STATIC);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW && *n < cap) {
    sqlite3_snprintf((int)sizeof c[*n].name, c[*n].name, "%s", (const char *)sqlite3_column_text(st, 0));
    sqlite3_snprintf((int)sizeof c[*n].type, c[*n].type, "%s",
                     sqlite3_column_text(st, 1) ? (const char *)sqlite3_column_text(st, 1) : "");
    c[*n].notnull = sqlite3_column_int(st, 2);
    c[*n].pk = sqlite3_column_int(st, 3);
    c[*n].hidden = sqlite3_column_int(st, 4);
    c[*n].has_default = sqlite3_column_int(st, 5);
    (*n)++;
  }
  sqlite3_finalize(st);
  return rc == SQLITE_DONE || rc == SQLITE_ROW ? SQLITE_OK : rc;
}

/* immu_alter(table, sql) -> tx id. Runs one ALTER TABLE ADD COLUMN, RENAME
   COLUMN or DROP COLUMN inside a savepoint; the schema before and after
   decides what changed, the change is recorded in _immu_columns and as the
   catalog entry immudb writes for it (vectors sql2.json). Anything else is
   rolled back. With P1 the triggers name only key columns, so they need no
   rebuild; SQLite rewrites them when a key column is renamed. */
static void fn_alter(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *tname = (const char *)sqlite3_value_text(argv[0]), *sql = (const char *)sqlite3_value_text(argv[1]), *err;
  sql_col *before = 0, *after = 0;
  sqlite3_int64 table_id = 0, n_entries = 0, strict = 0;
  char lc[256], newname[256], *msg = 0;
  int rc, nb = 0, na = 0, i, k = -1, kind = 0; /* 1 add, 2 rename, 3 drop */
  const char *p;
  (void)argc;
  if (!tname || !sql || !ident_ok(tname, lc, sizeof lc)) {
    sqlite3_result_error(ctx, "immu: alter: immu_alter(table, sql)", -1);
    return;
  }
  for (p = sql; *p == ' ' || *p == '\n' || *p == '\t'; p++) {
  }
  if (sqlite3_strnicmp(p, "ALTER", 5) != 0 ||
      (strchr(sql, ';') && strspn(strchr(sql, ';') + 1, " \t\r\n;") != strlen(strchr(sql, ';') + 1))) {
    sqlite3_result_error(ctx, "immu: alter: one ALTER TABLE statement only", -1);
    return;
  }
  if ((err = check_settings(cs)) != 0) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  rc = query_int(cs, &table_id, "SELECT table_id FROM main._immu_tables WHERE name = ?1 AND disabled_tx IS NULL", "t", lc);
  if (rc == SQLITE_DONE) {
    sqlite3_result_error(ctx, "immu: alter: not a ledgered table", -1);
    return;
  }
  query_int(cs, &strict, "SELECT strict FROM pragma_table_list WHERE schema = 'main' AND name = ?1", "t", lc);
  before = sqlite3_malloc(200 * sizeof *before);
  after = sqlite3_malloc(200 * sizeof *after);
  if (!before || !after) {
    rc = SQLITE_NOMEM;
    goto done;
  }
  rc = read_columns(db, lc, before, 200, &nb);
  if (rc != SQLITE_OK || (rc = savepoint_begin(db)) != SQLITE_OK) goto done;
  rc = sqlite3_exec(db, sql, 0, 0, 0);
  if (rc == SQLITE_OK) rc = read_columns(db, lc, after, 200, &na);
  if (rc != SQLITE_OK) goto rollback;
  /* What changed? */
  if (na == nb + 1) {
    for (i = 0; i < nb && !sqlite3_stricmp(before[i].name, after[i].name); i++) {
    }
    if (i == nb) kind = 1, k = nb;
  } else if (na == nb - 1) {
    for (i = 0; i < na && !sqlite3_stricmp(before[i].name, after[i].name); i++) {
    }
    k = i;
    for (; i < na && !sqlite3_stricmp(before[i + 1].name, after[i].name); i++) {
    }
    if (i == na) kind = 3;
  } else if (na == nb) {
    int diff = 0;
    for (i = 0; i < na; i++)
      if (sqlite3_stricmp(before[i].name, after[i].name)) diff++, k = i;
    if (diff == 1 && !sqlite3_stricmp(before[k].type, after[k].type)) kind = 2;
  }
  if (!kind) {
    msg = sqlite3_mprintf("immu: alter %s: only ADD COLUMN, RENAME COLUMN and DROP COLUMN are supported", lc);
    goto rollback;
  }
  rc = ensure_tx(db, cs, &n_entries);
  if (rc != SQLITE_OK) goto rollback;
  if (kind == 1) {
    sql_col *c = &after[k];
    int t = map_type(c->type, (int)strict);
    sqlite3_int64 col_id = 0;
    if (!ident_ok(c->name, newname, sizeof newname) || !t || c->notnull || c->has_default || c->hidden >= 2) {
      msg = sqlite3_mprintf("immu: alter %s: ADD COLUMN must be a nullable column without default, not generated,"
                            " with a mapped type and an immudb identifier name", lc);
      goto rollback;
    }
    rc = query_int(cs, &col_id, "SELECT max(col_id) + 1 FROM main._immu_columns WHERE table_id = ?1", "i", table_id);
    if (rc == SQLITE_ROW)
      rc = exec_args(cs, "INSERT INTO main._immu_columns (table_id, col_id, from_tx, name, type, nullable)"
                         " VALUES (?1, ?2, ?3, ?4, ?5, 1)", "iiitt", table_id, col_id, cs->cur_tx, newname, type_name(t));
    if (rc == SQLITE_OK) rc = put_column_entry(db, cs, table_id, col_id, t, 0, 0, newname, 0, &msg);
  } else {
    sqlite3_stmt *st;
    sqlite3_int64 col_id = 0, max_len = 0, nullable = 1, pk_null = 1;
    int t = 0, has_pk = 0;
    char oldname[256];
    ident_ok(before[k].name, oldname, sizeof oldname);
    rc = stmt_get(cs, "SELECT col_id, type, coalesce(max_len, 0), nullable, pk_pos IS NULL FROM main._immu_columns"
                      " WHERE table_id = ?1 AND name = ?2 AND to_tx IS NULL AND dropped = 0", &st);
    if (rc != SQLITE_OK) goto rollback;
    sqlite3_bind_int64(st, 1, table_id);
    sqlite3_bind_text(st, 2, oldname, -1, SQLITE_STATIC);
    if (sqlite3_step(st) == SQLITE_ROW) {
      col_id = sqlite3_column_int64(st, 0);
      t = type_code((const char *)sqlite3_column_text(st, 1));
      max_len = sqlite3_column_int64(st, 2);
      nullable = sqlite3_column_int64(st, 3);
      pk_null = sqlite3_column_int64(st, 4);
      has_pk = 1;
    }
    stmt_put(cs, st);
    if (!has_pk) {
      msg = sqlite3_mprintf("immu: alter %s: column %s is not in the ledger's column list", lc, oldname);
      goto rollback;
    }
    if (kind == 3 && !pk_null) {
      msg = sqlite3_mprintf("immu: alter %s: key columns cannot be dropped", lc);
      goto rollback;
    }
    if (kind == 2 && !ident_ok(after[k].name, newname, sizeof newname)) {
      msg = sqlite3_mprintf("immu: alter %s: immudb identifiers are [A-Za-z_][A-Za-z0-9_]*", lc);
      goto rollback;
    }
    /* Close the current row, open its successor (renamed, or the drop). */
    rc = exec_args(cs, "UPDATE main._immu_columns SET to_tx = ?3 WHERE table_id = ?1 AND col_id = ?2 AND to_tx IS NULL",
                   "iii", table_id, col_id, cs->cur_tx);
    if (rc == SQLITE_OK)
      rc = exec_args(cs,
                     "INSERT INTO main._immu_columns (table_id, col_id, from_tx, name, type, max_len, nullable, pk_pos,"
                     " dropped) SELECT table_id, col_id, ?3, ?4, type, max_len, nullable, pk_pos, ?5 FROM main._immu_columns"
                     " WHERE table_id = ?1 AND col_id = ?2 AND to_tx = ?3",
                     "iiiti", table_id, col_id, cs->cur_tx, kind == 2 ? newname : oldname, (sqlite3_int64)(kind == 3));
    if (rc == SQLITE_OK)
      rc = put_column_entry(db, cs, table_id, col_id, t, max_len, !nullable && pk_null, kind == 2 ? newname : oldname,
                            kind == 3, &msg);
  }
  if (rc != SQLITE_OK) goto rollback;
  savepoint_end(db, 1);
  catalog_refresh(cs);
  sqlite3_result_int64(ctx, cs->cur_tx);
  goto done_ok;
rollback:
  keep_errmsg(db, rc, &msg);
  savepoint_end(db, 0);
done:
  admin_error(ctx, db, rc, msg);
  msg = 0;
done_ok:
  sqlite3_free(before);
  sqlite3_free(after);
  sqlite3_free(msg);
}


/* immu_index_enable(): turn on the current-value index for an existing
   ledger (decisions phase3-4 §6). In one savepoint: finalize the last
   transaction without a root (its header may already have been published),
   build the tree from the latest entry of every key, set index = 1 and
   index_from_tx = last + 1. The first transaction after that carries a
   root. Refused inside a SQLite transaction that already has ledgered
   changes, which would otherwise be split. No disable in v1: a missing root
   later would be indistinguishable from a prover withholding it. Returns 1,
   or 0 if the index is already on. */
static void fn_index_enable(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *err;
  sqlite3_int64 n = 0, last;
  int rc;
  (void)argc;
  (void)argv;
  if (!is_initialized(cs)) {
    sqlite3_result_error(ctx, "immu: not initialized", -1);
    return;
  }
  if ((err = check_settings(cs)) != 0) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  if (meta_int(cs, "index", 0) == 1) {
    sqlite3_result_int(ctx, 0);
    return;
  }
  if (index_layout_old(db)) {
    sqlite3_result_error(ctx, INDEX_OLD_MSG, -1);
    return;
  }
  if ((rc = current_tx_entries(db, cs, &n)) != SQLITE_OK) {
    admin_error(ctx, db, rc, 0);
    return;
  }
  if (n > 0) {
    sqlite3_result_error(ctx, "immu: immu_index_enable must run before any ledgered change in its transaction", -1);
    return;
  }
  if ((rc = savepoint_begin(db)) != SQLITE_OK) {
    admin_error(ctx, db, rc, 0);
    return;
  }
  last = last_tx_id(cs);
  rc = last < 0 ? SQLITE_CORRUPT : SQLITE_OK;
  if (rc == SQLITE_OK && last > 0) rc = tx_finalize(cs, last);
  if (rc == SQLITE_OK) rc = index_build(db, cs);
  if (rc == SQLITE_OK)
    rc = exec_args(cs, "INSERT INTO main._immu_meta (key, value) VALUES ('index', 1), ('index_from_tx', ?1)", "i",
                   last + 1);
  {
    char *m = 0;
    keep_errmsg(db, rc, &m);
    savepoint_end(db, rc == SQLITE_OK);
    if (rc != SQLITE_OK) {
      admin_error(ctx, db, rc, m);
      return;
    }
  }
  catalog_refresh(cs);
  sqlite3_result_int(ctx, 1);
}

/* ---- transport support: export, head, recorded states, freeze --------------
   Used by the shipper (decisions docs/decisions/phase3-4.md §1-4). */

/* immu_export_tx(tx_id): the transaction in immudb's export format, as
   replicateTx consumes it: hdrLen(4) || header || {keyLen(2) key mdLen(2) md
   valueLen(4) value} in key order || 00 01 00. Carries no signature. */
static void fn_export_tx(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *err = check_publication(cs);
  sqlite3_int64 tx = sqlite3_value_int64(argv[0]), last;
  tx_hdr h;
  uint8_t alh[IMMU_HASH_SIZE], *hdr = 0;
  size_t hl;
  sqlite3_stmt *st;
  buf b = {0, 0, 0, 0};
  int rc;
  (void)argc;
  if (err) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  last = last_tx_id(cs);
  if (sqlite3_value_type(argv[0]) != SQLITE_INTEGER || tx < 1 || tx > last) {
    sqlite3_result_error(ctx, "immu: immu_export_tx: no such transaction", -1);
    return;
  }
  rc = tx_compute(cs, tx, &h, alh);
  if (rc == SQLITE_OK) {
    hl = immu_tx_header_bytes(&h.h, 0, 0);
    hdr = sqlite3_malloc64(hl ? hl : 1);
    if (!hdr || !hl) rc = hdr ? SQLITE_CORRUPT : SQLITE_NOMEM;
  }
  if (rc == SQLITE_OK) {
    immu_tx_header_bytes(&h.h, hdr, hl);
    buf_u32(&b, (uint32_t)hl);
    buf_put(&b, hdr, hl);
    rc = stmt_get(cs, "SELECT key, md, value FROM main._immu_entries WHERE tx_id = CAST(?1 AS INTEGER) ORDER BY key", &st);
  }
  if (rc == SQLITE_OK) {
    sqlite3_bind_int64(st, 1, tx);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
      int kn = sqlite3_column_bytes(st, 0), mn = sqlite3_column_bytes(st, 1), vn = sqlite3_column_bytes(st, 2);
      b.oom |= kn > 0xffff || mn > 0xffff;
      buf_u8(&b, (unsigned)(kn >> 8));
      buf_u8(&b, (unsigned)kn);
      buf_put(&b, sqlite3_column_blob(st, 0), (size_t)kn);
      buf_u8(&b, (unsigned)(mn >> 8));
      buf_u8(&b, (unsigned)mn);
      buf_put(&b, sqlite3_column_blob(st, 1), (size_t)mn);
      buf_u32(&b, (uint32_t)vn);
      buf_put(&b, sqlite3_column_blob(st, 2), (size_t)vn);
    }
    stmt_put(cs, st);
    rc = rc == SQLITE_DONE ? SQLITE_OK : rc;
    buf_u8(&b, 0x00);
    buf_u8(&b, 0x01);
    buf_u8(&b, 0x00);
  }
  sqlite3_free(hdr);
  result_buf(ctx, &b, rc);
}

/* immu_head(): 40 bytes, last committed tx id (8, big-endian) || its Alh;
   0 and sha256("") when the ledger is empty. Unsigned, for the shipper. */
static void fn_head(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *err = check_publication_ex(cs, 0); /* works while frozen: needed for immu_unfreeze */
  sqlite3_int64 last;
  tx_hdr h;
  uint8_t out[8 + IMMU_HASH_SIZE];
  int rc = SQLITE_OK, i;
  (void)argc;
  (void)argv;
  if (err) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  last = last_tx_id(cs);
  if (last < 0) {
    sqlite3_result_error(ctx, "immu: not initialized", -1);
    return;
  }
  for (i = 0; i < 8; i++) out[i] = (uint8_t)((uint64_t)last >> (56 - 8 * i));
  if (last == 0) immu_genesis_prev_alh(out + 8);
  else rc = tx_compute(cs, last, &h, out + 8);
  if (rc != SQLITE_OK) sqlite3_result_error(ctx, "immu: ledger corrupt", -1);
  else sqlite3_result_blob(ctx, out, sizeof out, SQLITE_TRANSIENT);
}

/* immu_tx_alh(tx_id): the 32-byte Alh of a committed transaction. */
static void fn_tx_alh(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *err = check_publication(cs);
  sqlite3_int64 tx = sqlite3_value_int64(argv[0]);
  tx_hdr h;
  uint8_t alh[IMMU_HASH_SIZE];
  (void)argc;
  if (err) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  if (sqlite3_value_type(argv[0]) != SQLITE_INTEGER || tx < 1 || tx > last_tx_id(cs) || tx_compute(cs, tx, &h, alh) != SQLITE_OK) {
    sqlite3_result_error(ctx, "immu: immu_tx_alh: no such transaction", -1);
    return;
  }
  sqlite3_result_blob(ctx, alh, sizeof alh, SQLITE_TRANSIENT);
}

/* immu_record_state(tx_id, alh, signature, anchor): record a state that was
   handed out (by the shipper: the replica's acknowledged head). Refuses an
   alh that differs from the file's at tx_id, or a recorded state for tx_id
   with another alh; the same row again is a no-op. A write, but not a
   ledgered one: it never creates an immudb transaction. */
static void fn_record_state(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  sqlite3_int64 tx = sqlite3_value_int64(argv[0]), have = 0;
  tx_hdr h;
  uint8_t alh[IMMU_HASH_SIZE];
  int rc;
  (void)argc;
  if (sqlite3_value_type(argv[0]) != SQLITE_INTEGER || sqlite3_value_bytes(argv[1]) != IMMU_HASH_SIZE ||
      sqlite3_value_type(argv[1]) != SQLITE_BLOB || tx < 1 || tx > last_tx_id(cs)) {
    sqlite3_result_error(ctx, "immu: immu_record_state(tx_id, alh, signature, anchor): bad arguments", -1);
    return;
  }
  if (tx_compute(cs, tx, &h, alh) != SQLITE_OK || memcmp(alh, sqlite3_value_blob(argv[1]), IMMU_HASH_SIZE) != 0) {
    sqlite3_result_error(ctx, "immu: immu_record_state: alh differs from the file's Alh at that tx (divergence)", -1);
    return;
  }
  rc = query_int(cs, &have, "SELECT count(*) FROM main._immu_states WHERE tx_id = ?1", "i", tx);
  if (rc == SQLITE_ROW && have) {
    sqlite3_result_int(ctx, 0); /* already recorded with this alh (the alh check above) */
    return;
  }
  if (sqlite3_value_type(argv[2]) == SQLITE_BLOB) { /* a recorded state is immutable: refuse a signature the audit would reject */
    uint8_t pinned[IMMU_P256_PUBKEY_SIZE], d[IMMU_HASH_SIZE];
    sqlite3_stmt *st;
    if (pinned_key(cs, pinned) == 1 && stmt_get(cs, "SELECT value FROM main._immu_meta WHERE key = 'db_name'", &st) == SQLITE_OK) {
      int ok = 0;
      if (sqlite3_step(st) == SQLITE_ROW) {
        immu_state_digest((const char *)sqlite3_column_text(st, 0), (size_t)sqlite3_column_bytes(st, 0), (uint64_t)tx, alh, d);
        ok = immu_ecdsa_verify(pinned, d, sqlite3_value_blob(argv[2]), (size_t)sqlite3_value_bytes(argv[2]));
      }
      stmt_put(cs, st);
      if (!ok) {
        sqlite3_result_error(ctx, "immu: immu_record_state: the signature does not verify under the pinned signer key", -1);
        return;
      }
    }
  }
  rc = exec_args(cs, "INSERT INTO main._immu_states (tx_id, alh, signature, anchor) VALUES (?1, ?2, ?3, ?4)", "ibbt", tx,
                 alh, IMMU_HASH_SIZE, sqlite3_value_type(argv[2]) == SQLITE_BLOB ? sqlite3_value_blob(argv[2]) : 0,
                 sqlite3_value_bytes(argv[2]), sqlite3_value_type(argv[3]) == SQLITE_NULL ? "" : (const char *)sqlite3_value_text(argv[3]));
  if (rc != SQLITE_OK) {
    admin_error(ctx, db, rc, 0);
    return;
  }
  sqlite3_result_int(ctx, 1);
}

/* immu_freeze(reason): stop ledgered writes and publication (decisions §3). */
static void fn_freeze(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  const char *reason = (const char *)sqlite3_value_text(argv[0]);
  int rc;
  (void)argc;
  /* Files created before these rows existed still record reason and time. */
  rc = exec_args(cs, "INSERT OR IGNORE INTO main._immu_meta (key, value) VALUES ('frozen_reason', ''), ('frozen_at', 0)", 0);
  if (rc == SQLITE_OK) rc = exec_args(cs, "UPDATE main._immu_meta SET value = 1 WHERE key = 'frozen'", 0);
  if (rc == SQLITE_OK)
    rc = exec_args(cs, "UPDATE main._immu_meta SET value = ?1 WHERE key = 'frozen_reason'", "t", reason ? reason : "");
  if (rc == SQLITE_OK)
    rc = exec_args(cs, "UPDATE main._immu_meta SET value = CAST(strftime('%s', 'now') AS INTEGER) WHERE key = 'frozen_at'", 0);
  if (rc != SQLITE_OK) {
    admin_error(ctx, db, rc, 0);
    return;
  }
  sqlite3_result_int(ctx, 1);
}

/* immu_unfreeze(tx_id, alh): only with the file's exact current head, so it
   is a deliberate act; the shipper re-freezes if the cause remains. */
static void fn_unfreeze(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  sqlite3_int64 tx = sqlite3_value_int64(argv[0]), last = last_tx_id(cs);
  tx_hdr h;
  uint8_t alh[IMMU_HASH_SIZE];
  int rc;
  (void)argc;
  if (last == 0) immu_genesis_prev_alh(alh);
  else if (last < 0 || tx_compute(cs, last, &h, alh) != SQLITE_OK) {
    sqlite3_result_error(ctx, "immu: unfreeze: cannot read the file's head", -1);
    return;
  }
  if (tx != last || sqlite3_value_bytes(argv[1]) != IMMU_HASH_SIZE ||
      memcmp(sqlite3_value_blob(argv[1]), alh, IMMU_HASH_SIZE) != 0) {
    sqlite3_result_error(ctx, "immu: unfreeze: (tx_id, alh) must equal the file's current head (immu_head())", -1);
    return;
  }
  rc = exec_args(cs, "UPDATE main._immu_meta SET value = 0 WHERE key = 'frozen'", 0);
  if (rc == SQLITE_OK) rc = exec_args(cs, "UPDATE main._immu_meta SET value = '' WHERE key = 'frozen_reason'", 0);
  if (rc != SQLITE_OK) {
    admin_error(ctx, db, rc, 0);
    return;
  }
  sqlite3_result_int(ctx, 1);
}

/* ---- inspection: immu_history, immu_audit (src/immu_inspect.c) ---------- */

#include "immu_inspect.c"

/* ---- version, signing from SQL (P4), SQL verifier (decisions phase5.md §6) ---- */

#ifdef IMMU_AMALGAMATION
#define IMMU_FORM "amalgamation"
#else
#define IMMU_FORM "src"
#endif

/* immu_version(): {"version", "format", "sqlite", "sha256", "form"}. */
static void fn_version(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  char *j;
  (void)argc;
  (void)argv;
  j = sqlite3_mprintf("{\"version\":\"%s\",\"format\":%d,\"sqlite\":\"%s\",\"sha256\":\"%s\",\"form\":\"%s\"}",
                      IMMU_VERSION, IMMU_FORMAT_VERSION, sqlite3_libversion(), immu_sha256_impl(), IMMU_FORM);
  if (!j) {
    sqlite3_result_error_nomem(ctx);
    return;
  }
  sqlite3_result_text(ctx, j, -1, sqlite3_free);
}

/* Strict decode of an ImmutableState {1 db, 2 txId, 3 txHash, 4 signature}:
   fields in order, each at most once, txHash 32 bytes, nothing else. The
   signature, if present, is returned raw (sig, sig_n). 1 = ok. */
typedef struct {
  const uint8_t *db;
  size_t db_n;
  uint64_t tx;
  uint8_t alh[IMMU_HASH_SIZE];
  const uint8_t *sig;
  size_t sig_n;
} state_msg;

static int rd_varint(const uint8_t **p, const uint8_t *end, uint64_t *v) {
  int shift = 0;
  *v = 0;
  while (*p < end && shift < 64) {
    uint8_t c = *(*p)++;
    if (shift == 63 && c > 1) return 0;
    *v |= (uint64_t)(c & 0x7f) << shift;
    if (!(c & 0x80)) return 1;
    shift += 7;
  }
  return 0;
}

static int state_decode(const uint8_t *p, size_t n, state_msg *m) {
  const uint8_t *end = p + n;
  int last = 0, have_hash = 0;
  memset(m, 0, sizeof *m);
  while (p < end) {
    uint64_t key, len;
    int field, wire;
    if (!rd_varint(&p, end, &key)) return 0;
    field = (int)(key >> 3);
    wire = (int)(key & 7);
    if (field <= last || field > 4) return 0;
    last = field;
    if (field == 2) {
      if (wire != 0 || !rd_varint(&p, end, &m->tx)) return 0;
      continue;
    }
    if (wire != 2 || !rd_varint(&p, end, &len) || len > (uint64_t)(end - p)) return 0;
    if (field == 1) m->db = p, m->db_n = (size_t)len;
    else if (field == 3) {
      if (len != IMMU_HASH_SIZE) return 0;
      memcpy(m->alh, p, IMMU_HASH_SIZE);
      have_hash = 1;
    } else
      m->sig = p, m->sig_n = (size_t)len;
    p += len;
  }
  return have_hash && m->tx > 0;
}

/* immu_state_digest(state [, 'payload']): the 32 bytes immudb signs for an
   ImmutableState, sha256(len(db)(4) || db || txId(8) || txHash), for
   libraries that sign a precomputed digest (Python cryptography Prehashed,
   Java NONEwithECDSA, .NET SignHash). With 'payload' it returns the bytes
   before hashing instead, for libraries that hash as part of signing
   (ECDSA with SHA-256: Node crypto.sign('sha256', ...), WebCrypto, Java
   SHA256withECDSA, .NET SignData); both give the same signature. Pure. */
static void fn_state_digest(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  state_msg m;
  uint8_t d[IMMU_HASH_SIZE];
  int payload = 0;
  if (argc == 2) {
    const char *a = (const char *)sqlite3_value_text(argv[1]);
    if (!a || strcmp(a, "payload")) {
      sqlite3_result_error(ctx, "immu: immu_state_digest(state [, 'payload']): the only option is 'payload'", -1);
      return;
    }
    payload = 1;
  }
  if (sqlite3_value_type(argv[0]) != SQLITE_BLOB ||
      !state_decode(sqlite3_value_blob(argv[0]), (size_t)sqlite3_value_bytes(argv[0]), &m)) {
    sqlite3_result_error(ctx, "immu: immu_state_digest needs an ImmutableState (from immu_state('unsigned'))", -1);
    return;
  }
  if (payload) {
    buf b = {0, 0, 0, 0};
    buf_u32(&b, (uint32_t)m.db_n);
    buf_put(&b, m.db, m.db_n);
    buf_u64(&b, m.tx);
    buf_put(&b, m.alh, IMMU_HASH_SIZE);
    result_buf(ctx, &b, SQLITE_OK);
    return;
  }
  immu_state_digest((const char *)m.db, m.db_n, m.tx, m.alh, d);
  sqlite3_result_blob(ctx, d, sizeof d, SQLITE_TRANSIENT);
}

/* A 64-byte r || s signature (IEEE P1363: WebCrypto, .NET's default) as
   ASN.1 DER. Returns the DER length. */
static size_t p1363_to_der(const uint8_t rs[64], uint8_t out[IMMU_P256_SIG_MAX]) {
  size_t o = 2;
  int k;
  for (k = 0; k < 2; k++) {
    const uint8_t *v = rs + 32 * k;
    size_t i = 0, n;
    while (i < 31 && v[i] == 0) i++;
    n = 32 - i;
    out[o++] = 0x02;
    out[o++] = (uint8_t)(n + (v[i] & 0x80 ? 1 : 0));
    if (v[i] & 0x80) out[o++] = 0;
    memcpy(out + o, v + i, n);
    o += n;
  }
  out[0] = 0x30;
  out[1] = (uint8_t)(o - 2);
  return o;
}

/* immu_attach_signature(state, signature, public_key): the state with
   the signature attached, after checking that the state is this file's
   (database name, Alh of that transaction), that the signature verifies over
   immu_state_digest(state) under public_key, and that public_key is the
   pinned key if one is pinned. The host signs with its own library; the key
   never enters the extension. Writes nothing. */
static void fn_attach_signature(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  const char *err = check_publication(cs);
  state_msg m;
  uint8_t d[IMMU_HASH_SIZE], pinned[IMMU_P256_PUBKEY_SIZE], alh[IMMU_HASH_SIZE], der[IMMU_P256_SIG_MAX];
  const uint8_t *sig, *pub;
  size_t sig_n;
  sqlite3_stmt *st;
  buf b = {0, 0, 0, 0}, sm = {0, 0, 0, 0};
  tx_hdr h;
  int pin, rc, name_ok = 0;
  (void)argc;
  if (err) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  if (sqlite3_value_type(argv[0]) != SQLITE_BLOB ||
      !state_decode(sqlite3_value_blob(argv[0]), (size_t)sqlite3_value_bytes(argv[0]), &m)) {
    sqlite3_result_error(ctx, "immu: immu_attach_signature(state, signature, public_key): state must be an"
                              " ImmutableState (from immu_state('unsigned'))", -1);
    return;
  }
  if (m.sig) {
    sqlite3_result_error(ctx, "immu: immu_attach_signature: the state is already signed (use immu_state('unsigned'))",
                         -1);
    return;
  }
  sig = sqlite3_value_blob(argv[1]);
  sig_n = (size_t)sqlite3_value_bytes(argv[1]);
  pub = sqlite3_value_blob(argv[2]);
  /* 64 bytes that are not a DER sequence of that length: raw r || s. */
  if (sqlite3_value_type(argv[1]) == SQLITE_BLOB && sig_n == 64 && !(sig[0] == 0x30 && sig[1] == 62)) {
    sig_n = p1363_to_der(sig, der);
    sig = der;
  }
  if (sqlite3_value_type(argv[1]) != SQLITE_BLOB || sig_n < 8 || sig_n > IMMU_P256_SIG_MAX ||
      sqlite3_value_type(argv[2]) != SQLITE_BLOB || sqlite3_value_bytes(argv[2]) != IMMU_P256_PUBKEY_SIZE ||
      pub[0] != 0x04) {
    sqlite3_result_error(ctx, "immu: immu_attach_signature: signature must be an ECDSA P-256 signature, ASN.1 DER"
                              " (at most 72 bytes) or raw r || s (64 bytes), and public_key a 65-byte uncompressed"
                              " point (04 || x || y)", -1);
    return;
  }
  /* The state must be one of this file's states. */
  if (stmt_get(cs, "SELECT value FROM main._immu_meta WHERE key = 'db_name'", &st) == SQLITE_OK) {
    if (sqlite3_step(st) == SQLITE_ROW && (size_t)sqlite3_column_bytes(st, 0) == m.db_n &&
        (!m.db_n || memcmp(sqlite3_column_text(st, 0), m.db, m.db_n) == 0))
      name_ok = 1;
    stmt_put(cs, st);
  }
  if (!name_ok || m.tx > (uint64_t)last_tx_id(cs) || tx_compute(cs, (sqlite3_int64)m.tx, &h, alh) != SQLITE_OK ||
      memcmp(alh, m.alh, IMMU_HASH_SIZE) != 0) {
    sqlite3_result_error(ctx, "immu: immu_attach_signature: the state is not a state of this file (database name,"
                              " tx id and Alh must match; take it from immu_state('unsigned'))", -1);
    return;
  }
  immu_state_digest((const char *)m.db, m.db_n, m.tx, m.alh, d);
  /* A raw signature can start with the bytes of a DER header: try it as raw too. */
  if (!immu_ecdsa_verify(pub, d, sig, sig_n) && sig != der && sig_n == 64) {
    sig_n = p1363_to_der(sig, der);
    sig = der;
  }
  if (!immu_ecdsa_verify(pub, d, sig, sig_n)) {
    sqlite3_result_error(ctx, "immu: immu_attach_signature: the signature does not verify over"
                              " immu_state_digest(state) under public_key (sign the 32-byte digest itself with"
                              " ECDSA P-256, no further hashing, DER-encoded)", -1);
    return;
  }
  pin = pinned_key(cs, pinned);
  if (pin < 0) {
    sqlite3_result_error(ctx, "immu: _immu_meta holds an invalid signer key (SELECT * FROM immu_audit)", -1);
    return;
  }
  if (pin && memcmp(pinned, pub, IMMU_P256_PUBKEY_SIZE) != 0) {
    sqlite3_result_error(ctx, "immu: immu_attach_signature: public_key is not the pinned signer key (sign with the"
                              " key pinned by immu_pin_signer)", -1);
    return;
  }
  pb_bytes(&b, 1, m.db, m.db_n);
  pb_uint(&b, 2, m.tx);
  pb_bytes(&b, 3, m.alh, IMMU_HASH_SIZE);
  pb_bytes(&sm, 1, pub, IMMU_P256_PUBKEY_SIZE);
  pb_bytes(&sm, 2, sig, sig_n);
  pb_msg(&b, 4, &sm);
  rc = SQLITE_OK;
  result_buf(ctx, &b, rc);
}

/* -- SQL verify functions: the C verifier (immu_verify.h) behind SQL, so a
   wrapper verifies without C. The expectation is JSON; every key is the
   caller's, never the message's (plan, "Verifier contract"):
     {"db": "orders_db",                 database name (required)
      "public_key": "04...",             hex, 65 bytes; omitted or null = unsigned
      "db_id": 1,                        default 1
      "table_id": 1,                     (sql_entry, latest)
      "key": [{"col_id": 1, "type": "INTEGER", "value": 1}],
              VARCHAR keys also need "max_len"
      "row": [{"col_id": 2, "type": "VARCHAR", "value": "acme"}, ...],
              types INTEGER, FLOAT, VARCHAR, BLOB (value in hex), NULL (absent)
      "deleted": false,
      "tx": 3}                           (immu_verify_tx: the transaction)
   Trusted state: NULL (none yet) or an ImmutableState. Result: the new
   trusted state as an unsigned ImmutableState, or NULL when verification
   fails (immu_verify_error() says why). A malformed expectation is an
   error, not NULL. -- */

typedef struct {
  immu_expect e;
  immu_key_column kc[8];
  immu_value pk[8];
  immu_column_value *row;
  char *db;
  uint8_t pub[IMMU_P256_PUBKEY_SIZE];
  sqlite3_int64 tx;
  void **owned; /* strings and blobs the values point into */
  int nowned, capowned;
} sql_expect;

static void sx_free(sql_expect *x) {
  int i;
  for (i = 0; i < x->nowned; i++) sqlite3_free(x->owned[i]);
  sqlite3_free(x->owned);
  sqlite3_free(x->row);
  sqlite3_free(x->db);
  memset(x, 0, sizeof *x);
}

static void *sx_own(sql_expect *x, void *p) {
  if (!p) return 0;
  if (x->nowned == x->capowned) {
    int cap = x->capowned ? 2 * x->capowned : 16;
    void **o = sqlite3_realloc64(x->owned, (sqlite3_uint64)cap * sizeof *o);
    if (!o) {
      sqlite3_free(p);
      return 0;
    }
    x->owned = o;
    x->capowned = cap;
  }
  x->owned[x->nowned++] = p;
  return p;
}

static int hexval(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/* Decode hex text into a new buffer owned by x. -1 on bad hex or OOM. */
static int sx_hex(sql_expect *x, const char *h, const uint8_t **out, size_t *n) {
  size_t len = h ? strlen(h) : 0, i;
  uint8_t *b;
  if (len % 2) return -1;
  b = sx_own(x, sqlite3_malloc64(len / 2 + 1));
  if (!b) return -1;
  for (i = 0; i < len / 2; i++) {
    int hi = hexval(h[2 * i]), lo = hexval(h[2 * i + 1]);
    if (hi < 0 || lo < 0) return -1;
    b[i] = (uint8_t)(hi << 4 | lo);
  }
  *out = b;
  *n = len / 2;
  return 0;
}

static int type_of(const char *t) {
  if (!t) return -1;
  if (!strcmp(t, "INTEGER")) return IMMU_V_INTEGER;
  if (!strcmp(t, "FLOAT")) return IMMU_V_FLOAT;
  if (!strcmp(t, "VARCHAR")) return IMMU_V_VARCHAR;
  if (!strcmp(t, "BLOB")) return IMMU_V_BLOB;
  if (!strcmp(t, "NULL")) return IMMU_V_NULL;
  return -1;
}

/* One value from json_extract's SQL value v, typed t. NULL or message. */
static const char *sx_value(sql_expect *x, int t, sqlite3_value *v, immu_value *out) {
  int vt = sqlite3_value_type(v);
  memset(out, 0, sizeof *out);
  out->type = (immu_value_type)t;
  switch (t) {
    case IMMU_V_NULL: return vt == SQLITE_NULL ? 0 : "a NULL column takes \"value\": null";
    case IMMU_V_INTEGER:
      if (vt != SQLITE_INTEGER) return "an INTEGER value must be a JSON integer";
      out->i = sqlite3_value_int64(v);
      return 0;
    case IMMU_V_FLOAT:
      if (vt != SQLITE_INTEGER && vt != SQLITE_FLOAT) return "a FLOAT value must be a JSON number";
      out->f = sqlite3_value_double(v);
      return 0;
    case IMMU_V_VARCHAR: {
      char *c;
      if (vt != SQLITE_TEXT) return "a VARCHAR value must be a JSON string";
      out->n = (size_t)sqlite3_value_bytes(v);
      c = sx_own(x, sqlite3_malloc64(out->n + 1));
      if (!c) return "out of memory";
      memcpy(c, sqlite3_value_text(v), out->n + 1);
      out->p = (const uint8_t *)c;
      return 0;
    }
    default:
      if (vt != SQLITE_TEXT || sx_hex(x, (const char *)sqlite3_value_text(v), &out->p, &out->n))
        return "a BLOB value must be a hex string";
      return 0;
  }
}

/* Parse the expectation. need: 1 table and key required, 2 tx required.
   Returns NULL or an error message (sqlite3_malloc'd). */
static char *sx_parse(sqlite3 *db, const char *json, int need, sql_expect *x) {
  sqlite3_stmt *st = 0;
  char *err = 0;
  int have_db = 0, have_table = 0, have_key = 0, have_tx = 0, row_null = 1, n;
  memset(x, 0, sizeof *x);
  x->e.db_id = 1;
#define SX_FAIL(...)                       \
  do {                                     \
    err = sqlite3_mprintf(__VA_ARGS__);    \
    goto out;                              \
  } while (0)
  if (!json) SX_FAIL("the expectation must be a JSON object");
  if (sqlite3_prepare_v2(db, "SELECT key, type, value FROM json_each(?1) WHERE json_type(?1) = 'object'", -1, &st,
                         0) != SQLITE_OK)
    SX_FAIL("%s", sqlite3_errmsg(db));
  sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
  n = 0;
  while (sqlite3_step(st) == SQLITE_ROW) {
    const char *k = (const char *)sqlite3_column_text(st, 0), *t = (const char *)sqlite3_column_text(st, 1);
    n++;
    if (!strcmp(k, "db")) {
      if (strcmp(t, "text")) SX_FAIL("\"db\" must be a string");
      x->db = sqlite3_mprintf("%s", sqlite3_column_text(st, 2));
      have_db = 1;
    } else if (!strcmp(k, "public_key")) {
      const uint8_t *p;
      size_t pn;
      if (!strcmp(t, "null")) continue;
      if (strcmp(t, "text") || sx_hex(x, (const char *)sqlite3_column_text(st, 2), &p, &pn) ||
          pn != IMMU_P256_PUBKEY_SIZE)
        SX_FAIL("\"public_key\" must be the 65-byte uncompressed key in hex");
      memcpy(x->pub, p, pn);
      x->e.public_key = x->pub;
      x->e.public_key_len = pn;
    } else if (!strcmp(k, "db_id") || !strcmp(k, "table_id") || !strcmp(k, "tx")) {
      sqlite3_int64 v = sqlite3_column_int64(st, 2);
      int is_tx = !strcmp(k, "tx");
      if (strcmp(t, "integer") || v < is_tx || (!is_tx && v > 0xffffffffLL))
        SX_FAIL("\"%s\" must be %s", k, is_tx ? "a positive integer" : "an integer from 0 to 2^32-1");
      if (!strcmp(k, "db_id")) x->e.db_id = (uint32_t)v;
      else if (!strcmp(k, "table_id")) x->e.table_id = (uint32_t)v, have_table = 1;
      else x->tx = v, have_tx = 1;
    } else if (!strcmp(k, "deleted")) {
      if (!strcmp(t, "true")) x->e.deleted = 1;
      else if (strcmp(t, "false")) SX_FAIL("\"deleted\" must be true or false");
    } else if (!strcmp(k, "key") || !strcmp(k, "row")) {
      if (!strcmp(k, "row") && !strcmp(t, "null")) continue;
      if (strcmp(t, "array")) SX_FAIL("\"%s\" must be an array of {\"col_id\", \"type\", \"value\"}", k);
      if (!strcmp(k, "key")) have_key = 1;
      else row_null = 0;
    } else {
      SX_FAIL("unknown key \"%s\" (db, public_key, db_id, table_id, key, row, deleted, tx)", k);
    }
  }
  sqlite3_finalize(st);
  st = 0;
  if (!n) SX_FAIL("the expectation must be a JSON object");
  if (!have_db || !x->db) SX_FAIL("\"db\" (the database name) is required");
  x->e.db_name = x->db;
  if (need == 2 && !have_tx) SX_FAIL("\"tx\" (the transaction to verify) is required");
  if (need == 1 && (!have_table || !have_key)) SX_FAIL("\"table_id\" and \"key\" are required");
  /* key and row elements */
  {
    static const char *const part[2] = {"$.key", "$.row"};
    int w;
    for (w = 0; w < 2; w++) {
      int i = 0;
      if (w == 0 && !have_key) continue;
      if (w == 1 && row_null) continue;
      if (sqlite3_prepare_v2(db,
                             "SELECT json_type(value), json_extract(value, '$.col_id'), json_type(value, '$.col_id'),"
                             " json_extract(value, '$.type'), json_extract(value, '$.value'),"
                             " json_extract(value, '$.max_len'),"
                             " (SELECT count(*) FROM json_each(e.value) k"
                             "   WHERE k.key NOT IN ('col_id', 'type', 'value', 'max_len'))"
                             " FROM json_each(?1, ?2) e",
                             -1, &st, 0) != SQLITE_OK)
        SX_FAIL("%s", sqlite3_errmsg(db));
      sqlite3_bind_text(st, 1, json, -1, SQLITE_STATIC);
      sqlite3_bind_text(st, 2, part[w], -1, SQLITE_STATIC);
      if (w == 1) {
        sqlite3_int64 cnt = 0;
        char *q = sqlite3_mprintf("SELECT json_array_length(%Q, '$.row')", json);
        if (!q || query_int_dyn(db, &cnt, q) != SQLITE_ROW) {
          sqlite3_free(q);
          SX_FAIL("out of memory");
        }
        sqlite3_free(q);
        x->row = sqlite3_malloc64((sqlite3_uint64)(cnt + 1) * sizeof *x->row);
        if (!x->row) SX_FAIL("out of memory");
      }
      while (sqlite3_step(st) == SQLITE_ROW) {
        const char *jt = (const char *)sqlite3_column_text(st, 0), *ct = (const char *)sqlite3_column_text(st, 2);
        int ty = type_of((const char *)sqlite3_column_text(st, 3));
        sqlite3_int64 cid = sqlite3_column_int64(st, 1);
        const char *verr;
        immu_value v;
        if (!jt || strcmp(jt, "object") || sqlite3_column_int(st, 6))
          SX_FAIL("%s[%d] must be an object with col_id, type, value (and max_len for VARCHAR keys)", part[w] + 2, i);
        if (!ct || strcmp(ct, "integer") || cid < 1 || cid > 0xffffffffLL)
          SX_FAIL("%s[%d].col_id must be a positive integer", part[w] + 2, i);
        if (ty < 0) SX_FAIL("%s[%d].type must be INTEGER, FLOAT, VARCHAR, BLOB or NULL", part[w] + 2, i);
        if ((verr = sx_value(x, ty, sqlite3_column_value(st, 4), &v)) != 0) SX_FAIL("%s[%d]: %s", part[w] + 2, i, verr);
        if (w == 0) {
          if (i >= 8) SX_FAIL("at most 8 key columns");
          if (ty != IMMU_V_INTEGER && ty != IMMU_V_VARCHAR) SX_FAIL("key[%d]: keys are INTEGER or VARCHAR", i);
          x->kc[i].col_id = (uint32_t)cid;
          x->kc[i].type = (immu_value_type)ty;
          x->kc[i].max_len = (uint32_t)sqlite3_column_int64(st, 5);
          if (ty == IMMU_V_VARCHAR && (x->kc[i].max_len < 1 || x->kc[i].max_len > 1024))
            SX_FAIL("key[%d]: a VARCHAR key needs \"max_len\" (1 to 1024)", i);
          x->pk[i] = v;
        } else {
          x->row[i].col_id = (uint32_t)cid;
          x->row[i].v = v;
        }
        i++;
      }
      sqlite3_finalize(st);
      st = 0;
      if (w == 0) {
        if (!i) SX_FAIL("\"key\" needs at least one column");
        x->e.pk_cols = x->kc;
        x->e.pk = x->pk;
        x->e.pk_count = (size_t)i;
      } else {
        x->e.row = x->row;
        x->e.row_count = (size_t)i;
      }
    }
  }
out:
#undef SX_FAIL
  sqlite3_finalize(st);
  if (err) sx_free(x);
  return err;
}

/* Trusted state argument: NULL = none (tx 0), else an ImmutableState. */
static int sx_trusted(sqlite3_value *v, immu_state *t) {
  state_msg m;
  memset(t, 0, sizeof *t);
  if (sqlite3_value_type(v) == SQLITE_NULL) return 1;
  if (sqlite3_value_type(v) != SQLITE_BLOB || !state_decode(sqlite3_value_blob(v), (size_t)sqlite3_value_bytes(v), &m))
    return 0;
  t->tx_id = m.tx;
  memcpy(t->alh, m.alh, IMMU_HASH_SIZE);
  return 1;
}

static void sx_result_state(sqlite3_context *ctx, const char *db, const immu_state *s) {
  buf b = {0, 0, 0, 0};
  pb_bytes(&b, 1, db, strlen(db));
  pb_uint(&b, 2, s->tx_id);
  pb_bytes(&b, 3, s->alh, IMMU_HASH_SIZE);
  result_buf(ctx, &b, SQLITE_OK);
}

/* Common front: message blob, expectation, trusted state. 0 = error set. */
static int sx_args(sqlite3_context *ctx, const char *fname, sqlite3_value *msg, sqlite3_value *exp, sqlite3_value *tr,
                   int need, sql_expect *x, immu_state *trusted) {
  char *err;
  if (sqlite3_value_type(msg) != SQLITE_BLOB && sqlite3_value_type(msg) != SQLITE_NULL) {
    char *m = sqlite3_mprintf("immu: %s: the proof must be a BLOB", fname);
    sqlite3_result_error(ctx, m, -1);
    sqlite3_free(m);
    return 0;
  }
  if (!sx_trusted(tr, trusted)) {
    char *m = sqlite3_mprintf("immu: %s: the trusted state must be NULL or an ImmutableState", fname);
    sqlite3_result_error(ctx, m, -1);
    sqlite3_free(m);
    return 0;
  }
  err = sx_parse(sqlite3_context_db_handle(ctx), (const char *)sqlite3_value_text(exp), need, x);
  if (err) {
    char *m = sqlite3_mprintf("immu: %s: expectation: %s", fname, err);
    sqlite3_result_error(ctx, m, -1);
    sqlite3_free(m);
    sqlite3_free(err);
    return 0;
  }
  return 1;
}

/* The connection's verification cache for expect's public key, or NULL. */
static immu_verify_cache *conn_verify_cache(immu_conn *cs, const immu_expect *e) {
  if (!cs || !e->public_key || e->public_key_len != IMMU_P256_PUBKEY_SIZE) return 0;
  if (cs->vcache && cs->vcache->ready && memcmp(cs->vcache->key, e->public_key, IMMU_P256_PUBKEY_SIZE) == 0)
    return cs->vcache;
  if (!cs->vkey_seen || memcmp(cs->vkey, e->public_key, IMMU_P256_PUBKEY_SIZE) != 0) {
    memcpy(cs->vkey, e->public_key, IMMU_P256_PUBKEY_SIZE); /* first use: plain path */
    cs->vkey_seen = 1;
    return 0;
  }
  if (!cs->vcache && !(cs->vcache = sqlite3_malloc(sizeof *cs->vcache))) return 0;
  return immu_verify_cache_init(cs->vcache, e->public_key, 0) ? cs->vcache : 0;
}

/* immu_verify_sql_entry(entry, expect, trusted_state) */
static void fn_verify_sql_entry(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sql_expect x;
  immu_state trusted, next;
  (void)argc;
  if (!sx_args(ctx, "immu_verify_sql_entry", argv[0], argv[1], argv[2], 1, &x, &trusted)) return;
  x.e.cache = conn_verify_cache(sqlite3_user_data(ctx), &x.e);
  if (sqlite3_value_type(argv[0]) == SQLITE_BLOB &&
      immu_verify_sql_entry(sqlite3_value_blob(argv[0]), (size_t)sqlite3_value_bytes(argv[0]), &x.e, &trusted, &next))
    sx_result_state(ctx, x.db, &next);
  else
    sqlite3_result_null(ctx);
  sx_free(&x);
}

/* immu_verify_tx(vtx, expect, trusted_state); expect names "tx". */
static void fn_verify_tx(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sql_expect x;
  immu_state trusted, next;
  (void)argc;
  if (!sx_args(ctx, "immu_verify_tx", argv[0], argv[1], argv[2], 2, &x, &trusted)) return;
  x.e.cache = conn_verify_cache(sqlite3_user_data(ctx), &x.e);
  if (sqlite3_value_type(argv[0]) == SQLITE_BLOB &&
      immu_verify_tx(sqlite3_value_blob(argv[0]), (size_t)sqlite3_value_bytes(argv[0]), &x.e, (uint64_t)x.tx,
                     &trusted, &next))
    sx_result_state(ctx, x.db, &next);
  else
    sqlite3_result_null(ctx);
  sx_free(&x);
}

/* immu_verify_latest(msg, expect, flags, trusted_state) -> JSON
   {"status": "present"|"deleted"|"absent", "strength": "proven"|"claimed",
    "entry_tx": n, "state": "<hex ImmutableState>"} or NULL. flags 1 =
   IMMU_REQUIRE_PROOF. expect "row": null with "deleted": false = expected
   never written. */
static void fn_verify_latest(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sql_expect x;
  immu_state trusted, next;
  immu_latest_result r;
  (void)argc;
  if (sqlite3_value_type(argv[2]) != SQLITE_INTEGER || sqlite3_value_int64(argv[2]) < 0 ||
      sqlite3_value_int64(argv[2]) > 1) {
    sqlite3_result_error(ctx, "immu: immu_verify_latest: flags must be 0 or 1 (IMMU_REQUIRE_PROOF)", -1);
    return;
  }
  if (!sx_args(ctx, "immu_verify_latest", argv[0], argv[1], argv[3], 1, &x, &trusted)) return;
  x.e.cache = conn_verify_cache(sqlite3_user_data(ctx), &x.e);
  if (sqlite3_value_type(argv[0]) == SQLITE_BLOB &&
      immu_verify_latest(sqlite3_value_blob(argv[0]), (size_t)sqlite3_value_bytes(argv[0]), &x.e,
                         (unsigned)sqlite3_value_int64(argv[2]), &trusted, &next, &r)) {
    buf b = {0, 0, 0, 0};
    sqlite3_str *j = sqlite3_str_new(0);
    size_t i;
    char *out;
    pb_bytes(&b, 1, x.db, strlen(x.db));
    pb_uint(&b, 2, next.tx_id);
    pb_bytes(&b, 3, next.alh, IMMU_HASH_SIZE);
    sqlite3_str_appendf(j, "{\"status\":\"%s\",\"strength\":\"%s\",\"entry_tx\":%llu,\"state\":\"",
                        r.status == IMMU_LATEST_PRESENT ? "present" : r.status == IMMU_LATEST_DELETED ? "deleted" : "absent",
                        r.strength == IMMU_LATEST_PROVEN ? "proven" : "claimed", (unsigned long long)r.entry_tx);
    for (i = 0; i < b.n; i++) sqlite3_str_appendf(j, "%02x", b.p[i]);
    sqlite3_str_appendall(j, "\"}");
    buf_free(&b);
    out = sqlite3_str_finish(j);
    if (out) sqlite3_result_text(ctx, out, -1, sqlite3_free);
    else sqlite3_result_error_nomem(ctx);
  } else {
    sqlite3_result_null(ctx);
  }
  sx_free(&x);
}

/* immu_verify_error(): why the last verification in this process failed
   ("ok" after a success). One process-wide slot (immu_verify_last_error). */
static void fn_verify_error(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  (void)argc;
  (void)argv;
  sqlite3_result_text(ctx, immu_verify_last_error(), -1, SQLITE_STATIC);
}

/* ---- registration ----------------------------------------------------------------
   Per-connection state without sqlite3_set_clientdata (P3, decisions phase5.md
   §2): every SQL function and module of the extension carries the state as
   its user data, with a reference count; the last destructor frees it. The
   C API (immu_set_signer, immu_set_clock) reaches it through the internal
   DIRECTONLY function immu__conn, by binding a typed pointer
   (sqlite3_bind_pointer, SQLite 3.20+). SQL text cannot create such a pointer,
   so from SQL the function does nothing. */

#define IMMU_CONN_PTR "immu-sqlite-conn-" IMMU_VERSION

static void conn_free(immu_conn *cs) {
  sqlite3_free(cs->vcache);
  catalog_clear(cs);
  sqlite3_free(cs->struct_err);
  index_state_free(cs);
  sqlite3_free(cs);
}

static void conn_unref(void *p) {
  immu_conn *cs = p;
  if (--cs->refs == 0) conn_free(cs);
}

typedef struct {
  immu_conn *cs;
} conn_probe;

static void fn_conn(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  conn_probe *p = sqlite3_value_pointer(argv[0], IMMU_CONN_PTR);
  (void)argc;
  if (p) p->cs = sqlite3_user_data(ctx);
  sqlite3_result_null(ctx);
}

/* The extension's state on db, or NULL if immu_register has not completed on
   it (immu__conn is registered last). Preparing reads the schema: if another
   connection holds the file locked and no busy handler is set, this returns
   NULL too. For immu_register that means "register" (the usual case: a new
   connection); for the C API it means SQLITE_MISUSE, after which the caller
   can retry. */
static immu_conn *conn_of(sqlite3 *db) {
  conn_probe p = {0};
  sqlite3_stmt *st;
  if (sqlite3_prepare_v2(db, "SELECT immu__conn(?1)", -1, &st, 0) != SQLITE_OK) return 0;
  if (sqlite3_bind_pointer(st, 1, &p, IMMU_CONN_PTR, 0) == SQLITE_OK) sqlite3_step(st);
  sqlite3_finalize(st);
  return p.cs;
}

int immu_set_signer(sqlite3 *db, immu_signer_fn sign, void *ctx) {
  immu_conn *cs = conn_of(db);
  if (!cs) return SQLITE_MISUSE;
  cs->signer = sign;
  cs->signer_ctx = ctx;
  memset(cs->sigcache, 0, sizeof cs->sigcache);
  return SQLITE_OK;
}

int immu_set_clock(sqlite3 *db, int64_t (*clock)(void *ctx), void *ctx) {
  immu_conn *cs = conn_of(db);
  if (!cs) return SQLITE_MISUSE;
  cs->clock = clock;
  cs->clock_ctx = ctx;
  return SQLITE_OK;
}

/* ---- group commit (docs/decisions/group-commit.md, plan-change 52) ---------------
   Two switches, both explicit. The file switch (_immu_meta deferred_flush,
   immu_group_commit) says that unflushed commits can exist, so every
   publication function syncs the WAL before it reads. The connection switch
   (immu_defer_flush) lets one connection commit ledgered rows with
   synchronous = NORMAL. immu_flush() syncs the WAL and returns the last
   transaction id that is on disk for certain: the application acknowledges
   up to that id. Without the file switch nothing here runs.

   -DIMMU_TEST_NO_PUBLICATION_SYNC leaves out the sync before publication. It
   exists only for the crash test's negative control (tests/test_crash_gc.c),
   which must fail against such a build. */

#define GC_META_KEY "deferred_flush"

/* 1 if main is in WAL mode. */
static int gc_is_wal(sqlite3 *db) {
  sqlite3_stmt *st;
  int wal = 0;
  if (sqlite3_prepare_v2(db, "SELECT journal_mode FROM pragma_journal_mode", -1, &st, 0) != SQLITE_OK) return 0;
  if (sqlite3_step(st) == SQLITE_ROW) {
    const char *m = (const char *)sqlite3_column_text(st, 0);
    wal = m && sqlite3_stricmp(m, "wal") == 0;
  }
  sqlite3_finalize(st);
  return wal;
}

/* 1 if the storage of main reports power-safe overwrite. */
static int gc_psow(sqlite3 *db) {
  sqlite3_file *fd = 0;
  if (sqlite3_file_control(db, "main", SQLITE_FCNTL_FILE_POINTER, &fd) != SQLITE_OK || !fd || !fd->pMethods) return 0;
  return (fd->pMethods->xDeviceCharacteristics(fd) & SQLITE_IOCAP_POWERSAFE_OVERWRITE) != 0;
}

/* Sync the WAL file of main. The connection must have read the database
   before (the WAL is opened by the first read). */
static int gc_wal_sync(sqlite3 *db) {
  sqlite3_file *fd = 0;
  int rc = sqlite3_file_control(db, "main", SQLITE_FCNTL_JOURNAL_POINTER, &fd);
  if (rc != SQLITE_OK) return rc;
  if (!fd || !fd->pMethods) return SQLITE_IOERR_FSYNC;
  return fd->pMethods->xSync(fd, SQLITE_SYNC_FULL);
}

static int gc_synchronous(sqlite3 *db) {
  sqlite3_stmt *st;
  int v = -1;
  if (sqlite3_prepare_v2(db, "SELECT synchronous FROM pragma_synchronous('main')", -1, &st, 0) != SQLITE_OK) return -1;
  if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int(st, 0);
  sqlite3_finalize(st);
  return v;
}

/* Reasons that refuse both switches; NULL if none. Switching off needs no
   particular storage (need_storage = 0). */
static const char *gc_refusal(immu_conn *cs, int need_storage) {
  sqlite3 *db = cs->db;
  if (!sqlite3_get_autocommit(db)) return "immu: group commit cannot be changed inside a transaction (COMMIT first)";
  if (!is_initialized(cs)) return "immu: the file is not initialised; run SELECT immu_init('<name>') first";
  if (meta_int(cs, "frozen", 1) != 0) return "immu: the ledger is frozen; group commit cannot be changed";
  if (!need_storage) return 0;
  if (!gc_is_wal(db))
    return "immu: group commit needs WAL mode (PRAGMA journal_mode = WAL): with a rollback journal a deferred"
           " flush can corrupt the file on power loss";
  if (!gc_psow(db))
    return "immu: group commit needs storage with power-safe overwrite; this file was opened with psow=0 or"
           " its file system does not report it";
  return 0;
}

/* immu_group_commit('on' | 'off'): the file switch. */
static void fn_group_commit(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  const char *a = (const char *)sqlite3_value_text(argv[0]), *err;
  int on, rc, sync;
  (void)argc;
  if (!a || (strcmp(a, "on") && strcmp(a, "off"))) {
    sqlite3_result_error(ctx, "immu: immu_group_commit('on' | 'off')", -1);
    return;
  }
  on = strcmp(a, "on") == 0;
  if (cs->defer) {
    sqlite3_result_error(ctx, "immu: immu_group_commit is not available on a connection that defers its flush"
                              " (run SELECT immu_defer_flush(0) first)", -1);
    return;
  }
  if ((err = gc_refusal(cs, on)) != 0) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  sync = gc_synchronous(db);
  if (sync != 2 && sync != 3) {
    sqlite3_result_error(ctx, "immu: immu_group_commit requires PRAGMA synchronous = FULL or EXTRA on its own"
                              " connection: its commit flushes everything before it", -1);
    return;
  }
  rc = SQLITE_OK;
  if (meta_int(cs, GC_META_KEY, -1) < 0) {
    /* First use on this file. 'off' on a file that never had the switch
       changes nothing. All of this is one transaction (the statement's). */
    if (!on) {
      sqlite3_result_int(ctx, 0);
      return;
    }
    rc = sqlite3_exec(db, "DROP TRIGGER main._immu_meta_bu;" META_BU_GC_SQL, 0, 0, 0);
    if (rc == SQLITE_OK)
      rc = exec_args(cs, "INSERT INTO main._immu_meta (key, value) VALUES ('" GC_META_KEY "', 0)", 0);
    if (rc == SQLITE_OK)
      rc = exec_args(cs, "INSERT OR IGNORE INTO main._immu_meta (key, value) VALUES ('required_features', ?1)", "i",
                     (sqlite3_int64)IMMU_FEATURE_DEFERRED_FLUSH);
  }
  if (rc == SQLITE_OK) rc = exec_args(cs, "UPDATE main._immu_meta SET value = ?1 WHERE key = '" GC_META_KEY "'", "i", (sqlite3_int64)on);
  if (rc != SQLITE_OK) {
    admin_error(ctx, db, rc, 0);
    return;
  }
  sqlite3_result_int(ctx, on);
}

/* immu_flush() without the result: last tx id, then the sync. */
static int gc_flush(immu_conn *cs, sqlite3_int64 *last) {
  *last = last_tx_id(cs);
  if (*last < 0) return SQLITE_ERROR;
  if (!gc_is_wal(cs->db)) return SQLITE_OK; /* every commit was flushed by SQLite */
  return gc_wal_sync(cs->db);
}

/* immu_flush(): the id of the last transaction that is on disk for certain. */
static void fn_flush(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3_int64 last = 0;
  int rc;
  (void)argc;
  (void)argv;
  if (sqlite3_txn_state(cs->db, "main") == SQLITE_TXN_WRITE) {
    sqlite3_result_error(ctx, "immu: immu_flush is not allowed inside a write transaction (COMMIT first)", -1);
    return;
  }
  rc = gc_flush(cs, &last);
  if (rc != SQLITE_OK) {
    char *m = sqlite3_mprintf("immu: immu_flush failed (%s); do not acknowledge", last < 0 ? "not initialised" : sqlite3_errstr(rc));
    sqlite3_result_error(ctx, m, -1);
    sqlite3_free(m);
    return;
  }
  sqlite3_result_int64(ctx, last);
}

/* immu_defer_flush(1 | 0): the connection switch. */
static void fn_defer_flush(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  sqlite3_int64 v = sqlite3_value_int64(argv[0]), last = 0;
  const char *err;
  int rc;
  (void)argc;
  if (sqlite3_value_type(argv[0]) != SQLITE_INTEGER || (v != 0 && v != 1)) {
    sqlite3_result_error(ctx, "immu: immu_defer_flush(1 | 0)", -1);
    return;
  }
  if (v == 1) {
    if ((err = gc_refusal(cs, 1)) != 0) {
      sqlite3_result_error(ctx, err, -1);
      return;
    }
    if (meta_int(cs, GC_META_KEY, 0) != 1) {
      sqlite3_result_error(ctx, "immu: group commit is off for this file; an administrator runs"
                                " SELECT immu_group_commit('on') first", -1);
      return;
    }
    rc = sqlite3_exec(db, "PRAGMA main.synchronous = NORMAL", 0, 0, 0);
    if (rc != SQLITE_OK || gc_synchronous(db) != 1) {
      sqlite3_result_error(ctx, "immu: immu_defer_flush could not set PRAGMA synchronous = NORMAL", -1);
      return;
    }
    cs->defer = 1;
    sqlite3_result_int(ctx, 1);
    return;
  }
  if (!sqlite3_get_autocommit(db)) {
    sqlite3_result_error(ctx, "immu: immu_defer_flush cannot be changed inside a transaction (COMMIT first)", -1);
    return;
  }
  if (cs->defer) {
    rc = gc_flush(cs, &last);
    if (rc == SQLITE_OK) rc = sqlite3_exec(db, "PRAGMA main.synchronous = FULL", 0, 0, 0);
    if (rc != SQLITE_OK || gc_synchronous(db) != 2) {
      sqlite3_result_error(ctx, "immu: immu_defer_flush(0) failed to flush or to set PRAGMA synchronous = FULL", -1);
      return;
    }
    cs->defer = 0;
  }
  sqlite3_result_int(ctx, 0);
}

/* ---- checkpoint policy (plan-change 53) ------------------------------------------
   immu_checkpoint([bound_mib [, rounds [, wait_ms]]]), called about once a
   second on a connection of its own (a checkpointer thread or timer), not on
   the writer: run on the writer, the copying and the sync stop its commits
   (measured: p99 326 ms with the index). One PASSIVE checkpoint. If the WAL in use
   was above bound_mib (default 256), then `rounds` times (default 3): sync
   the database file without any lock, PASSIVE again; then RESTART, waiting
   at most wait_ms (default 250) for readers.

   Why the syncs: a PASSIVE that does not reach the end of the WAL writes
   pages into the database file without syncing it. The RESTART after it
   would sync them all while it holds the write lock, and every writer waits
   (docs/bench-results.md, "the write tail under group commit"). Why a short
   wait: a RESTART holds the write lock while it waits for readers.

   Nothing here touches the ledger. A checkpoint syncs the WAL before it
   copies frames, so deferred commits are flushed by it, never lost
   (docs/decisions/group-commit.md, the table of interleavings). The result is
   JSON text: {"wal_frames":N,"backfilled":N,"rounds":N,"restart":"no"|"done"|"busy","passive":"ok"|"busy"}.
   "restart":"busy" means a reader (or another writer) held the WAL past
   wait_ms; the WAL keeps growing until a later call succeeds. */

#define CK_BOUND_MIB 256
#define CK_ROUNDS 3
#define CK_WAIT_MS 250

/* Sync the database file of main itself. No lock is taken or needed. */
static int ck_db_sync(sqlite3 *db) {
  sqlite3_file *fd = 0;
  int rc = sqlite3_file_control(db, "main", SQLITE_FCNTL_FILE_POINTER, &fd);
  if (rc != SQLITE_OK) return rc;
  if (!fd || !fd->pMethods) return SQLITE_IOERR_FSYNC;
  return fd->pMethods->xSync(fd, SQLITE_SYNC_FULL);
}

/* First column of a one-row query as an integer; -1 on error. */
static sqlite3_int64 ck_int(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st;
  sqlite3_int64 v = -1;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) != SQLITE_OK) return -1;
  if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return v;
}

static void ck_error(sqlite3_context *ctx, sqlite3 *db, int rc, const char *what) {
  char *m;
  if (rc == SQLITE_LOCKED)
    m = sqlite3_mprintf("immu: immu_checkpoint: %s failed because a statement of this connection is still reading"
                        " (reset or finalize it first)", what);
  else
    m = sqlite3_mprintf("immu: immu_checkpoint: %s failed (%s)", what, sqlite3_errmsg(db));
  sqlite3_result_error(ctx, m, -1);
  sqlite3_free(m);
}

static void fn_checkpoint(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  sqlite3_int64 arg[3] = {CK_BOUND_MIB, CK_ROUNDS, CK_WAIT_MS}, max[3] = {1048576, 10, 60000}, page, old_wait;
  static const char *const names[3] = {"bound_mib", "rounds", "wait_ms"};
  const char *restart = "no", *passive = "ok";
  int i, rc, nlog = 0, nckpt = 0, wal_frames, backfilled, rounds = 0, sync;
  char *out;

  if (argc > 3) {
    sqlite3_result_error(ctx, "immu: immu_checkpoint([bound_mib [, rounds [, wait_ms]]])", -1);
    return;
  }
  for (i = 0; i < argc; i++) {
    if (sqlite3_value_type(argv[i]) != SQLITE_INTEGER || sqlite3_value_int64(argv[i]) < 0 ||
        sqlite3_value_int64(argv[i]) > max[i]) {
      char *m = sqlite3_mprintf("immu: immu_checkpoint: %s must be an integer from 0 to %lld", names[i], max[i]);
      sqlite3_result_error(ctx, m, -1);
      sqlite3_free(m);
      return;
    }
    arg[i] = sqlite3_value_int64(argv[i]);
  }
  if (!sqlite3_get_autocommit(db)) {
    sqlite3_result_error(ctx, "immu: immu_checkpoint is not allowed inside a transaction (COMMIT first)", -1);
    return;
  }
  if (!gc_is_wal(db)) {
    sqlite3_result_error(ctx, "immu: immu_checkpoint needs WAL mode (PRAGMA journal_mode = WAL)", -1);
    return;
  }
  sync = gc_synchronous(db);
  if (sync < 1) {
    sqlite3_result_error(ctx, "immu: immu_checkpoint needs PRAGMA synchronous = NORMAL or above on this connection:"
                              " with OFF a checkpoint does not sync and can lose flushed commits", -1);
    return;
  }
  page = ck_int(db, "PRAGMA main.page_size");
  if (page <= 0) {
    ck_error(ctx, db, SQLITE_ERROR, "reading the page size");
    return;
  }

  rc = sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_PASSIVE, &nlog, &nckpt);
  if (rc == SQLITE_BUSY) {
    passive = "busy"; /* another connection is checkpointing; nothing to do now */
    nlog = nckpt = 0;
  } else if (rc != SQLITE_OK) {
    ck_error(ctx, db, rc, "PASSIVE");
    return;
  }
  wal_frames = nlog;
  backfilled = nckpt;

  if (rc == SQLITE_OK && (sqlite3_int64)nlog * (page + 24) > arg[0] * 1048576) {
    for (rounds = 0; rounds < (int)arg[1]; rounds++) {
      rc = ck_db_sync(db);
      if (rc != SQLITE_OK) {
        ck_error(ctx, db, rc, "the sync of the database file");
        return;
      }
      rc = sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_PASSIVE, &nlog, &nckpt);
      if (rc != SQLITE_OK && rc != SQLITE_BUSY) {
        ck_error(ctx, db, rc, "PASSIVE");
        return;
      }
    }
    /* A connection with busy_timeout gets wait_ms for the RESTART and its own
       timeout back. With a custom busy handler (PRAGMA busy_timeout reads 0)
       that handler decides: it cannot be read back, so it is not replaced. */
    old_wait = ck_int(db, "PRAGMA busy_timeout");
    if (old_wait > 0) sqlite3_busy_timeout(db, (int)arg[2]);
    rc = sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_RESTART, &nlog, &nckpt);
    if (old_wait > 0) sqlite3_busy_timeout(db, (int)old_wait);
    if (rc == SQLITE_OK) restart = "done";
    else if (rc == SQLITE_BUSY) restart = "busy";
    else {
      ck_error(ctx, db, rc, "RESTART");
      return;
    }
  }
  out = sqlite3_mprintf("{\"wal_frames\":%d,\"backfilled\":%d,\"rounds\":%d,\"restart\":\"%s\",\"passive\":\"%s\"}",
                        wal_frames, backfilled, rounds, restart, passive);
  if (!out) {
    sqlite3_result_error_nomem(ctx);
    return;
  }
  sqlite3_result_text(ctx, out, -1, sqlite3_free);
}

typedef void (*gc_fn)(sqlite3_context *, int, sqlite3_value **);

/* Publication with the file switch on: hold a read snapshot, sync the WAL,
   then let the function read. Everything in the snapshot was written to the
   WAL before the sync began. */
static void gc_pub_call(sqlite3_context *ctx, int argc, sqlite3_value **argv, gc_fn fn) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3_stmt *hold = 0;
  if (sqlite3_txn_state(cs->db, "main") != SQLITE_TXN_WRITE &&
      stmt_get(cs, "SELECT value FROM main._immu_meta WHERE key = '" GC_META_KEY "'", &hold) == SQLITE_OK) {
    if (sqlite3_step(hold) != SQLITE_ROW || sqlite3_column_int64(hold, 0) != 1) {
      stmt_put(cs, hold); /* the switch is off or was never set: as without group commit */
      hold = 0;
    }
  }
  /* hold stays on its row until the function returns: the read transaction
     stays open, and the function's statements read the same snapshot. */
#ifndef IMMU_TEST_NO_PUBLICATION_SYNC
  /* The data version belongs to the snapshot just taken. If this connection
     synced at the same version, nothing was committed since. */
  if (hold && gc_is_wal(cs->db) && (!cs->have_synced || cs->synced_dv != data_version(cs->db))) {
    int rc = gc_wal_sync(cs->db);
    cs->have_synced = rc == SQLITE_OK;
    cs->synced_dv = data_version(cs->db);
    if (rc != SQLITE_OK) {
      char *m = sqlite3_mprintf("immu: publication refused: the WAL could not be flushed (%s)", sqlite3_errstr(rc));
      stmt_put(cs, hold);
      sqlite3_result_error(ctx, m, -1);
      sqlite3_free(m);
      return;
    }
  }
#endif
  fn(ctx, argc, argv);
  stmt_put(cs, hold);
}

/* Admin functions refuse on a connection that defers its flush. */
static void gc_admin_call(sqlite3_context *ctx, int argc, sqlite3_value **argv, gc_fn fn) {
  immu_conn *cs = sqlite3_user_data(ctx);
  if (cs->defer) {
    sqlite3_result_error(ctx, "immu: admin functions are not available on a connection that defers its flush"
                              " (run SELECT immu_defer_flush(0) first, or use another connection)", -1);
    return;
  }
  fn(ctx, argc, argv);
}

/* Every publication function and every admin function is registered through
   its wrapper. */
#define GC_PUB(f) \
  static void f##_pub(sqlite3_context *c, int n, sqlite3_value **v) { gc_pub_call(c, n, v, f); }
#define GC_ADM(f) \
  static void f##_adm(sqlite3_context *c, int n, sqlite3_value **v) { gc_admin_call(c, n, v, f); }
GC_PUB(fn_attach_signature)
GC_PUB(fn_export_tx)
GC_PUB(fn_head)
GC_PUB(fn_latest_claim)
GC_PUB(fn_state)
GC_PUB(fn_tx_alh)
GC_PUB(fn_verifiable_latest)
GC_PUB(fn_verifiable_sql_get)
GC_PUB(fn_verifiable_tx)
GC_ADM(fn_alter)
GC_ADM(fn_backfill)
GC_ADM(fn_disable)
GC_ADM(fn_enable)
GC_ADM(fn_freeze)
GC_ADM(fn_index_enable)
GC_ADM(fn_init)
GC_ADM(fn_pin_signer)
GC_ADM(fn_record_state)
GC_ADM(fn_unfreeze)

typedef void (*immu_sql_fn)(sqlite3_context *, int, sqlite3_value **);

/* Register one SQL function holding a reference to cs. SQLite calls the
   destructor (dropping the reference) also when registration fails. */
static int reg_fn(immu_conn *cs, const char *name, int nargs, int flags, immu_sql_fn fn) {
  cs->refs++;
  return sqlite3_create_function_v2(cs->db, name, nargs, SQLITE_UTF8 | flags, cs, fn, 0, 0, conn_unref);
}

#ifndef SQLITE_OMIT_VIRTUALTABLE
static int reg_module(immu_conn *cs, const char *name, const sqlite3_module *m) {
  cs->refs++;
  return sqlite3_create_module_v2(cs->db, name, m, cs, conn_unref);
}
#endif

/* Flags (decisions phase5.md §3): admin and publication functions are
   DIRECTONLY, so no trigger or view (and no schema of an untrusted file) can
   call them. immu_record is the one function triggers call; it reads the row
   itself (plan-changes 17), so it is INNOCUOUS. */
#define F_ADMIN SQLITE_DIRECTONLY
#define F_PUB SQLITE_DIRECTONLY
#define F_PURE (SQLITE_INNOCUOUS | SQLITE_DETERMINISTIC)

static const struct {
  const char *name;
  int nargs, flags;
  immu_sql_fn fn;
} FUNCS[] = {
    {"immu_record", -1, SQLITE_INNOCUOUS, fn_record},
    {"immu_init", 1, F_ADMIN, fn_init_adm},
    {"immu_init", 2, F_ADMIN, fn_init_adm},
    {"immu_enable", 1, F_ADMIN, fn_enable_adm},
    {"immu_enable", 2, F_ADMIN, fn_enable_adm},
    {"immu_enable", 3, F_ADMIN, fn_enable_adm},
    {"immu_backfill", 1, F_ADMIN, fn_backfill_adm},
    {"immu_disable", 1, F_ADMIN, fn_disable_adm},
    {"immu_alter", 2, F_ADMIN, fn_alter_adm},
    {"immu_index_enable", 0, F_ADMIN, fn_index_enable_adm},
    {"immu_pin_signer", 1, F_ADMIN, fn_pin_signer_adm},
    {"immu_record_state", 4, F_ADMIN, fn_record_state_adm},
    {"immu_freeze", 1, F_ADMIN, fn_freeze_adm},
    {"immu_unfreeze", 2, F_ADMIN, fn_unfreeze_adm},
    {"immu_state", 0, F_PUB, fn_state_pub},
    {"immu_state", 1, F_PUB, fn_state_pub},
    {"immu_attach_signature", 3, F_PUB, fn_attach_signature_pub},
    {"immu_state_digest", 1, F_PURE, fn_state_digest},
    {"immu_state_digest", 2, F_PURE, fn_state_digest},
    {"immu_version", 0, F_PURE, fn_version},
    {"immu_verify_sql_entry", 3, F_PURE, fn_verify_sql_entry},
    {"immu_verify_tx", 3, F_PURE, fn_verify_tx},
    {"immu_verify_latest", 4, F_PURE, fn_verify_latest},
    {"immu_verify_error", 0, SQLITE_INNOCUOUS, fn_verify_error},
    {"immu_verifiable_tx", 2, F_PUB, fn_verifiable_tx_pub},
    {"immu_verifiable_sql_get", -1, F_PUB, fn_verifiable_sql_get_pub},
    {"immu_latest_claim", -1, F_PUB, fn_latest_claim_pub},
    {"immu_verifiable_latest", -1, F_PUB, fn_verifiable_latest_pub},
    {"immu_export_tx", 1, F_PUB, fn_export_tx_pub},
    {"immu_head", 0, F_PUB, fn_head_pub},
    {"immu_tx_alh", 1, F_PUB, fn_tx_alh_pub},
    {"immu_group_commit", 1, F_ADMIN, fn_group_commit},
    {"immu_defer_flush", 1, SQLITE_DIRECTONLY, fn_defer_flush},
    {"immu_flush", 0, SQLITE_DIRECTONLY, fn_flush},
    {"immu_checkpoint", -1, SQLITE_DIRECTONLY, fn_checkpoint},
    {0, 0, 0, 0}};

/* Set main.synchronous to FULL unless it is EXTRA (P6). Set explicitly even
   when it reads FULL: an unset value follows SQLITE_DEFAULT_WAL_SYNCHRONOUS
   when the file switches to WAL, which is NORMAL on Apple's SQLite (phase5.md
   E8), while an explicit setting survives the switch. Best effort: both
   PRAGMAs read the schema, so a file locked by a writer at this moment
   (rollback journal, no busy handler yet) or an open transaction ("Safety
   level may not be changed inside a transaction") leaves the setting as it
   is. Registration never fails for that; immu_record and publication check
   the setting on every call and fail with the fix. */
static void raise_synchronous(sqlite3 *db) {
  sqlite3_stmt *st;
  int sync = -1;
  if (!sqlite3_get_autocommit(db)) return;
  if (sqlite3_prepare_v2(db, "PRAGMA main.synchronous", -1, &st, 0) != SQLITE_OK) return;
  if (sqlite3_step(st) == SQLITE_ROW) sync = sqlite3_column_int(st, 0);
  sqlite3_finalize(st);
  if (sync == 3 || sync < 0) return;
  sqlite3_exec(db, "PRAGMA main.synchronous = FULL", 0, 0, 0);
}

/* Oldest SQLite the extension runs on: 3.37.0, for STRICT tables (P3). The
   loadable form must not call any newer API through sqlite3_api before this
   check. Overridable only so the test suite can exercise the failure. */
#ifndef IMMU_SQLITE_MIN
#define IMMU_SQLITE_MIN 3037000
#endif
#if SQLITE_VERSION_NUMBER < 3037000
#error "immu-sqlite needs sqlite3.h from SQLite 3.37.0 or later"
#endif

/* sqlite3_compileoption_used, which a library built with
   SQLITE_OMIT_COMPILEOPTION_DIAGS lacks (a 0 slot in sqlite3_api). */
static int option_used(const char *name) {
#if !defined(SQLITE_CORE) && !defined(SQLITE_OMIT_LOAD_EXTENSION)
  if (!sqlite3_api->compileoption_used) return 0;
#endif
  return sqlite3_compileoption_used(name);
}

/* NULL if this SQLite is usable, else the reason (sqlite3_malloc'd). Reads
   no schema, so it works on a file another connection has locked. */
static char *version_error(void) {
  int v = sqlite3_libversion_number();
  if (v < IMMU_SQLITE_MIN)
    return sqlite3_mprintf("immu: needs SQLite %d.%d.%d or later (STRICT tables); this is SQLite %s",
                           IMMU_SQLITE_MIN / 1000000, IMMU_SQLITE_MIN / 1000 % 1000, IMMU_SQLITE_MIN % 1000,
                           sqlite3_libversion());
  /* Options, immu_history keys and the audit use the JSON functions: built in
     from 3.38 (unless SQLITE_OMIT_JSON), a compile option in 3.37. */
  if (option_used("SQLITE_OMIT_JSON") || (v < 3038000 && !option_used("SQLITE_ENABLE_JSON1")))
    return sqlite3_mprintf("immu: this SQLite %s has no JSON functions; use 3.38 or later, or build 3.37 with"
                           " SQLITE_ENABLE_JSON1",
                           sqlite3_libversion());
  return 0;
}

static int register_all(sqlite3 *db, char **err) {
  immu_conn *cs;
  int rc, i;
  char *verr = version_error();
  if (verr) {
    sqlite3_log(SQLITE_ERROR, "%s", verr);
    if (err) *err = verr;
    else sqlite3_free(verr);
    return SQLITE_ERROR;
  }
  if (conn_of(db)) return SQLITE_OK; /* idempotent: keep the existing state */
  cs = sqlite3_malloc(sizeof *cs);
  if (!cs) return SQLITE_NOMEM;
  memset(cs, 0, sizeof *cs);
  cs->db = db;
  cs->refs = 1; /* held by this function until registration is done */
  sqlite3_randomness(sizeof cs->owner, cs->owner);
  rc = sqlite3_exec(db, "PRAGMA recursive_triggers = ON", 0, 0, 0); /* reads no schema */
#ifndef SQLITE_OMIT_VIRTUALTABLE
  if (rc == SQLITE_OK) rc = reg_module(cs, "_immu_stmt_cache", &cache_module);
#endif
  for (i = 0; rc == SQLITE_OK && FUNCS[i].name; i++)
    rc = reg_fn(cs, FUNCS[i].name, FUNCS[i].nargs, FUNCS[i].flags, FUNCS[i].fn);
  if (rc == SQLITE_OK) rc = inspect_register(db, cs);
  /* Last: its presence means the registration is complete. */
  if (rc == SQLITE_OK) rc = reg_fn(cs, "immu__conn", 1, SQLITE_DIRECTONLY, fn_conn);
  if (rc == SQLITE_OK) raise_synchronous(db);
  if (rc != SQLITE_OK && err && !*err) *err = sqlite3_mprintf("immu: registration failed: %s", sqlite3_errstr(rc));
  conn_unref(cs);
  return rc;
}

int immu_register(sqlite3 *db) { return register_all(db, 0); }

#ifdef _WIN32
__declspec(dllexport)
#endif
int sqlite3_immu_init(sqlite3 *db, char **pzErrMsg, const sqlite3_api_routines *pApi) {
#ifndef SQLITE_CORE
  SQLITE_EXTENSION_INIT2(pApi);
#else
  (void)pApi;
#endif
  return register_all(db, pzErrMsg);
}
