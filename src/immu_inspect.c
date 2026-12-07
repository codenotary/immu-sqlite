/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Inspection: immu_history and immu_audit (plan, "SQL API"; decisions
 * docs/decisions/phase2.md section 6). Included by immu.c just before the
 * registration section, so the internal helpers there are visible.
 *
 * Both are eponymous-only virtual tables (table-valued functions). Neither
 * writes, and neither publishes: they may run inside or outside a write
 * transaction and do not need synchronous = FULL.
 *
 * Every statement here is prepared with sqlite3_prepare_v2 and finalized by
 * its user. The statement cache of immu.c (stmt_get and the helpers built on
 * it) is keyed by the SQL string's address and must only see literals; the
 * inspection code builds SQL dynamically and is not on a hot path, so it does
 * not use the cache at all.
 *
 * ---- immu_history(table, pk1 [, pk2 ... pk8]) ---------------------------
 *
 *   columns: tx_id INTEGER, ts INTEGER, deleted INTEGER (0/1),
 *            col_id INTEGER, col_name TEXT, value ANY
 *   hidden:  tbl, pk1 .. pk8 (the arguments)
 *
 * One row per (version, non-NULL column) of one row, oldest version first,
 * then by col_id, decoded from the _immu_entries values of the table's
 * current table_id. col_name is the name _immu_columns held for that column
 * at the entry's transaction (plan, historical decoding rule); an id with no
 * row covering that transaction (a dropped column) decodes with its last
 * name. A deletion yields the row's last value with deleted = 1.
 *
 * Key values are SQL arguments in key order (the caller's adaptation of the
 * decisions doc, which passes a JSON array for multi-column keys). For
 * compatibility a single TEXT argument holding a JSON array is also accepted
 * for a multi-column key. A disabled or unknown table is an error.
 *
 * ---- immu_audit([table]) ------------------------------------------------
 *
 *   columns: "check" TEXT, table_name TEXT, pk TEXT, tx_id INTEGER, detail TEXT
 *   hidden:  tbl (the optional argument)
 *
 * Full recomputation, linear in the size of the ledger (index lookups make
 * the row checks O(n log n)). Zero rows means clean. pk is an SQL literal,
 * or a JSON array for multi-column keys. The optional table argument narrows
 * the per-table checks (table_missing, schema, trigger, catalog,
 * backfill_pending and the row checks) to that table; the chain checks are
 * shared by all tables and always run in full.
 *
 * Check names (stable identifiers):
 *
 *   meta               _immu_meta: format_version 1, db_name non-empty text,
 *                      sql_db_id and the limits positive integers, frozen 0
 *                      or 1, catalog_version an integer, and a pinned
 *                      signer_public_key a 65-byte uncompressed point
 *                      (0x04 prefix). The curve membership of the point is
 *                      not checked here.
 *   shadow             The shadow tables, their index and protection
 *                      triggers exist and their sqlite_schema.sql equals
 *                      what immu_init creates now (rebuilt in a private
 *                      in-memory database); no extra objects on _immu_*
 *                      tables. Catches dropped or edited protection triggers
 *                      and attacker triggers on the shadow tables.
 *   hvalue             sha256(value) != hvalue.
 *   entry              Key or value over the limits; md other than empty or
 *                      00; unknown key prefix; R. key with another db id, an
 *                      unknown table id, or a table_id helper that differs
 *                      from the id in the key; CTL. key with a table_id
 *                      helper; R. value that does not decode (count, ids,
 *                      lengths); undecodable R. key during the row checks.
 *   idx                idx of a finalized transaction is not 0..n-1 in key
 *                      order (reported once per transaction).
 *   eh                 Stored Eh differs from the root over the entries.
 *   alh                Stored Alh differs from the Alh recomputed from the
 *                      stored header (stored Eh when present).
 *   chain              Transaction ids dense from 1; n_entries = number of
 *                      entries and within max_entries; every transaction has
 *                      entries; entries belong to an existing transaction;
 *                      prev_alh = previous Alh (genesis sha256("")); bl_tx_id
 *                      = tx_id - 1; bl_root = tree root over Alh 1..tx_id-1
 *                      (the first mismatch, then a count); only the last
 *                      transaction may be unfinalized.
 *   tree               Every _immu_nodes row recomputed from the Alh of the
 *                      finalized transactions; no missing, differing or
 *                      extra nodes.
 *   state              Each _immu_states row names an existing transaction,
 *                      its alh equals that transaction's Alh, and a non-NULL
 *                      signature verifies under the pinned key when one is
 *                      pinned. (A cut-off tail shows up here when a state of
 *                      a later transaction was recorded.)
 *   catalog            _immu_tables / _immu_columns are consistent (table
 *                      ids dense from 1, enabled_tx/disabled_tx plausible,
 *                      column ids dense, one row chain per id with constant
 *                      type, max_len and key position, dropped only last,
 *                      key positions complete), and the latest CTL.TABLE,
 *                      CTL.COLUMN and CTL.INDEX entries in the ledger equal
 *                      their encoding (deletions for dropped columns and
 *                      disabled tables); no unexpected catalog entries.
 *   table_missing      An enabled table is no longer in sqlite_schema.
 *   schema             pragma_table_xinfo vs the current _immu_columns
 *                      (count, order, names, mapped types, key positions,
 *                      NOT NULL), ordinary table, no generated columns, key
 *                      collation BINARY. Catches ALTER TABLE that bypassed
 *                      immu_alter. Also reported when the row checks cannot
 *                      run because the table no longer has the columns.
 *   trigger            Each generated trigger exists and its sql equals the
 *                      text create_triggers generates now, byte for byte; no
 *                      extra _immu_* trigger on the table.
 *   backfill_pending   One row per enabled table with a non-NULL backfill
 *                      cursor (pk = the cursor's key, NULL = start).
 *   row_missing_entry  Live row whose key has no entry, or whose latest
 *                      entry is a deletion. Suppressed for keys after a
 *                      pending backfill cursor.
 *   row_mismatch       Re-encoded live row != its latest entry's value, or
 *                      a live value the column type does not allow.
 *   entry_without_row  Latest entry for a key of an enabled table is not a
 *                      deletion but the row is absent. (The decisions doc's
 *                      name; the caller's brief called it entry_missing_row.)
 *   index              Current-value index (decisions phase3-4 §6): the
 *                      tree is rebuilt in memory by replaying every entry in
 *                      transaction order (keys before the enabling point
 *                      included, so the tree at enabling is the latest entry
 *                      of every key); every finalized transaction from
 *                      index_from_tx on has index_root equal to the rebuilt
 *                      root after it, earlier ones have none; the final
 *                      _immu_index and _immu_index_deep rows (one per chunk,
 *                      src/immu_index.c) hold exactly the rebuilt tree's
 *                      leaves and bottom-level internal nodes, each equal to
 *                      the rebuilt node, under the canonical id or path and
 *                      in canonical encoding, no missing or extra nodes and
 *                      no empty rows; _immu_meta index = 1 with a positive
 *                      index_from_tx, or neither key, empty index tables
 *                      and no index_root when the index is off. The Alh
 *                      checks above include the root in the header metadata.
 */

#include <stdlib.h> /* qsort, bsearch */

#ifndef SQLITE_OMIT_VIRTUALTABLE

/* ---- shared helpers ----------------------------------------------------- */

/* An owned SQL value. */
typedef struct {
  int type; /* SQLITE_INTEGER, SQLITE_FLOAT, SQLITE_TEXT, SQLITE_BLOB, SQLITE_NULL */
  sqlite3_int64 i;
  double d;
  unsigned char *p; /* text or blob bytes (sqlite3_malloc), NUL-terminated */
  int n;
} ins_val;

static void iv_free(ins_val *v) {
  sqlite3_free(v->p);
  memset(v, 0, sizeof *v);
}

static int iv_set_bytes(ins_val *v, int type, const void *p, int n) {
  v->type = type;
  v->n = n;
  v->p = sqlite3_malloc(n + 1);
  if (!v->p) return SQLITE_NOMEM;
  if (n) memcpy(v->p, p, (size_t)n);
  v->p[n] = 0;
  return SQLITE_OK;
}

static int iv_from_value(ins_val *v, sqlite3_value *x) {
  memset(v, 0, sizeof *v);
  v->type = sqlite3_value_type(x);
  switch (v->type) {
    case SQLITE_INTEGER: v->i = sqlite3_value_int64(x); return SQLITE_OK;
    case SQLITE_FLOAT: v->d = sqlite3_value_double(x); return SQLITE_OK;
    case SQLITE_TEXT: return iv_set_bytes(v, SQLITE_TEXT, sqlite3_value_text(x), sqlite3_value_bytes(x));
    case SQLITE_BLOB: return iv_set_bytes(v, SQLITE_BLOB, sqlite3_value_blob(x), sqlite3_value_bytes(x));
    default: v->type = SQLITE_NULL; return SQLITE_OK;
  }
}

static void iv_result(sqlite3_context *ctx, const ins_val *v) {
  switch (v->type) {
    case SQLITE_INTEGER: sqlite3_result_int64(ctx, v->i); break;
    case SQLITE_FLOAT: sqlite3_result_double(ctx, v->d); break;
    case SQLITE_TEXT: sqlite3_result_text(ctx, (const char *)v->p, v->n, SQLITE_TRANSIENT); break;
    case SQLITE_BLOB: sqlite3_result_blob(ctx, v->p, v->n, SQLITE_TRANSIENT); break;
    default: sqlite3_result_null(ctx);
  }
}

static int iv_bind(sqlite3_stmt *st, int i, const ins_val *v) {
  switch (v->type) {
    case SQLITE_INTEGER: return sqlite3_bind_int64(st, i, v->i);
    case SQLITE_FLOAT: return sqlite3_bind_double(st, i, v->d);
    case SQLITE_TEXT: return sqlite3_bind_text(st, i, (const char *)v->p, v->n, SQLITE_TRANSIENT);
    case SQLITE_BLOB: return sqlite3_bind_blob(st, i, v->p, v->n, SQLITE_TRANSIENT);
    default: return sqlite3_bind_null(st, i);
  }
}

static uint32_t ins_u32(const unsigned char *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t ins_u64(const unsigned char *p) { return ((uint64_t)ins_u32(p) << 32) | ins_u32(p + 4); }

/* Key rendering: an SQL literal for one value, a JSON array for several. */
static char *ins_render_pk(const ins_val *v, int n) {
  sqlite3_str *s = sqlite3_str_new(0);
  int i, k;
  if (n > 1) sqlite3_str_appendchar(s, 1, '[');
  for (i = 0; i < n; i++) {
    if (i) sqlite3_str_appendchar(s, 1, ',');
    switch (v[i].type) {
      case SQLITE_INTEGER: sqlite3_str_appendf(s, "%lld", (long long)v[i].i); break;
      case SQLITE_FLOAT: sqlite3_str_appendf(s, "%!.17g", v[i].d); break;
      case SQLITE_TEXT:
        if (n == 1) {
          sqlite3_str_appendf(s, "%Q", (const char *)v[i].p);
        } else {
          sqlite3_str_appendchar(s, 1, '"');
          for (k = 0; k < v[i].n; k++) {
            unsigned char c = v[i].p[k];
            if (c == '"' || c == '\\') sqlite3_str_appendf(s, "\\%c", c);
            else if (c < 0x20) sqlite3_str_appendf(s, "\\u%04x", c);
            else sqlite3_str_appendchar(s, 1, (char)c);
          }
          sqlite3_str_appendchar(s, 1, '"');
        }
        break;
      case SQLITE_BLOB:
        sqlite3_str_appendall(s, n > 1 ? "\"x'" : "x'");
        for (k = 0; k < v[i].n; k++) sqlite3_str_appendf(s, "%02x", v[i].p[k]);
        sqlite3_str_appendall(s, n > 1 ? "'\"" : "'");
        break;
      default: sqlite3_str_appendall(s, n > 1 ? "null" : "NULL");
    }
  }
  if (n > 1) sqlite3_str_appendchar(s, 1, ']');
  return sqlite3_str_finish(s);
}

/* One row of _immu_columns. to_tx 0 = NULL (tx ids start at 1). */
typedef struct {
  sqlite3_int64 col_id, from_tx, to_tx, max_len;
  int type, nullable, pk_pos, dropped;
  char *name;
} ins_colrow;

/* A ledgered table as _immu_tables and _immu_columns describe it. */
typedef struct {
  sqlite3_int64 table_id, enabled_tx, disabled_tx; /* disabled_tx 0 = enabled */
  int versioned;
  char *name, *options;
  int pending;        /* backfill_after IS NOT NULL */
  unsigned char *cursor;
  int cursor_n;
  ins_colrow *rows;   /* ORDER BY col_id, from_tx */
  int nrows;
  col_def *cols;      /* current columns, col_id order (names borrowed from rows) */
  int ncols, npk;
  col_def *pk[8];     /* key columns in key order */
  int *types;         /* T_* by col_id, 0 = unknown; length max_col + 1 */
  sqlite3_int64 max_col;
} ins_table;

static void ins_table_free(ins_table *t) {
  int i;
  for (i = 0; i < t->nrows; i++) sqlite3_free(t->rows[i].name);
  sqlite3_free(t->rows);
  sqlite3_free(t->cols);
  sqlite3_free(t->types);
  sqlite3_free(t->name);
  sqlite3_free(t->options);
  sqlite3_free(t->cursor);
  memset(t, 0, sizeof *t);
}

/* Load the column rows of t->table_id and derive the current columns, the
   key columns and the type by id. Returns SQLITE_OK or an error code;
   inconsistencies are left for the audit to report (cols may then be
   incomplete: npk 0 or a missing key position). */
static int ins_table_load_columns(sqlite3 *db, ins_table *t) {
  sqlite3_stmt *st;
  int rc, i, cap = 0;
  rc = sqlite3_prepare_v2(db,
                          "SELECT col_id, from_tx, coalesce(to_tx, 0), coalesce(max_len, 0), type, nullable,"
                          " coalesce(pk_pos, -1), dropped, name FROM main._immu_columns WHERE table_id = ?1"
                          " ORDER BY col_id, from_tx",
                          -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  sqlite3_bind_int64(st, 1, t->table_id);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    ins_colrow *r;
    if (t->nrows == cap) {
      void *p;
      cap = cap ? 2 * cap : 16;
      p = sqlite3_realloc64(t->rows, (sqlite3_uint64)cap * sizeof *t->rows);
      if (!p) {
        rc = SQLITE_NOMEM;
        break;
      }
      t->rows = p;
    }
    r = &t->rows[t->nrows];
    memset(r, 0, sizeof *r);
    r->col_id = sqlite3_column_int64(st, 0);
    r->from_tx = sqlite3_column_int64(st, 1);
    r->to_tx = sqlite3_column_int64(st, 2);
    r->max_len = sqlite3_column_int64(st, 3);
    r->type = type_code((const char *)sqlite3_column_text(st, 4));
    r->nullable = sqlite3_column_int(st, 5);
    r->pk_pos = sqlite3_column_int(st, 6);
    r->dropped = sqlite3_column_int(st, 7);
    r->name = sqlite3_mprintf("%s", sqlite3_column_text(st, 8) ? (const char *)sqlite3_column_text(st, 8) : "");
    if (!r->name) {
      rc = SQLITE_NOMEM;
      break;
    }
    t->nrows++;
    if (r->col_id > t->max_col && r->col_id <= 32767) t->max_col = r->col_id;
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) return rc == SQLITE_ROW ? SQLITE_ERROR : rc;
  t->cols = sqlite3_malloc64((sqlite3_uint64)(t->nrows ? t->nrows : 1) * sizeof *t->cols);
  t->types = sqlite3_malloc64((sqlite3_uint64)(t->max_col + 1) * sizeof *t->types);
  if (!t->cols || !t->types) return SQLITE_NOMEM;
  memset(t->types, 0, (size_t)(t->max_col + 1) * sizeof *t->types);
  for (i = 0; i < t->nrows; i++) {
    ins_colrow *r = &t->rows[i];
    if (r->col_id >= 1 && r->col_id <= t->max_col && !t->types[r->col_id]) t->types[r->col_id] = r->type;
    if (r->to_tx == 0 && !r->dropped) {
      col_def *c = &t->cols[t->ncols++];
      memset(c, 0, sizeof *c);
      c->col_id = r->col_id;
      c->type = r->type;
      c->max_len = r->max_len;
      c->nullable = r->nullable;
      c->pk_pos = r->pk_pos;
      c->name = r->name;
      if (c->pk_pos >= 0 && c->pk_pos < 8 && !t->pk[c->pk_pos]) t->pk[c->pk_pos] = c;
    }
  }
  for (t->npk = 0; t->npk < 8 && t->pk[t->npk]; t->npk++) {
  }
  return SQLITE_OK;
}

/* The column row that applies to col_id at transaction tx (plan, historical
   decoding rule: from_tx <= tx < to_tx); otherwise the id's last row, which
   holds its last name (a dropped column). NULL if the id is unknown. */
static const ins_colrow *ins_colrow_at(const ins_table *t, sqlite3_int64 col_id, sqlite3_int64 tx) {
  const ins_colrow *last = 0;
  int i;
  for (i = 0; i < t->nrows; i++) {
    const ins_colrow *r = &t->rows[i];
    if (r->col_id != col_id) continue;
    if (r->from_tx <= tx && (r->to_tx == 0 || tx < r->to_tx)) return r;
    last = r;
  }
  return last;
}

/* R. key prefix of a table: 0x02 'R.' dbID(4) tableID(4) indexID(4)=0. */
static void ins_row_prefix(buf *b, sqlite3_int64 db_id, sqlite3_int64 table_id) {
  buf_u8(b, IMMU_SQL_PREFIX);
  buf_put(b, "R.", 2);
  buf_u32(b, (uint32_t)db_id);
  buf_u32(b, (uint32_t)table_id);
  buf_u32(b, 0);
}

/* Decode the key values of an R. key (15-byte prefix, then 0x80 + value per
   key column). Returns 1 and fills out[0..npk-1] (caller frees), 0 if the
   key does not decode exactly. */
static int ins_decode_key(const ins_table *t, const unsigned char *k, int n, ins_val *out) {
  int j, off = 15;
  for (j = 0; j < t->npk; j++) memset(&out[j], 0, sizeof out[j]);
  if (t->npk < 1 || n < 15) return 0;
  for (j = 0; j < t->npk; j++) {
    const col_def *c = t->pk[j];
    if (off >= n || k[off] != 0x80) goto bad;
    off++;
    if (c->type == T_INTEGER) {
      if (off + 8 > n) goto bad;
      out[j].type = SQLITE_INTEGER;
      out[j].i = (sqlite3_int64)(ins_u64(k + off) ^ ((uint64_t)1 << 63));
      off += 8;
    } else if (c->type == T_VARCHAR && c->max_len > 0) {
      int ml = (int)c->max_len;
      uint32_t len;
      if (off + ml + 4 > n) goto bad;
      len = ins_u32(k + off + ml);
      if (len > (uint32_t)ml) goto bad;
      if (iv_set_bytes(&out[j], SQLITE_TEXT, k + off, (int)len) != SQLITE_OK) goto bad;
      off += ml + 4;
    } else {
      goto bad;
    }
  }
  if (off == n) return 1;
bad:
  for (j = 0; j < t->npk; j++) iv_free(&out[j]);
  return 0;
}

/* Parsed row value: count(4) {colID(4) len(4) bytes}. */
typedef struct {
  uint32_t col_id, len;
  const unsigned char *p;
} ins_item;

/* Parse a row value into items (sqlite3_malloc, caller frees). Returns the
   item count, or -1 if the value is malformed, -2 out of memory. */
static int ins_parse_value(const unsigned char *v, int n, ins_item **items) {
  uint32_t cnt, i;
  size_t off = 4;
  *items = 0;
  if (n < 4) return -1;
  cnt = ins_u32(v);
  if (cnt > (uint32_t)n / 8) return -1;
  *items = sqlite3_malloc64((sqlite3_uint64)(cnt ? cnt : 1) * sizeof **items);
  if (!*items) return -2;
  for (i = 0; i < cnt; i++) {
    if (off + 8 > (size_t)n) goto bad;
    (*items)[i].col_id = ins_u32(v + off);
    (*items)[i].len = ins_u32(v + off + 4);
    off += 8;
    if ((*items)[i].len > (size_t)n - off) goto bad;
    (*items)[i].p = v + off;
    off += (*items)[i].len;
  }
  if (off != (size_t)n) goto bad;
  return (int)cnt;
bad:
  sqlite3_free(*items);
  *items = 0;
  return -1;
}

/* Decode one value item by column type. Returns 0 if the length does not
   fit the type. */
static int ins_decode_item(int type, const ins_item *it, ins_val *out) {
  memset(out, 0, sizeof *out);
  switch (type) {
    case T_INTEGER:
      if (it->len != 8) return 0;
      out->type = SQLITE_INTEGER;
      out->i = (sqlite3_int64)ins_u64(it->p);
      return 1;
    case T_FLOAT: {
      uint64_t bits;
      if (it->len != 8) return 0;
      bits = ins_u64(it->p);
      out->type = SQLITE_FLOAT;
      memcpy(&out->d, &bits, 8);
      return 1;
    }
    case T_VARCHAR: return iv_set_bytes(out, SQLITE_TEXT, it->p, (int)it->len) == SQLITE_OK;
    default: return iv_set_bytes(out, SQLITE_BLOB, it->p, (int)it->len) == SQLITE_OK;
  }
}

/* Read the main schema's sql_db_id. */
static sqlite3_int64 ins_meta_int(sqlite3 *db, const char *key, sqlite3_int64 dflt) {
  sqlite3_stmt *st;
  sqlite3_int64 v = dflt;
  if (sqlite3_prepare_v2(db, "SELECT value FROM main._immu_meta WHERE key = ?1", -1, &st, 0) != SQLITE_OK) return dflt;
  sqlite3_bind_text(st, 1, key, -1, SQLITE_STATIC);
  if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) == SQLITE_INTEGER) v = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return v;
}

static int ins_initialized(sqlite3 *db) {
  sqlite3_stmt *st;
  int r = 0;
  if (sqlite3_prepare_v2(db, "SELECT 1 FROM main.sqlite_schema WHERE type = 'table' AND name = '_immu_meta'", -1, &st,
                         0) != SQLITE_OK)
    return 0;
  r = sqlite3_step(st) == SQLITE_ROW;
  sqlite3_finalize(st);
  return r;
}

/* ---- immu_history --------------------------------------------------------- */

#define HIST_COL_TBL 6
#define HIST_NARGS 9 /* tbl, pk1..pk8 */

typedef struct {
  sqlite3_vtab base;
  sqlite3 *db;
} hist_vtab;

typedef struct {
  sqlite3_int64 tx, ts, col_id;
  int deleted;
  char *name; /* NULL for an id _immu_columns does not know */
  ins_val v;
} hist_row;

typedef struct {
  sqlite3_vtab_cursor base;
  hist_row *rows;
  int n, cap, pos;
  sqlite3_value *args[HIST_NARGS];
} hist_cursor;

static int hist_connect(sqlite3 *db, void *aux, int argc, const char *const *argv, sqlite3_vtab **pp, char **err) {
  hist_vtab *v;
  int rc;
  (void)aux;
  (void)argc;
  (void)argv;
  (void)err;
  rc = sqlite3_declare_vtab(db,
                            "CREATE TABLE x(tx_id INTEGER, ts INTEGER, deleted INTEGER, col_id INTEGER, col_name TEXT,"
                            " value ANY, tbl HIDDEN, pk1 HIDDEN, pk2 HIDDEN, pk3 HIDDEN, pk4 HIDDEN, pk5 HIDDEN,"
                            " pk6 HIDDEN, pk7 HIDDEN, pk8 HIDDEN)");
  if (rc != SQLITE_OK) return rc;
  v = sqlite3_malloc(sizeof *v);
  if (!v) return SQLITE_NOMEM;
  memset(v, 0, sizeof *v);
  v->db = db;
  *pp = &v->base;
  return SQLITE_OK;
}

static int ins_disconnect(sqlite3_vtab *p) {
  sqlite3_free(p);
  return SQLITE_OK;
}

/* Hidden argument columns first..first+nargs-1: every EQ constraint on them
   must be usable; they are passed in column order, idxNum is the mask. */
static int ins_best_index_args(sqlite3_index_info *info, int first, int nargs, double cost_with, double cost_without,
                               int required_mask) {
  int idx[16], i, mask = 0, argv_i = 1;
  for (i = 0; i < nargs; i++) idx[i] = -1;
  for (i = 0; i < info->nConstraint; i++) {
    const struct sqlite3_index_constraint *c = &info->aConstraint[i];
    int col = c->iColumn - first;
    if (col < 0 || col >= nargs || c->op != SQLITE_INDEX_CONSTRAINT_EQ) continue;
    if (!c->usable) return SQLITE_CONSTRAINT;
    idx[col] = i;
  }
  for (i = 0; i < nargs; i++)
    if (idx[i] >= 0) {
      info->aConstraintUsage[idx[i]].argvIndex = argv_i++;
      info->aConstraintUsage[idx[i]].omit = 1;
      mask |= 1 << i;
    }
  info->idxNum = mask;
  info->estimatedCost = (mask & required_mask) == required_mask ? cost_with : cost_without;
  return SQLITE_OK;
}

static int hist_best_index(sqlite3_vtab *p, sqlite3_index_info *info) {
  (void)p;
  return ins_best_index_args(info, HIST_COL_TBL, HIST_NARGS, 10, 1e12, 3);
}

static int hist_open(sqlite3_vtab *p, sqlite3_vtab_cursor **pc) {
  hist_cursor *c = sqlite3_malloc(sizeof *c);
  (void)p;
  if (!c) return SQLITE_NOMEM;
  memset(c, 0, sizeof *c);
  *pc = &c->base;
  return SQLITE_OK;
}

static void hist_reset(hist_cursor *c) {
  int i;
  for (i = 0; i < c->n; i++) {
    sqlite3_free(c->rows[i].name);
    iv_free(&c->rows[i].v);
  }
  sqlite3_free(c->rows);
  c->rows = 0;
  c->n = c->cap = c->pos = 0;
  for (i = 0; i < HIST_NARGS; i++) {
    sqlite3_value_free(c->args[i]);
    c->args[i] = 0;
  }
}

static int hist_close(sqlite3_vtab_cursor *pc) {
  hist_reset((hist_cursor *)pc);
  sqlite3_free(pc);
  return SQLITE_OK;
}

static hist_row *hist_push(hist_cursor *c) {
  if (c->n == c->cap) {
    int cap = c->cap ? 2 * c->cap : 32;
    void *p = sqlite3_realloc64(c->rows, (sqlite3_uint64)cap * sizeof *c->rows);
    if (!p) return 0;
    c->rows = p;
    c->cap = cap;
  }
  memset(&c->rows[c->n], 0, sizeof c->rows[c->n]);
  return &c->rows[c->n++];
}

static int hist_filter(sqlite3_vtab_cursor *pc, int idxNum, const char *idxStr, int argc, sqlite3_value **argv) {
  hist_cursor *c = (hist_cursor *)pc;
  hist_vtab *vt = (hist_vtab *)pc->pVtab;
  sqlite3 *db = vt->db;
  ins_table t;
  sqlite3_value *pkv[8], *json_vals[8];
  sqlite3_stmt *st = 0;
  ins_item *items = 0;
  buf key = {0, 0, 0, 0};
  char *err = 0;
  const char *e;
  const char *tname;
  int rc = SQLITE_OK, i, j, a = 0, npk_given = 0, njson = 0;
  sqlite3_int64 db_id;
  (void)idxStr;

  hist_reset(c);
  memset(&t, 0, sizeof t);
  memset(json_vals, 0, sizeof json_vals);
  for (i = 0; i < HIST_NARGS; i++)
    if (idxNum & (1 << i)) {
      if (a >= argc) break;
      c->args[i] = sqlite3_value_dup(argv[a++]);
      if (!c->args[i]) return SQLITE_NOMEM;
    }
  if (!c->args[0] || sqlite3_value_type(c->args[0]) != SQLITE_TEXT) {
    err = sqlite3_mprintf("immu: immu_history(table, pk...) needs a table name and the key values");
    goto fail;
  }
  for (i = 1; i < HIST_NARGS && c->args[i]; i++) npk_given++;
  for (; i < HIST_NARGS; i++)
    if (c->args[i]) {
      err = sqlite3_mprintf("immu: immu_history: key values must be consecutive arguments");
      goto fail;
    }
  if (!ins_initialized(db)) {
    err = sqlite3_mprintf("immu: not initialized");
    goto fail;
  }
  tname = (const char *)sqlite3_value_text(c->args[0]);
  rc = sqlite3_prepare_v2(db,
                          "SELECT table_id, disabled_tx IS NOT NULL FROM main._immu_tables WHERE name = lower(?1)"
                          " ORDER BY disabled_tx IS NULL DESC, table_id DESC LIMIT 1",
                          -1, &st, 0);
  if (rc != SQLITE_OK) goto sqlerr;
  sqlite3_bind_text(st, 1, tname, -1, SQLITE_STATIC);
  if (sqlite3_step(st) == SQLITE_ROW) {
    t.table_id = sqlite3_column_int64(st, 0);
    t.disabled_tx = sqlite3_column_int(st, 1);
  }
  sqlite3_finalize(st);
  st = 0;
  if (!t.table_id || t.disabled_tx) {
    err = sqlite3_mprintf(t.table_id ? "immu: immu_history: %s is disabled" : "immu: immu_history: %s is not ledgered",
                          tname);
    goto fail;
  }
  rc = ins_table_load_columns(db, &t);
  if (rc != SQLITE_OK) goto sqlerr;
  if (t.npk < 1) {
    err = sqlite3_mprintf("immu: immu_history: %s has no key columns in _immu_columns (see immu_audit)", tname);
    goto fail;
  }
  /* Key values: SQL arguments in key order, or one JSON array. */
  if (npk_given == 1 && t.npk > 1 && sqlite3_value_type(c->args[1]) == SQLITE_TEXT) {
    rc = sqlite3_prepare_v2(db, "SELECT value FROM json_each(?1) WHERE json_type(?1) = 'array'", -1, &st, 0);
    if (rc != SQLITE_OK) goto sqlerr;
    sqlite3_bind_value(st, 1, c->args[1]);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW && njson < 8)
      if (!(json_vals[njson++] = sqlite3_value_dup(sqlite3_column_value(st, 0)))) {
        rc = SQLITE_NOMEM;
        break;
      }
    sqlite3_finalize(st);
    st = 0;
    if (rc == SQLITE_NOMEM) goto sqlerr;
    if (rc != SQLITE_DONE) njson = 0; /* an error, or more values than a key can have */
    rc = SQLITE_OK;
    for (i = 0; i < njson; i++) pkv[i] = json_vals[i];
    npk_given = njson;
  } else {
    for (i = 0; i < npk_given; i++) pkv[i] = c->args[1 + i];
  }
  if (npk_given != t.npk) {
    err = sqlite3_mprintf("immu: immu_history: %s has %d key column%s; pass %s in key order", tname, t.npk,
                          t.npk > 1 ? "s" : "", t.npk > 1 ? "one value per key column" : "the key value");
    goto fail;
  }
  db_id = ins_meta_int(db, "sql_db_id", 1);
  ins_row_prefix(&key, db_id, t.table_id);
  for (j = 0; j < t.npk; j++) {
    e = check_value(t.pk[j], pkv[j]);
    if (!e) e = put_key_value(&key, t.pk[j], pkv[j]);
    if (e) {
      err = sqlite3_mprintf("immu: immu_history: %s.%s: %s", tname, t.pk[j]->name, e);
      goto fail;
    }
  }
  if (key.oom) {
    rc = SQLITE_NOMEM;
    goto sqlerr;
  }
  rc = sqlite3_prepare_v2(db,
                          "SELECT e.tx_id, t.ts, e.md, e.value FROM main._immu_entries e"
                          " JOIN main._immu_tx t ON t.tx_id = e.tx_id WHERE e.key = ?1 ORDER BY e.tx_id",
                          -1, &st, 0);
  if (rc != SQLITE_OK) goto sqlerr;
  sqlite3_bind_blob(st, 1, key.p, (int)key.n, SQLITE_STATIC);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    sqlite3_int64 tx = sqlite3_column_int64(st, 0), ts = sqlite3_column_int64(st, 1);
    int deleted = sqlite3_column_bytes(st, 2) == 1 && ((const unsigned char *)sqlite3_column_blob(st, 2))[0] == 0;
    int n = ins_parse_value(sqlite3_column_blob(st, 3), sqlite3_column_bytes(st, 3), &items), first = c->n;
    if (n == -2) {
      rc = SQLITE_NOMEM;
      break;
    }
    if (n < 0) {
      err = sqlite3_mprintf("immu: immu_history: the entry of tx %lld has a malformed value (see immu_audit)",
                            (long long)tx);
      goto fail;
    }
    for (i = 0; i < n; i++) {
      const ins_colrow *cr = ins_colrow_at(&t, items[i].col_id, tx);
      hist_row *r = hist_push(c);
      if (!r) {
        rc = SQLITE_NOMEM;
        break;
      }
      r->tx = tx;
      r->ts = ts;
      r->deleted = deleted;
      r->col_id = items[i].col_id;
      if (cr && !(r->name = sqlite3_mprintf("%s", cr->name))) {
        rc = SQLITE_NOMEM;
        break;
      }
      if (!ins_decode_item(cr ? cr->type : T_BLOB, &items[i], &r->v)) {
        err = sqlite3_mprintf("immu: immu_history: the entry of tx %lld has a malformed value for column id %lld"
                              " (see immu_audit)", (long long)tx, (long long)items[i].col_id);
        goto fail;
      }
    }
    sqlite3_free(items);
    items = 0;
    if (rc == SQLITE_NOMEM) break;
    /* Within a version, by col_id (insertion sort; values are written in
       col_id order, so this is normally a no-op). */
    for (i = first + 1; i < c->n; i++) {
      hist_row tmp = c->rows[i];
      for (j = i; j > first && c->rows[j - 1].col_id > tmp.col_id; j--) c->rows[j] = c->rows[j - 1];
      c->rows[j] = tmp;
    }
  }
  if (rc != SQLITE_DONE) goto sqlerr;
  rc = SQLITE_OK;
  goto out;

sqlerr:
  if (rc == SQLITE_OK || rc == SQLITE_ROW || rc == SQLITE_DONE) rc = SQLITE_ERROR;
  if (rc != SQLITE_NOMEM) err = sqlite3_mprintf("immu: immu_history: %s", sqlite3_errmsg(db));
  goto out;
fail:
  rc = SQLITE_ERROR;
out:
  if (err) {
    sqlite3_free(vt->base.zErrMsg);
    vt->base.zErrMsg = err;
  }
  if (rc != SQLITE_OK) hist_reset(c);
  sqlite3_finalize(st);
  sqlite3_free(items);
  for (i = 0; i < 8; i++) sqlite3_value_free(json_vals[i]);
  buf_free(&key);
  ins_table_free(&t);
  return rc;
}

static int hist_next(sqlite3_vtab_cursor *pc) {
  ((hist_cursor *)pc)->pos++;
  return SQLITE_OK;
}

static int hist_eof(sqlite3_vtab_cursor *pc) {
  hist_cursor *c = (hist_cursor *)pc;
  return c->pos >= c->n;
}

static int hist_column(sqlite3_vtab_cursor *pc, sqlite3_context *ctx, int i) {
  hist_cursor *c = (hist_cursor *)pc;
  const hist_row *r = &c->rows[c->pos];
  switch (i) {
    case 0: sqlite3_result_int64(ctx, r->tx); break;
    case 1: sqlite3_result_int64(ctx, r->ts); break;
    case 2: sqlite3_result_int(ctx, r->deleted); break;
    case 3: sqlite3_result_int64(ctx, r->col_id); break;
    case 4:
      if (r->name) sqlite3_result_text(ctx, r->name, -1, SQLITE_TRANSIENT);
      else sqlite3_result_null(ctx);
      break;
    case 5: iv_result(ctx, &r->v); break;
    default:
      if (i - HIST_COL_TBL < HIST_NARGS && c->args[i - HIST_COL_TBL]) sqlite3_result_value(ctx, c->args[i - HIST_COL_TBL]);
      else sqlite3_result_null(ctx);
  }
  return SQLITE_OK;
}

static int ins_cursor_rowid(sqlite3_vtab_cursor *pc, sqlite3_int64 *r) {
  (void)pc; /* rows have no identity */
  *r = 0;
  return SQLITE_OK;
}

static sqlite3_module hist_module = {
    .xConnect = hist_connect,
    .xBestIndex = hist_best_index,
    .xDisconnect = ins_disconnect,
    .xDestroy = ins_disconnect,
    .xOpen = hist_open,
    .xClose = hist_close,
    .xFilter = hist_filter,
    .xNext = hist_next,
    .xEof = hist_eof,
    .xColumn = hist_column,
    .xRowid = ins_cursor_rowid,
    /* xCreate 0: eponymous-only. Members not named stay 0; designated
       initializers also compile against older sqlite3.h (3.37 has fewer
       sqlite3_module members). */
};

/* ---- immu_audit ------------------------------------------------------------ */

#define AUD_COL_TBL 5
#define AUD_TREE_CAP 50 /* tree findings reported individually before a summary */

typedef struct {
  const char *check; /* static */
  char *table, *pk, *detail;
  sqlite3_int64 tx;  /* 0 = NULL */
} aud_finding;

typedef struct {
  sqlite3 *db;
  immu_conn *cs; /* the extension's connection state (statement cache) */
  aud_finding *f;
  int nf, capf, oom;
  sqlite3_int64 filter_id; /* 0 = all tables */
  sqlite3_int64 db_id, max_key, max_value, max_entries;
  char *db_name;
  int pinned;
  uint8_t pub[IMMU_P256_PUBKEY_SIZE];
  ins_table *tables;
  int ntables;
  /* chain results */
  sqlite3_int64 *ids;
  uint8_t (*ref)[IMMU_HASH_SIZE]; /* Alh per transaction: stored, or recomputed if not finalized */
  unsigned char *final;           /* stored alh present */
  sqlite3_int64 ntx, captx;
  sqlite3 *mem; /* private in-memory database: expected schema and trigger texts */
} audit;

static void aud_add(audit *a, const char *check, const char *table, char *pk, sqlite3_int64 tx, const char *fmt, ...) {
  va_list ap;
  aud_finding *f;
  if (a->nf == a->capf) {
    int cap = a->capf ? 2 * a->capf : 16;
    void *p = sqlite3_realloc64(a->f, (sqlite3_uint64)cap * sizeof *a->f);
    if (!p) {
      a->oom = 1;
      sqlite3_free(pk);
      return;
    }
    a->f = p;
    a->capf = cap;
  }
  f = &a->f[a->nf++];
  f->check = check;
  f->table = table ? sqlite3_mprintf("%s", table) : 0;
  f->pk = pk;
  f->tx = tx;
  va_start(ap, fmt);
  f->detail = sqlite3_vmprintf(fmt, ap);
  va_end(ap);
  if ((table && !f->table) || !f->detail) a->oom = 1;
}

static ins_table *aud_table(audit *a, sqlite3_int64 table_id) {
  int lo = 0, hi = a->ntables - 1;
  while (lo <= hi) {
    int mid = (lo + hi) / 2;
    if (a->tables[mid].table_id == table_id) return &a->tables[mid];
    if (a->tables[mid].table_id < table_id) lo = mid + 1;
    else hi = mid - 1;
  }
  return 0;
}

static char *aud_pk_of_key(const ins_table *t, const unsigned char *k, int n) {
  ins_val v[8];
  char *s;
  int j;
  if (!t || !ins_decode_key(t, k, n, v)) return 0;
  s = ins_render_pk(v, t->npk);
  for (j = 0; j < t->npk; j++) iv_free(&v[j]);
  return s;
}

static int aud_step_err(int rc) { return rc == SQLITE_DONE || rc == SQLITE_ROW || rc == SQLITE_OK ? SQLITE_ERROR : rc; }

/* meta */
static int aud_meta(audit *a) {
  sqlite3_stmt *st;
  static const char *const need[] = {"format_version", "db_name",       "sql_db_id", "max_entries",
                                     "max_key_len",    "max_value_len", "frozen",    "catalog_version"};
  int seen[8] = {0}, rc, i;
  rc = sqlite3_prepare_v2(a->db, "SELECT key, value FROM main._immu_meta ORDER BY key", -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    const char *k = (const char *)sqlite3_column_text(st, 0);
    int ty = sqlite3_column_type(st, 1);
    sqlite3_int64 v = sqlite3_column_int64(st, 1);
    if (!k) continue;
    for (i = 0; i < 8; i++)
      if (!strcmp(k, need[i])) seen[i] = 1;
    if (!strcmp(k, "format_version") && (ty != SQLITE_INTEGER || v != IMMU_FORMAT_VERSION))
      aud_add(a, "meta", 0, 0, 0, "format_version is not %d", IMMU_FORMAT_VERSION);
    else if (!strcmp(k, "db_name")) {
      if (ty != SQLITE_TEXT || sqlite3_column_bytes(st, 1) == 0) aud_add(a, "meta", 0, 0, 0, "db_name is not a non-empty text");
      else if (!(a->db_name = sqlite3_mprintf("%s", sqlite3_column_text(st, 1)))) a->oom = 1;
    } else if (!strcmp(k, "sql_db_id") && (ty != SQLITE_INTEGER || v < 1 || v > 0xffffffffLL))
      aud_add(a, "meta", 0, 0, 0, "sql_db_id is not an integer in 1..2^32-1");
    else if ((!strcmp(k, "max_entries") || !strcmp(k, "max_key_len") || !strcmp(k, "max_value_len")) &&
             (ty != SQLITE_INTEGER || v < 1))
      aud_add(a, "meta", 0, 0, 0, "%s is not a positive integer", k);
    else if (!strcmp(k, "frozen") && (ty != SQLITE_INTEGER || (v != 0 && v != 1)))
      aud_add(a, "meta", 0, 0, 0, "frozen is not 0 or 1");
    else if (!strcmp(k, "catalog_version") && ty != SQLITE_INTEGER)
      aud_add(a, "meta", 0, 0, 0, "catalog_version is not an integer");
    else if (!strcmp(k, "signer_public_key")) {
      const unsigned char *p = sqlite3_column_blob(st, 1);
      if (ty != SQLITE_BLOB || sqlite3_column_bytes(st, 1) != IMMU_P256_PUBKEY_SIZE || p[0] != 0x04)
        aud_add(a, "meta", 0, 0, 0, "signer_public_key is not a 65-byte uncompressed P-256 point");
      else {
        memcpy(a->pub, p, IMMU_P256_PUBKEY_SIZE);
        a->pinned = 1;
      }
    }
  }
  sqlite3_finalize(st);
  if (rc != SQLITE_DONE) return aud_step_err(rc);
  for (i = 0; i < 8; i++)
    if (!seen[i]) aud_add(a, "meta", 0, 0, 0, "%s is missing", need[i]);
  a->db_id = ins_meta_int(a->db, "sql_db_id", 1);
  a->max_key = ins_meta_int(a->db, "max_key_len", IMMU_DEFAULT_MAX_KEY_LEN);
  a->max_value = ins_meta_int(a->db, "max_value_len", IMMU_DEFAULT_MAX_VALUE_LEN);
  a->max_entries = ins_meta_int(a->db, "max_entries", IMMU_DEFAULT_MAX_ENTRIES);
  return SQLITE_OK;
}

/* shadow: compare main's _immu_* objects on shadow tables with a fresh
   immu_init schema in the private database. */
static int aud_shadow(audit *a) {
  sqlite3_stmt *exp = 0, *act = 0;
  int rc, i;
  for (i = 0; SCHEMA_SQL[i]; i++)
    if ((rc = sqlite3_exec(a->mem, SCHEMA_SQL[i], 0, 0, 0)) != SQLITE_OK) return rc;
  /* A file on which immu_group_commit('on') was called has the wider
     _immu_meta_bu (plan-change 52); any other file has the original one. */
  if (ins_meta_int(a->db, "deferred_flush", -1) >= 0 &&
      (rc = sqlite3_exec(a->mem, "DROP TRIGGER main._immu_meta_bu;" META_BU_GC_SQL, 0, 0, 0)) != SQLITE_OK)
    return rc;
  rc = sqlite3_prepare_v2(a->mem,
                          "SELECT type, name, sql, tbl_name FROM main.sqlite_schema WHERE lower(substr(tbl_name, 1, 6)) = '_immu_'"
                          " AND sql IS NOT NULL ORDER BY name",
                          -1, &exp, 0);
  if (rc == SQLITE_OK)
    rc = sqlite3_prepare_v2(a->db, "SELECT sql FROM main.sqlite_schema WHERE name = ?1 AND type = ?2", -1, &act, 0);
  while (rc == SQLITE_OK && (rc = sqlite3_step(exp)) == SQLITE_ROW) {
    const char *ty = (const char *)sqlite3_column_text(exp, 0), *nm = (const char *)sqlite3_column_text(exp, 1),
               *sql = (const char *)sqlite3_column_text(exp, 2), *tb = (const char *)sqlite3_column_text(exp, 3);
    sqlite3_bind_text(act, 1, nm, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(act, 2, ty, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(act);
    if (rc == SQLITE_DONE) aud_add(a, "shadow", tb, 0, 0, "%s %s is missing", ty, nm);
    else if (rc == SQLITE_ROW && (!sqlite3_column_text(act, 0) || strcmp((const char *)sqlite3_column_text(act, 0), sql)))
      aud_add(a, "shadow", tb, 0, 0, "%s %s differs from the definition immu_init creates", ty, nm);
    else if (rc != SQLITE_ROW) break;
    sqlite3_reset(act);
    rc = SQLITE_OK;
  }
  if (rc == SQLITE_DONE) rc = SQLITE_OK;
  sqlite3_finalize(exp);
  sqlite3_finalize(act);
  exp = act = 0;
  if (rc != SQLITE_OK) return rc;
  /* Extra objects on the shadow tables. */
  rc = sqlite3_prepare_v2(a->db,
                          "SELECT type, name, tbl_name FROM main.sqlite_schema WHERE lower(substr(tbl_name, 1, 6)) = '_immu_'"
                          " AND sql IS NOT NULL ORDER BY name",
                          -1, &act, 0);
  if (rc == SQLITE_OK) rc = sqlite3_prepare_v2(a->mem, "SELECT 1 FROM main.sqlite_schema WHERE name = ?1 AND type = ?2", -1, &exp, 0);
  while (rc == SQLITE_OK && (rc = sqlite3_step(act)) == SQLITE_ROW) {
    const char *ty = (const char *)sqlite3_column_text(act, 0), *nm = (const char *)sqlite3_column_text(act, 1);
    sqlite3_bind_text(exp, 1, nm, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(exp, 2, ty, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(exp);
    if (rc == SQLITE_DONE)
      aud_add(a, "shadow", (const char *)sqlite3_column_text(act, 2), 0, 0, "unexpected %s %s on a shadow table", ty, nm);
    else if (rc != SQLITE_ROW) break;
    sqlite3_reset(exp);
    rc = SQLITE_OK;
  }
  if (rc == SQLITE_DONE) rc = SQLITE_OK;
  sqlite3_finalize(exp);
  sqlite3_finalize(act);
  return rc;
}

static int aud_push_tx(audit *a, sqlite3_int64 id, const uint8_t ref[IMMU_HASH_SIZE], int final) {
  if (a->ntx == a->captx) {
    sqlite3_int64 cap = a->captx ? 2 * a->captx : 64;
    void *p1 = sqlite3_realloc64(a->ids, (sqlite3_uint64)cap * sizeof *a->ids);
    if (p1) a->ids = p1;
    {
      void *p2 = sqlite3_realloc64(a->ref, (sqlite3_uint64)cap * IMMU_HASH_SIZE);
      if (p2) a->ref = p2;
      {
        void *p3 = sqlite3_realloc64(a->final, (sqlite3_uint64)cap);
        if (p3) a->final = p3;
        if (!p1 || !p2 || !p3) return SQLITE_NOMEM;
      }
    }
    a->captx = cap;
  }
  a->ids[a->ntx] = id;
  memcpy(a->ref[a->ntx], ref, IMMU_HASH_SIZE);
  a->final[a->ntx] = (unsigned char)final;
  a->ntx++;
  return SQLITE_OK;
}

/* Entry-level checks of one entry (entry, hvalue). */
static void aud_entry(audit *a, sqlite3_int64 tx, const unsigned char *k, int kn, const unsigned char *md, int mdn,
                      const unsigned char *v, int vn, const unsigned char *hv, int hvn, int tid_type, sqlite3_int64 tid) {
  uint8_t h[IMMU_HASH_SIZE];
  ins_table *t = 0;
  int is_row = kn >= 3 && k[0] == IMMU_SQL_PREFIX && k[1] == 'R' && k[2] == '.';
  int is_ctl = kn >= 5 && k[0] == IMMU_SQL_PREFIX && !memcmp(k + 1, "CTL.", 4);
  char *pk = 0;
  if (is_row && kn >= 15) {
    t = aud_table(a, (sqlite3_int64)ins_u32(k + 7));
    pk = aud_pk_of_key(t, k, kn);
  }
#define TNAME (t ? t->name : 0)
  immu_sha256(v ? (const void *)v : (const void *)"", (size_t)vn, h);
  if (hvn != IMMU_HASH_SIZE || memcmp(h, hv, IMMU_HASH_SIZE))
    aud_add(a, "hvalue", TNAME, pk ? sqlite3_mprintf("%s", pk) : 0, tx, "sha256(value) differs from the stored hvalue");
  if (kn > a->max_key) aud_add(a, "entry", TNAME, pk ? sqlite3_mprintf("%s", pk) : 0, tx, "key is %d bytes, over the limit of %lld", kn, (long long)a->max_key);
  if (vn > a->max_value)
    aud_add(a, "entry", TNAME, pk ? sqlite3_mprintf("%s", pk) : 0, tx, "value is %d bytes, over the limit of %lld", vn, (long long)a->max_value);
  if (mdn != 0 && !(mdn == 1 && md[0] == 0x00))
    aud_add(a, "entry", TNAME, pk ? sqlite3_mprintf("%s", pk) : 0, tx, "metadata is neither empty nor the deleted attribute");
  if (is_row) {
    if (kn < 15) aud_add(a, "entry", 0, 0, tx, "row key shorter than its prefix");
    else {
      sqlite3_int64 kdb = ins_u32(k + 3), kt = ins_u32(k + 7);
      if (kdb != a->db_id) aud_add(a, "entry", TNAME, pk ? sqlite3_mprintf("%s", pk) : 0, tx, "row key has database id %lld, not %lld", (long long)kdb, (long long)a->db_id);
      if (ins_u32(k + 11) != 0) aud_add(a, "entry", TNAME, pk ? sqlite3_mprintf("%s", pk) : 0, tx, "row key has an index id other than 0");
      if (!t) aud_add(a, "entry", 0, 0, tx, "row entry for unknown table id %lld", (long long)kt);
      if (tid_type != SQLITE_INTEGER || tid != kt)
        aud_add(a, "entry", TNAME, pk ? sqlite3_mprintf("%s", pk) : 0, tx, "table_id helper differs from the table id %lld in the key", (long long)kt);
      if (t) {
        ins_item *items = 0;
        int n = ins_parse_value(v, vn, &items), i;
        if (n == -2) a->oom = 1;
        else if (n < 0) aud_add(a, "entry", TNAME, pk ? sqlite3_mprintf("%s", pk) : 0, tx, "row value does not decode");
        for (i = 0; i < n; i++) {
          uint32_t id = items[i].col_id;
          int ty = id >= 1 && id <= t->max_col ? t->types[id] : 0;
          if (!ty) {
            aud_add(a, "entry", TNAME, pk ? sqlite3_mprintf("%s", pk) : 0, tx, "row value holds unknown column id %u", (unsigned)id);
            break;
          }
          if ((ty == T_INTEGER || ty == T_FLOAT) && items[i].len != 8) {
            aud_add(a, "entry", TNAME, pk ? sqlite3_mprintf("%s", pk) : 0, tx, "row value: column id %u has length %u, not 8", (unsigned)id, (unsigned)items[i].len);
            break;
          }
          if (i && items[i - 1].col_id >= id) {
            aud_add(a, "entry", TNAME, pk ? sqlite3_mprintf("%s", pk) : 0, tx, "row value: column ids not ascending");
            break;
          }
        }
        sqlite3_free(items);
      }
    }
  } else if (is_ctl) {
    if (tid_type != SQLITE_NULL) aud_add(a, "entry", 0, 0, tx, "catalog entry with a table_id helper");
  } else {
    aud_add(a, "entry", 0, 0, tx, "key has an unknown prefix");
  }
#undef TNAME
  sqlite3_free(pk);
}

/* chain, hvalue, entry, idx, eh, alh: one pass over _immu_tx and one over
   _immu_entries, both in primary-key order. */
static int aud_chain(audit *a) {
  sqlite3_stmt *tx = 0, *en = 0;
  uint8_t(*dig)[IMMU_HASH_SIZE] = 0, (*scr)[IMMU_HASH_SIZE] = 0;
  sqlite3_int64 dcap = 0, expect = 1, blroot_bad = 0, unfinal = 0;
  uint8_t prev_ref[IMMU_HASH_SIZE];
  immu_tree_acc *acc = sqlite3_malloc(sizeof *acc);
  int rc, erc = SQLITE_DONE, have_cur = 0;
  sqlite3_int64 idx_from = ins_meta_int(a->db, "index_from_tx", 0);
  uint8_t md[IMMU_INDEX_MD_LEN], cur_root[IMMU_HASH_SIZE];
  if (!acc) return SQLITE_NOMEM;
  have_cur = idx_from > 0 && index_root(a->cs, cur_root) == SQLITE_OK;
  immu_tree_acc_init(acc);
  immu_genesis_prev_alh(prev_ref);
  rc = sqlite3_prepare_v2(a->db,
                          "SELECT tx_id, ts, n_entries, bl_tx_id, bl_root, prev_alh, eh, alh, index_root FROM main._immu_tx"
                          " ORDER BY tx_id",
                          -1, &tx, 0);
  if (rc == SQLITE_OK)
    rc = sqlite3_prepare_v2(a->db,
                            "SELECT tx_id, key, idx, md, value, hvalue, table_id FROM main._immu_entries"
                            " ORDER BY tx_id, key",
                            -1, &en, 0);
  if (rc != SQLITE_OK) goto out;
  erc = sqlite3_step(en);
  while ((rc = sqlite3_step(tx)) == SQLITE_ROW) {
    sqlite3_int64 id = sqlite3_column_int64(tx, 0), n_stored = sqlite3_column_int64(tx, 2), n = 0;
    int finalized = sqlite3_column_type(tx, 7) != SQLITE_NULL, idx_bad = 0;
    immu_tx_header h;
    uint8_t eh_c[IMMU_HASH_SIZE], alh_c[IMMU_HASH_SIZE], ref[IMMU_HASH_SIZE], root[IMMU_HASH_SIZE];
    if (id != expect) aud_add(a, "chain", 0, 0, id, "transaction ids are not dense: expected %lld", (long long)expect);
    expect = id + 1;
    if (unfinal) aud_add(a, "chain", 0, 0, unfinal, "transaction is not finalized but is not the last one");
    unfinal = finalized ? 0 : id;
    while (erc == SQLITE_ROW && sqlite3_column_int64(en, 0) < id) {
      aud_add(a, "chain", 0, 0, sqlite3_column_int64(en, 0), "entry belongs to a transaction that has no _immu_tx row");
      erc = sqlite3_step(en);
    }
    while (erc == SQLITE_ROW && sqlite3_column_int64(en, 0) == id) {
      const unsigned char *k = sqlite3_column_blob(en, 1), *md = sqlite3_column_blob(en, 3),
                          *v = sqlite3_column_blob(en, 4), *hv = sqlite3_column_blob(en, 5);
      int kn = sqlite3_column_bytes(en, 1), mdn = sqlite3_column_bytes(en, 3), vn = sqlite3_column_bytes(en, 4),
          hvn = sqlite3_column_bytes(en, 5);
      aud_entry(a, id, k, kn, md, mdn, v, vn, hv, hvn, sqlite3_column_type(en, 6), sqlite3_column_int64(en, 6));
      if (finalized && !idx_bad && sqlite3_column_int64(en, 2) != n) {
        aud_add(a, "idx", 0, 0, id, "idx %lld at key-order position %lld", (long long)sqlite3_column_int64(en, 2),
                (long long)n);
        idx_bad = 1;
      }
      if (n == dcap) {
        sqlite3_int64 cap = dcap ? 2 * dcap : 64;
        void *p = sqlite3_realloc64(dig, (sqlite3_uint64)cap * IMMU_HASH_SIZE), *q;
        if (p) dig = p;
        q = sqlite3_realloc64(scr, (sqlite3_uint64)cap * IMMU_HASH_SIZE);
        if (q) scr = q;
        if (!p || !q) {
          rc = SQLITE_NOMEM;
          goto out;
        }
        dcap = cap;
      }
      if (hvn != IMMU_HASH_SIZE || !immu_entry_digest(md, (size_t)mdn, k, (size_t)kn, hv, dig[n]))
        memset(dig[n], 0, IMMU_HASH_SIZE); /* reported by hvalue or entry */
      n++;
      erc = sqlite3_step(en);
    }
    if (erc != SQLITE_ROW && erc != SQLITE_DONE) {
      rc = erc;
      goto out;
    }
    if (n_stored != n) aud_add(a, "chain", 0, 0, id, "n_entries is %lld, the transaction has %lld entries", (long long)n_stored, (long long)n);
    if (n > a->max_entries) aud_add(a, "chain", 0, 0, id, "%lld entries, over the limit of %lld", (long long)n, (long long)a->max_entries);
    if (n == 0) {
      aud_add(a, "chain", 0, 0, id, "transaction has no entries");
      memset(eh_c, 0, sizeof eh_c);
    } else {
      immu_tree_root((const uint8_t(*)[IMMU_HASH_SIZE])dig, (size_t)n, scr, eh_c);
    }
    memset(&h, 0, sizeof h);
    h.id = (uint64_t)id;
    h.ts = sqlite3_column_int64(tx, 1);
    h.version = 1;
    h.nentries = (uint32_t)n_stored;
    h.bl_tx_id = (uint64_t)sqlite3_column_int64(tx, 3);
    if (sqlite3_column_bytes(tx, 4) == IMMU_HASH_SIZE) memcpy(h.bl_root, sqlite3_column_blob(tx, 4), IMMU_HASH_SIZE);
    else aud_add(a, "chain", 0, 0, id, "bl_root is not 32 bytes");
    if (sqlite3_column_bytes(tx, 5) == IMMU_HASH_SIZE) memcpy(h.prev_alh, sqlite3_column_blob(tx, 5), IMMU_HASH_SIZE);
    else aud_add(a, "chain", 0, 0, id, "prev_alh is not 32 bytes");
    memcpy(h.eh, eh_c, IMMU_HASH_SIZE);
    /* Header metadata: the stored index root, or for the unfinalized last
       transaction with the index on, the current tree root (as tx_compute). */
    if (sqlite3_column_bytes(tx, 8) == IMMU_HASH_SIZE) {
      immu_index_md(sqlite3_column_blob(tx, 8), md);
      h.md = md;
      h.md_len = IMMU_INDEX_MD_LEN;
    } else if (!finalized && have_cur && id >= idx_from) {
      immu_index_md(cur_root, md);
      h.md = md;
      h.md_len = IMMU_INDEX_MD_LEN;
    }
    if (sqlite3_column_type(tx, 6) != SQLITE_NULL) {
      if (sqlite3_column_bytes(tx, 6) != IMMU_HASH_SIZE || memcmp(sqlite3_column_blob(tx, 6), eh_c, IMMU_HASH_SIZE))
        aud_add(a, "eh", 0, 0, id, "stored Eh differs from the root over the entries");
      if (sqlite3_column_bytes(tx, 6) == IMMU_HASH_SIZE) memcpy(h.eh, sqlite3_column_blob(tx, 6), IMMU_HASH_SIZE);
    } else if (finalized) {
      aud_add(a, "eh", 0, 0, id, "Alh is stored but Eh is NULL");
    }
    if (n_stored < 0 || n_stored > 0xffffffffLL || !immu_tx_alh(&h, alh_c)) memset(alh_c, 0, sizeof alh_c);
    if (finalized) {
      if (sqlite3_column_bytes(tx, 7) != IMMU_HASH_SIZE || memcmp(sqlite3_column_blob(tx, 7), alh_c, IMMU_HASH_SIZE))
        aud_add(a, "alh", 0, 0, id, "stored Alh differs from the Alh of the stored header");
      if (sqlite3_column_bytes(tx, 7) == IMMU_HASH_SIZE) memcpy(ref, sqlite3_column_blob(tx, 7), IMMU_HASH_SIZE);
      else memcpy(ref, alh_c, IMMU_HASH_SIZE);
    } else {
      memcpy(ref, alh_c, IMMU_HASH_SIZE);
    }
    if (memcmp(h.prev_alh, prev_ref, IMMU_HASH_SIZE))
      aud_add(a, "chain", 0, 0, id, id == 1 ? "prev_alh is not the genesis value sha256(\"\")"
                                            : "prev_alh differs from the Alh of the previous transaction");
    if (h.bl_tx_id != (uint64_t)id - 1) aud_add(a, "chain", 0, 0, id, "bl_tx_id is %lld, not tx_id - 1", (long long)h.bl_tx_id);
    immu_tree_acc_root(acc, root);
    if (memcmp(root, h.bl_root, IMMU_HASH_SIZE)) {
      if (!blroot_bad) aud_add(a, "chain", 0, 0, id, "bl_root differs from the tree root over the previous Alh values");
      blroot_bad++;
    }
    immu_tree_acc_append(acc, ref);
    memcpy(prev_ref, ref, IMMU_HASH_SIZE);
    if ((rc = aud_push_tx(a, id, ref, finalized)) != SQLITE_OK) goto out;
  }
  if (rc != SQLITE_DONE) goto out;
  rc = SQLITE_OK;
  while (erc == SQLITE_ROW) {
    aud_add(a, "chain", 0, 0, sqlite3_column_int64(en, 0), "entry belongs to a transaction that has no _immu_tx row");
    erc = sqlite3_step(en);
  }
  if (erc != SQLITE_DONE) rc = erc;
  if (blroot_bad > 1)
    aud_add(a, "chain", 0, 0, 0, "bl_root also differs in %lld later transactions", (long long)(blroot_bad - 1));
out:
  sqlite3_finalize(tx);
  sqlite3_finalize(en);
  sqlite3_free(dig);
  sqlite3_free(scr);
  sqlite3_free(acc);
  return rc;
}

/* tree: every node recomputed, level by level, against _immu_nodes in
   (level, idx) order. Leaves are the Alh of the finalized transactions. */
static int aud_tree(audit *a) {
  sqlite3_stmt *st = 0;
  uint8_t(*cur)[IMMU_HASH_SIZE] = 0;
  sqlite3_int64 count = 0, i, nrep = 0, nmore = 0;
  int rc, level = 0, have;
#define TREE_ADD(...)                                    \
  do {                                                   \
    if (nrep < AUD_TREE_CAP) {                           \
      aud_add(a, "tree", 0, 0, 0, __VA_ARGS__);          \
      nrep++;                                            \
    } else                                               \
      nmore++;                                           \
  } while (0)
  for (i = 0; i < a->ntx && a->final[i]; i++) count++;
  cur = sqlite3_malloc64((sqlite3_uint64)(count ? count : 1) * IMMU_HASH_SIZE);
  if (!cur) return SQLITE_NOMEM;
  for (i = 0; i < count; i++) {
    uint8_t b[1 + IMMU_HASH_SIZE];
    b[0] = 0x00;
    memcpy(b + 1, a->ref[i], IMMU_HASH_SIZE);
    immu_sha256(b, sizeof b, cur[i]);
  }
  rc = sqlite3_prepare_v2(a->db, "SELECT level, idx, hash FROM main._immu_nodes ORDER BY level, idx", -1, &st, 0);
  if (rc != SQLITE_OK) goto out;
  rc = sqlite3_step(st);
  have = rc == SQLITE_ROW;
  while (count > 0) {
    for (i = 0; i < count; i++) {
      while (have && sqlite3_column_int(st, 0) == level && sqlite3_column_int64(st, 1) < i) {
        TREE_ADD("extra node level %d idx %lld", level, (long long)sqlite3_column_int64(st, 1));
        have = (rc = sqlite3_step(st)) == SQLITE_ROW;
      }
      while (have && sqlite3_column_int(st, 0) < level) { /* only a negative level sorts before level 0 */
        TREE_ADD("extra node level %d idx %lld", sqlite3_column_int(st, 0), (long long)sqlite3_column_int64(st, 1));
        have = (rc = sqlite3_step(st)) == SQLITE_ROW;
      }
      if (have && sqlite3_column_int(st, 0) == level && sqlite3_column_int64(st, 1) == i) {
        if (sqlite3_column_bytes(st, 2) != IMMU_HASH_SIZE || memcmp(sqlite3_column_blob(st, 2), cur[i], IMMU_HASH_SIZE))
          TREE_ADD("node level %d idx %lld differs from its recomputed hash", level, (long long)i);
        have = (rc = sqlite3_step(st)) == SQLITE_ROW;
      } else {
        TREE_ADD("node level %d idx %lld is missing", level, (long long)i);
      }
    }
    while (have && sqlite3_column_int(st, 0) == level) {
      TREE_ADD("extra node level %d idx %lld", level, (long long)sqlite3_column_int64(st, 1));
      have = (rc = sqlite3_step(st)) == SQLITE_ROW;
    }
    for (i = 0; i < count / 2; i++) node_combine(cur[2 * i], cur[2 * i + 1], cur[i]);
    count /= 2;
    level++;
  }
  while (have) {
    TREE_ADD("extra node level %d idx %lld", sqlite3_column_int(st, 0), (long long)sqlite3_column_int64(st, 1));
    have = (rc = sqlite3_step(st)) == SQLITE_ROW;
  }
  rc = rc == SQLITE_DONE ? SQLITE_OK : rc;
  if (nmore) aud_add(a, "tree", 0, 0, 0, "and %lld more node findings", (long long)nmore);
#undef TREE_ADD
out:
  sqlite3_finalize(st);
  sqlite3_free(cur);
  return rc;
}

static const uint8_t *aud_ref_of(audit *a, sqlite3_int64 id) {
  sqlite3_int64 lo = 0, hi = a->ntx - 1;
  while (lo <= hi) {
    sqlite3_int64 mid = (lo + hi) / 2;
    if (a->ids[mid] == id) return a->ref[mid];
    if (a->ids[mid] < id) lo = mid + 1;
    else hi = mid - 1;
  }
  return 0;
}

/* state */
static int aud_states(audit *a) {
  sqlite3_stmt *st;
  int rc = sqlite3_prepare_v2(a->db, "SELECT tx_id, alh, signature FROM main._immu_states ORDER BY tx_id", -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    sqlite3_int64 id = sqlite3_column_int64(st, 0);
    const uint8_t *ref = aud_ref_of(a, id);
    int alh_ok = sqlite3_column_bytes(st, 1) == IMMU_HASH_SIZE;
    if (!ref) {
      aud_add(a, "state", 0, 0, id, "a state was recorded for a transaction that is not in the ledger"
                                    " (transactions cut off?)");
      continue;
    }
    if (!alh_ok || memcmp(sqlite3_column_blob(st, 1), ref, IMMU_HASH_SIZE))
      aud_add(a, "state", 0, 0, id, "recorded Alh differs from the transaction's Alh");
    if (sqlite3_column_type(st, 2) != SQLITE_NULL && a->pinned && alh_ok) {
      uint8_t digest[IMMU_HASH_SIZE];
      const char *dbn = a->db_name ? a->db_name : "";
      immu_state_digest(dbn, strlen(dbn), (uint64_t)id, sqlite3_column_blob(st, 1), digest);
      if (!immu_ecdsa_verify(a->pub, digest, sqlite3_column_blob(st, 2), (size_t)sqlite3_column_bytes(st, 2)))
        aud_add(a, "state", 0, 0, id, "signature does not verify under the pinned signer key");
    }
  }
  sqlite3_finalize(st);
  return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

/* Load _immu_tables and the column rows of every table. */
static int aud_load_tables(audit *a) {
  sqlite3_stmt *st;
  int rc, cap = 0;
  rc = sqlite3_prepare_v2(a->db,
                          "SELECT table_id, name, mode, enabled_tx, coalesce(disabled_tx, 0), options, backfill_after"
                          " FROM main._immu_tables ORDER BY table_id",
                          -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    ins_table *t;
    if (a->ntables == cap) {
      void *p;
      cap = cap ? 2 * cap : 8;
      p = sqlite3_realloc64(a->tables, (sqlite3_uint64)cap * sizeof *a->tables);
      if (!p) {
        rc = SQLITE_NOMEM;
        break;
      }
      a->tables = p;
    }
    t = &a->tables[a->ntables++];
    memset(t, 0, sizeof *t);
    t->table_id = sqlite3_column_int64(st, 0);
    t->name = sqlite3_mprintf("%s", sqlite3_column_text(st, 1) ? (const char *)sqlite3_column_text(st, 1) : "");
    t->versioned = sqlite3_column_text(st, 2) && !strcmp((const char *)sqlite3_column_text(st, 2), "versioned");
    t->enabled_tx = sqlite3_column_int64(st, 3);
    t->disabled_tx = sqlite3_column_int64(st, 4);
    if (sqlite3_column_type(st, 5) != SQLITE_NULL) t->options = sqlite3_mprintf("%s", sqlite3_column_text(st, 5));
    t->pending = sqlite3_column_type(st, 6) != SQLITE_NULL;
    if (t->pending) {
      t->cursor_n = sqlite3_column_bytes(st, 6);
      t->cursor = sqlite3_malloc(t->cursor_n + 1);
      if (t->cursor && t->cursor_n) memcpy(t->cursor, sqlite3_column_blob(st, 6), (size_t)t->cursor_n);
    }
    if (!t->name || (t->pending && !t->cursor)) {
      rc = SQLITE_NOMEM;
      break;
    }
    if ((rc = ins_table_load_columns(a->db, t)) != SQLITE_OK) break;
  }
  sqlite3_finalize(st);
  return rc == SQLITE_DONE || rc == SQLITE_OK ? SQLITE_OK : rc;
}

/* catalog (local consistency of _immu_tables and _immu_columns). */
static void aud_catalog_rows(audit *a, ins_table *t, sqlite3_int64 expect_id) {
  sqlite3_int64 last = a->ntx ? a->ids[a->ntx - 1] : 0, prev_id = 0;
  int i, npos[8] = {0}, ncur = 0;
  const ins_colrow *prev = 0;
  if (t->table_id != expect_id) aud_add(a, "catalog", t->name, 0, 0, "table ids are not dense: expected %lld, found %lld", (long long)expect_id, (long long)t->table_id);
  if (t->enabled_tx < 1 || t->enabled_tx > last) aud_add(a, "catalog", t->name, 0, t->enabled_tx, "enabled_tx is not a transaction of the ledger");
  if (t->disabled_tx && (t->disabled_tx < t->enabled_tx || t->disabled_tx > last))
    aud_add(a, "catalog", t->name, 0, t->disabled_tx, "disabled_tx is not a transaction after enabled_tx");
  if (t->disabled_tx && t->pending) aud_add(a, "catalog", t->name, 0, 0, "disabled table with a backfill cursor");
  if (t->nrows == 0) aud_add(a, "catalog", t->name, 0, 0, "table has no rows in _immu_columns");
  for (i = 0; i < t->nrows; i++) {
    const ins_colrow *r = &t->rows[i];
    if (!r->type) aud_add(a, "catalog", t->name, 0, r->from_tx, "column id %lld has an unknown type", (long long)r->col_id);
    if (r->col_id != prev_id) { /* first row of an id */
      if (prev && prev->to_tx) aud_add(a, "catalog", t->name, 0, prev->to_tx, "column id %lld: last row has to_tx set", (long long)prev->col_id);
      if (r->col_id != prev_id + 1) aud_add(a, "catalog", t->name, 0, r->from_tx, "column ids are not dense: expected %lld, found %lld", (long long)(prev_id + 1), (long long)r->col_id);
      if (r->from_tx < t->enabled_tx) aud_add(a, "catalog", t->name, 0, r->from_tx, "column id %lld starts before the table was enabled", (long long)r->col_id);
      prev_id = r->col_id;
    } else {
      if (prev->to_tx != r->from_tx) aud_add(a, "catalog", t->name, 0, r->from_tx, "column id %lld: rows do not chain (to_tx %lld, next from_tx %lld)", (long long)r->col_id, (long long)prev->to_tx, (long long)r->from_tx);
      if (prev->dropped) aud_add(a, "catalog", t->name, 0, r->from_tx, "column id %lld is used again after its drop (ids are never reused)", (long long)r->col_id);
      if (prev->type != r->type || prev->max_len != r->max_len || prev->pk_pos != r->pk_pos || prev->nullable != r->nullable)
        aud_add(a, "catalog", t->name, 0, r->from_tx, "column id %lld changes type, length, nullability or key position", (long long)r->col_id);
    }
    if (r->to_tx == 0 && !r->dropped) {
      ncur++;
      if (r->pk_pos >= 0 && r->pk_pos < 8) npos[r->pk_pos]++;
      else if (r->pk_pos >= 8) aud_add(a, "catalog", t->name, 0, 0, "column id %lld has key position %d", (long long)r->col_id, r->pk_pos);
    }
    prev = r;
  }
  if (prev && prev->to_tx) aud_add(a, "catalog", t->name, 0, prev->to_tx, "column id %lld: last row has to_tx set", (long long)prev->col_id);
  if (t->nrows && !ncur) aud_add(a, "catalog", t->name, 0, 0, "table has no current columns");
  {
    int maxpos = -1, ok = 1;
    for (i = 0; i < 8; i++)
      if (npos[i]) maxpos = i;
    for (i = 0; i <= maxpos; i++)
      if (npos[i] != 1) ok = 0;
    if (t->nrows && (maxpos < 0 || !ok))
      aud_add(a, "catalog", t->name, 0, 0, "key positions in _immu_columns are missing, incomplete or repeated");
  }
}

/* Expected latest catalog entries of all (filtered) tables. */
typedef struct {
  buf key, val;
  int deleted, matched;
  sqlite3_int64 table_id;
  const char *what; /* static description */
  char *col;        /* column name for CTL.COLUMN, or NULL */
} aud_ctl;

static int aud_ctl_cmp(const void *x, const void *y) {
  const aud_ctl *p = x, *q = y;
  size_t n = p->key.n < q->key.n ? p->key.n : q->key.n;
  int c = memcmp(p->key.p, q->key.p, n);
  return c ? c : (p->key.n < q->key.n ? -1 : p->key.n > q->key.n);
}

static int aud_catalog_entries(audit *a) {
  aud_ctl *e = 0;
  int ne = 0, cap = 0, i, j, rc = SQLITE_OK;
  sqlite3_stmt *st = 0;
  unsigned char *cur_key = 0;
  int cur_n = 0, cur_have = 0, cur_del = 0;
  buf cur_val = {0, 0, 0, 0};
  /* Build the expected set. */
  for (i = 0; i < a->ntables; i++) {
    ins_table *t = &a->tables[i];
    int dis = t->disabled_tx != 0;
    if (a->filter_id && t->table_id != a->filter_id) continue;
    for (j = -2; j < t->nrows; j++) {
      aud_ctl *c;
      if (j >= 0 && (t->rows[j].to_tx != 0)) continue; /* only the latest row of each id */
      if (ne == cap) {
        void *p;
        cap = cap ? 2 * cap : 32;
        p = sqlite3_realloc64(e, (sqlite3_uint64)cap * sizeof *e);
        if (!p) {
          rc = SQLITE_NOMEM;
          goto out;
        }
        e = p;
      }
      c = &e[ne++];
      memset(c, 0, sizeof *c);
      c->table_id = t->table_id;
      if (j == -2) { /* CTL.TABLE */
        c->what = "CTL.TABLE";
        ctl_key(&c->key, "TABLE", a->db_id, t->table_id);
        c->deleted = dis;
        if (!dis) buf_put(&c->val, t->name, strlen(t->name));
      } else if (j == -1) { /* CTL.INDEX: unique(1) {colID(4) order(1)} in key order */
        int p;
        c->what = "CTL.INDEX";
        ctl_key(&c->key, "INDEX", a->db_id, t->table_id);
        buf_u32(&c->key, 0);
        c->deleted = dis;
        if (!dis) {
          buf_u8(&c->val, 1);
          for (p = 0; p < t->npk; p++) {
            buf_u32(&c->val, (uint32_t)t->pk[p]->col_id);
            buf_u8(&c->val, 0);
          }
        }
      } else { /* CTL.COLUMN */
        const ins_colrow *r = &t->rows[j];
        const char *tn = type_name(r->type);
        c->what = "CTL.COLUMN";
        c->col = r->name;
        ctl_key(&c->key, "COLUMN", a->db_id, t->table_id);
        buf_u32(&c->key, (uint32_t)r->col_id);
        buf_put(&c->key, tn, strlen(tn));
        c->deleted = dis || r->dropped;
        if (!c->deleted) {
          buf_u8(&c->val, !r->nullable && r->pk_pos < 0 ? 1 : 0);
          buf_u32(&c->val, (uint32_t)cat_max_len(r->type, r->max_len));
          buf_put(&c->val, r->name, strlen(r->name));
        }
      }
      if (c->key.oom || c->val.oom) {
        rc = SQLITE_NOMEM;
        goto out;
      }
    }
  }
  if (ne) qsort(e, (size_t)ne, sizeof *e, aud_ctl_cmp);
  /* Latest actual entry per catalog key. */
  rc = sqlite3_prepare_v2(a->db,
                          "SELECT key, md, value FROM main._immu_entries WHERE key >= x'0243544C2E' AND key < x'0243544C2F'"
                          " ORDER BY key, tx_id",
                          -1, &st, 0);
  if (rc != SQLITE_OK) goto out;
  for (;;) {
    int step = sqlite3_step(st), same = 0;
    const unsigned char *k = 0;
    int kn = 0;
    if (step == SQLITE_ROW) {
      k = sqlite3_column_blob(st, 0);
      kn = sqlite3_column_bytes(st, 0);
      same = cur_have && kn == cur_n && !memcmp(k, cur_key, (size_t)kn);
    } else if (step != SQLITE_DONE) {
      rc = step;
      goto out;
    }
    if (cur_have && !same) { /* cur is the latest entry of its key */
      aud_ctl probe, *hit;
      sqlite3_int64 tid = -1;
      const unsigned char *dot = cur_n > 5 ? memchr(cur_key + 5, '.', (size_t)cur_n - 5) : 0;
      if (dot && dot + 9 <= cur_key + cur_n) tid = ins_u32(dot + 5);
      memset(&probe, 0, sizeof probe);
      probe.key.p = cur_key;
      probe.key.n = (size_t)cur_n;
      hit = ne ? bsearch(&probe, e, (size_t)ne, sizeof *e, aud_ctl_cmp) : 0;
      if (!a->filter_id || tid == a->filter_id) {
        ins_table *t = tid >= 0 ? aud_table(a, tid) : 0;
        if (!hit) {
          aud_add(a, "catalog", t ? t->name : 0, 0, 0, "unexpected catalog entry %.*s for table id %lld",
                  dot ? (int)(dot - cur_key - 1) : 3, (const char *)cur_key + 1, (long long)tid);
        } else {
          hit->matched = 1;
          if (hit->deleted != cur_del || hit->val.n != cur_val.n ||
              (cur_val.n && memcmp(hit->val.p, cur_val.p, cur_val.n)))
            aud_add(a, "catalog", t ? t->name : 0, 0, 0, "latest %s entry%s%s differs from _immu_tables/_immu_columns%s",
                    hit->what, hit->col ? " for column " : "", hit->col ? hit->col : "",
                    hit->deleted && !cur_del ? " (should be a deletion)" : !hit->deleted && cur_del ? " (is a deletion)" : "");
        }
      }
    }
    if (step == SQLITE_DONE) break;
    if (!same) {
      sqlite3_free(cur_key);
      cur_key = sqlite3_malloc(kn ? kn : 1);
      if (!cur_key) {
        rc = SQLITE_NOMEM;
        goto out;
      }
      memcpy(cur_key, k, (size_t)kn);
      cur_n = kn;
      cur_have = 1;
    }
    cur_del = sqlite3_column_bytes(st, 1) == 1;
    buf_free(&cur_val);
    buf_put(&cur_val, sqlite3_column_blob(st, 2), (size_t)sqlite3_column_bytes(st, 2));
    if (cur_val.oom) {
      rc = SQLITE_NOMEM;
      goto out;
    }
  }
  for (i = 0; i < ne; i++)
    if (!e[i].matched) {
      ins_table *t = aud_table(a, e[i].table_id);
      aud_add(a, "catalog", t ? t->name : 0, 0, 0, "no %s entry%s%s in the ledger", e[i].what, e[i].col ? " for column " : "",
              e[i].col ? e[i].col : "");
    }
  rc = SQLITE_OK;
out:
  sqlite3_finalize(st);
  sqlite3_free(cur_key);
  buf_free(&cur_val);
  for (i = 0; i < ne; i++) {
    buf_free(&e[i].key);
    buf_free(&e[i].val);
  }
  sqlite3_free(e);
  return rc;
}

/* table_missing and schema. Returns SQLITE_OK; *missing set if the table is
   gone. */
static int aud_schema(audit *a, ins_table *t, int *missing) {
  sqlite3_stmt *st = 0;
  int rc, strict = 0, n = 0;
  char *q;
  *missing = 0;
  rc = sqlite3_prepare_v2(a->db, "SELECT type, strict FROM pragma_table_list WHERE schema = 'main' AND name = ?1 COLLATE NOCASE",
                          -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  sqlite3_bind_text(st, 1, t->name, -1, SQLITE_STATIC);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) {
    if (strcmp((const char *)sqlite3_column_text(st, 0), "table"))
      aud_add(a, "schema", t->name, 0, 0, "%s is a %s, not an ordinary table", t->name, sqlite3_column_text(st, 0));
    strict = sqlite3_column_int(st, 1);
  }
  sqlite3_finalize(st);
  st = 0;
  if (rc == SQLITE_DONE) {
    aud_add(a, "table_missing", t->name, 0, 0, "enabled table %s is not in sqlite_schema", t->name);
    *missing = 1;
    return SQLITE_OK;
  }
  if (rc != SQLITE_ROW) return rc;
  rc = sqlite3_prepare_v2(a->db,
                          "SELECT name, type, \"notnull\", pk, hidden,"
                          " (SELECT json_extract(?2, '$.column_types.' || lower(name)))"
                          " FROM pragma_table_xinfo(?1, 'main') ORDER BY cid",
                          -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  sqlite3_bind_text(st, 1, t->name, -1, SQLITE_STATIC);
  if (t->options) sqlite3_bind_text(st, 2, t->options, -1, SQLITE_STATIC);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    const char *cn = (const char *)sqlite3_column_text(st, 0), *ct = (const char *)sqlite3_column_text(st, 1);
    int notnull = sqlite3_column_int(st, 2), pk = sqlite3_column_int(st, 3), hidden = sqlite3_column_int(st, 4);
    int ty = map_type(ct, strict);
    if (!strict && sqlite3_column_type(st, 5) == SQLITE_TEXT) ty = type_code((const char *)sqlite3_column_text(st, 5));
    if (hidden >= 2) aud_add(a, "schema", t->name, 0, 0, "column %s is generated", cn);
    if (n < t->ncols) {
      const col_def *c = &t->cols[n];
      if (sqlite3_stricmp(cn, c->name))
        aud_add(a, "schema", t->name, 0, 0, "column %d is %s, the ledger has %s", n + 1, cn, c->name);
      else {
        if (ty != c->type)
          aud_add(a, "schema", t->name, 0, 0, "column %s: type %s maps to %s, the ledger has %s", cn, ct ? ct : "",
                  ty ? type_name(ty) : "nothing", type_name(c->type));
        if (pk != c->pk_pos + 1) aud_add(a, "schema", t->name, 0, 0, "column %s: key position %d, the ledger has %d", cn, pk, c->pk_pos + 1);
        else if (c->pk_pos < 0 && notnull != !c->nullable)
          aud_add(a, "schema", t->name, 0, 0, "column %s: NOT NULL is %d, the ledger has %d", cn, notnull, !c->nullable);
      }
    }
    n++;
  }
  sqlite3_finalize(st);
  st = 0;
  if (rc != SQLITE_DONE) return aud_step_err(rc);
  if (n != t->ncols) aud_add(a, "schema", t->name, 0, 0, "table has %d columns, the ledger %d", n, t->ncols);
  q = sqlite3_mprintf("SELECT count(*) FROM pragma_index_list(%Q, 'main') l, pragma_index_xinfo(l.name, 'main') x"
                      " WHERE l.origin = 'pk' AND x.key = 1 AND x.coll IS NOT 'BINARY'", t->name);
  if (!q) return SQLITE_NOMEM;
  rc = sqlite3_prepare_v2(a->db, q, -1, &st, 0);
  sqlite3_free(q);
  if (rc != SQLITE_OK) return rc;
  if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_int64(st, 0) > 0)
    aud_add(a, "schema", t->name, 0, 0, "key collation is not BINARY");
  sqlite3_finalize(st);
  return SQLITE_OK;
}

/* trigger: the generated triggers, regenerated by create_triggers in the
   private database, against main's. */
static int aud_triggers(audit *a, ins_table *t) {
  sqlite3_stmt *exp = 0, *act = 0;
  sqlite3_str *ddl;
  char *sql, *keys[8];
  int rc, i;
  if (t->npk < 1) return SQLITE_OK; /* reported by catalog */
  ddl = sqlite3_str_new(0);
  sqlite3_str_appendf(ddl, "CREATE TABLE main.\"%w\" (", t->name);
  for (i = 0; i < t->ncols; i++) sqlite3_str_appendf(ddl, "%s\"%w\"", i ? ", " : "", t->cols[i].name);
  sqlite3_str_appendall(ddl, ")");
  sql = sqlite3_str_finish(ddl);
  if (!sql) return SQLITE_NOMEM;
  rc = sqlite3_exec(a->mem, sql, 0, 0, 0);
  sqlite3_free(sql);
  if (rc != SQLITE_OK) return rc;
  for (i = 0; i < t->npk; i++) keys[i] = t->pk[i]->name;
  rc = create_triggers(a->mem, t->table_id, t->name, t->versioned, keys, t->npk);
  if (rc == SQLITE_OK)
    rc = sqlite3_prepare_v2(a->mem, "SELECT name, sql FROM main.sqlite_schema WHERE type = 'trigger' AND tbl_name = ?1 ORDER BY name",
                            -1, &exp, 0);
  if (rc == SQLITE_OK)
    rc = sqlite3_prepare_v2(a->db,
                            "SELECT sql FROM main.sqlite_schema WHERE type = 'trigger' AND name = ?1"
                            " AND tbl_name = ?2 COLLATE NOCASE",
                            -1, &act, 0);
  if (rc == SQLITE_OK) sqlite3_bind_text(exp, 1, t->name, -1, SQLITE_STATIC);
  while (rc == SQLITE_OK && (rc = sqlite3_step(exp)) == SQLITE_ROW) {
    const char *nm = (const char *)sqlite3_column_text(exp, 0), *want = (const char *)sqlite3_column_text(exp, 1);
    sqlite3_bind_text(act, 1, nm, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(act, 2, t->name, -1, SQLITE_STATIC);
    rc = sqlite3_step(act);
    if (rc == SQLITE_DONE) aud_add(a, "trigger", t->name, 0, 0, "trigger %s is missing", nm);
    else if (rc == SQLITE_ROW && (!sqlite3_column_text(act, 0) || strcmp((const char *)sqlite3_column_text(act, 0), want)))
      aud_add(a, "trigger", t->name, 0, 0, "trigger %s differs from the generated text", nm);
    else if (rc != SQLITE_ROW) break;
    sqlite3_reset(act);
    rc = SQLITE_OK;
  }
  if (rc == SQLITE_DONE) rc = SQLITE_OK;
  sqlite3_finalize(act);
  act = 0;
  /* Extra _immu_* triggers on the table. */
  if (rc == SQLITE_OK)
    rc = sqlite3_prepare_v2(a->db,
                            "SELECT name FROM main.sqlite_schema WHERE type = 'trigger' AND tbl_name = ?1 COLLATE NOCASE"
                            " AND substr(name, 1, 6) = '_immu_' ORDER BY name",
                            -1, &act, 0);
  if (rc == SQLITE_OK) {
    sqlite3_stmt *chk = 0;
    sqlite3_bind_text(act, 1, t->name, -1, SQLITE_STATIC);
    rc = sqlite3_prepare_v2(a->mem, "SELECT 1 FROM main.sqlite_schema WHERE type = 'trigger' AND name = ?1", -1, &chk, 0);
    while (rc == SQLITE_OK && (rc = sqlite3_step(act)) == SQLITE_ROW) {
      sqlite3_bind_text(chk, 1, (const char *)sqlite3_column_text(act, 0), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(chk) != SQLITE_ROW)
        aud_add(a, "trigger", t->name, 0, 0, "unexpected trigger %s on the table", sqlite3_column_text(act, 0));
      sqlite3_reset(chk);
      rc = SQLITE_OK;
    }
    if (rc == SQLITE_DONE) rc = SQLITE_OK;
    sqlite3_finalize(chk);
  }
  sqlite3_finalize(exp);
  sqlite3_finalize(act);
  sql = sqlite3_mprintf("DROP TABLE main.\"%w\"", t->name);
  if (!sql) return SQLITE_NOMEM;
  if (rc == SQLITE_OK) rc = sqlite3_exec(a->mem, sql, 0, 0, 0);
  else sqlite3_exec(a->mem, sql, 0, 0, 0);
  sqlite3_free(sql);
  return rc;
}

/* Columns in which two row values differ, as "a, b" (current columns). */
static char *aud_diff_columns(const ins_table *t, const unsigned char *x, int xn, const unsigned char *y, int yn) {
  ins_item *ix = 0, *iy = 0;
  int nx = ins_parse_value(x, xn, &ix), ny = ins_parse_value(y, yn, &iy), i, j, k, first = 1;
  sqlite3_str *s = sqlite3_str_new(0);
  if (nx < 0 || ny < 0) {
    sqlite3_str_appendall(s, "(undecodable value)");
  } else {
    for (i = 0; i < t->ncols; i++) {
      const ins_item *a1 = 0, *b1 = 0;
      for (j = 0; j < nx; j++)
        if (ix[j].col_id == t->cols[i].col_id) a1 = &ix[j];
      for (k = 0; k < ny; k++)
        if (iy[k].col_id == t->cols[i].col_id) b1 = &iy[k];
      if ((!a1) != (!b1) || (a1 && (a1->len != b1->len || memcmp(a1->p, b1->p, a1->len)))) {
        sqlite3_str_appendf(s, "%s%s", first ? "" : ", ", t->cols[i].name);
        first = 0;
      }
    }
    if (first) sqlite3_str_appendall(s, "(columns not in the current schema)");
  }
  sqlite3_free(ix);
  sqlite3_free(iy);
  return sqlite3_str_finish(s);
}

/* The stored value with the ids of dropped columns removed (decoding rule:
   dropped ids are ignored, as immudb's decoder does). Ids that were never a
   column of the table are kept, so they still show as a mismatch. Returns 0
   if the value is malformed. */
static int aud_strip_dropped(audit *a, ins_table *t, const unsigned char *p, int n, buf *out) {
  sqlite3_stmt *st = 0;
  uint32_t cnt, i, kept = 0;
  int off = 4, c;
  if (n < 4) return 0;
  cnt = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
  buf_u32(out, 0); /* patched below */
  if (sqlite3_prepare_v2(a->db, "SELECT 1 FROM main._immu_columns WHERE table_id = ?1 AND col_id = ?2 AND dropped = 1",
                         -1, &st, 0) != SQLITE_OK)
    return 0;
  for (i = 0; i < cnt; i++) {
    uint32_t id, len;
    int current = 0, dropped = 0;
    if (off + 8 > n) {
      sqlite3_finalize(st);
      return 0;
    }
    id = ((uint32_t)p[off] << 24) | ((uint32_t)p[off + 1] << 16) | ((uint32_t)p[off + 2] << 8) | p[off + 3];
    len = ((uint32_t)p[off + 4] << 24) | ((uint32_t)p[off + 5] << 16) | ((uint32_t)p[off + 6] << 8) | p[off + 7];
    if ((uint64_t)off + 8 + len > (uint64_t)n) {
      sqlite3_finalize(st);
      return 0;
    }
    for (c = 0; c < t->ncols; c++)
      if ((uint32_t)t->cols[c].col_id == id) current = 1;
    if (!current) {
      sqlite3_bind_int64(st, 1, t->table_id);
      sqlite3_bind_int64(st, 2, id);
      dropped = sqlite3_step(st) == SQLITE_ROW;
      sqlite3_reset(st);
    }
    if (!dropped) {
      buf_put(out, p + off, 8 + len);
      kept++;
    }
    off += 8 + (int)len;
  }
  sqlite3_finalize(st);
  if (out->oom || off != n) return 0;
  out->p[0] = (unsigned char)(kept >> 24);
  out->p[1] = (unsigned char)(kept >> 16);
  out->p[2] = (unsigned char)(kept >> 8);
  out->p[3] = (unsigned char)kept;
  return 1;
}

/* Row checks of one enabled table: row_missing_entry, row_mismatch,
   entry_without_row, and undecodable keys (entry). */
static int aud_rows(audit *a, ins_table *t) {
  sqlite3_stmt *rows = 0, *latest = 0, *ents = 0, *exists = 0;
  sqlite3_str *q;
  char *sql;
  int rc, i, j;
  buf lo = {0, 0, 0, 0}, hi = {0, 0, 0, 0};
  ins_val kv[8];
  if (t->npk < 1 || t->ncols < 1) return SQLITE_OK; /* reported by catalog */
  /* A: live rows. */
  q = sqlite3_str_new(0);
  /* Column references are qualified: a bare "name" that is not a column
     would silently become a string literal (SQLite's double-quoted string
     fallback), and a renamed column must make the statement fail. */
  sqlite3_str_appendall(q, "SELECT ");
  for (i = 0; i < t->ncols; i++) sqlite3_str_appendf(q, "%simmu_t.\"%w\"", i ? ", " : "", t->cols[i].name);
  sqlite3_str_appendf(q, " FROM main.\"%w\" AS immu_t", t->name);
  sql = sqlite3_str_finish(q);
  if (!sql) return SQLITE_NOMEM;
  rc = sqlite3_prepare_v2(a->db, sql, -1, &rows, 0);
  sqlite3_free(sql);
  if (rc != SQLITE_OK) {
    aud_add(a, "schema", t->name, 0, 0, "row checks skipped: %s", sqlite3_errmsg(a->db));
    return SQLITE_OK;
  }
  rc = sqlite3_prepare_v2(a->db, "SELECT tx_id, md, value FROM main._immu_entries WHERE key = ?1 ORDER BY tx_id DESC LIMIT 1",
                          -1, &latest, 0);
  while (rc == SQLITE_OK && (rc = sqlite3_step(rows)) == SQLITE_ROW) {
    buf key = {0, 0, 0, 0}, val = {0, 0, 0, 0};
    const char *bad = 0, *badcol = 0;
    char *pk;
    int nn = 0;
    for (j = 0; j < t->npk; j++) {
      memset(&kv[j], 0, sizeof kv[j]);
    }
    for (i = 0; i < t->ncols; i++) {
      sqlite3_value *v = sqlite3_column_value(rows, i);
      if (t->cols[i].pk_pos >= 0 && t->cols[i].pk_pos < 8 && iv_from_value(&kv[t->cols[i].pk_pos], v) != SQLITE_OK) a->oom = 1;
      if (!bad && (bad = check_value(&t->cols[i], v)) != 0) badcol = t->cols[i].name;
      if (sqlite3_value_type(v) != SQLITE_NULL) nn++;
    }
    pk = ins_render_pk(kv, t->npk);
    for (j = 0; j < t->npk; j++) iv_free(&kv[j]);
    if (bad) {
      aud_add(a, "row_mismatch", t->name, pk, 0, "column %s: %s", badcol, bad);
      rc = SQLITE_OK;
      continue;
    }
    ins_row_prefix(&key, a->db_id, t->table_id);
    for (j = 0; j < t->npk; j++)
      for (i = 0; i < t->ncols; i++)
        if (t->cols[i].pk_pos == j) put_key_value(&key, &t->cols[i], sqlite3_column_value(rows, i));
    buf_u32(&val, (uint32_t)nn);
    for (i = 0; i < t->ncols; i++) {
      sqlite3_value *v = sqlite3_column_value(rows, i);
      if (sqlite3_value_type(v) == SQLITE_NULL) continue;
      buf_u32(&val, (uint32_t)t->cols[i].col_id);
      put_value_bytes(&val, &t->cols[i], v);
    }
    if (key.oom || val.oom) {
      rc = SQLITE_NOMEM;
      sqlite3_free(pk);
      buf_free(&key);
      buf_free(&val);
      break;
    }
    sqlite3_bind_blob(latest, 1, key.p, (int)key.n, SQLITE_STATIC);
    rc = sqlite3_step(latest);
    if (rc == SQLITE_ROW && sqlite3_column_bytes(latest, 1) == 0) {
      buf stored = {0, 0, 0, 0};
      int ok = aud_strip_dropped(a, t, sqlite3_column_blob(latest, 2), sqlite3_column_bytes(latest, 2), &stored);
      int same = ok && stored.n == val.n && !memcmp(stored.p, val.p, val.n);
      buf_free(&stored);
      if (!same) {
        char *cols = aud_diff_columns(t, val.p, (int)val.n, sqlite3_column_blob(latest, 2), sqlite3_column_bytes(latest, 2));
        aud_add(a, "row_mismatch", t->name, pk, sqlite3_column_int64(latest, 0),
                "live row differs from its latest entry in: %s", cols ? cols : "?");
        sqlite3_free(cols);
        pk = 0;
      }
    } else if (rc == SQLITE_ROW || rc == SQLITE_DONE) {
      int after_cursor = 0;
      if (t->pending) { /* keys sort like their rows (decisions 1.4) */
        size_t m = key.n < (size_t)t->cursor_n ? key.n : (size_t)t->cursor_n;
        int cmp = m ? memcmp(key.p, t->cursor, m) : 0;
        if (!cmp) cmp = key.n > (size_t)t->cursor_n ? 1 : key.n < (size_t)t->cursor_n ? -1 : 0;
        after_cursor = t->cursor_n == 0 || cmp > 0;
      }
      if (!after_cursor) {
        if (rc == SQLITE_ROW)
          aud_add(a, "row_missing_entry", t->name, pk, sqlite3_column_int64(latest, 0), "live row whose latest entry is a deletion");
        else
          aud_add(a, "row_missing_entry", t->name, pk, 0, "live row has no entry");
        pk = 0;
      }
    }
    sqlite3_free(pk);
    sqlite3_reset(latest);
    buf_free(&key);
    buf_free(&val);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE) break;
    rc = SQLITE_OK;
  }
  if (rc == SQLITE_DONE) rc = SQLITE_OK;
  sqlite3_finalize(rows);
  sqlite3_finalize(latest);
  if (rc != SQLITE_OK) return rc;

  /* B: latest entry per key of the table. */
  q = sqlite3_str_new(0);
  sqlite3_str_appendf(q, "SELECT 1 FROM main.\"%w\" AS immu_t WHERE ", t->name);
  for (j = 0; j < t->npk; j++) sqlite3_str_appendf(q, "%simmu_t.\"%w\" = ?%d", j ? " AND " : "", t->pk[j]->name, j + 1);
  sql = sqlite3_str_finish(q);
  if (!sql) return SQLITE_NOMEM;
  rc = sqlite3_prepare_v2(a->db, sql, -1, &exists, 0);
  sqlite3_free(sql);
  if (rc != SQLITE_OK) return SQLITE_OK; /* the schema check reports it */
  ins_row_prefix(&lo, a->db_id, t->table_id);
  buf_u8(&hi, IMMU_SQL_PREFIX);
  buf_put(&hi, "R.", 2);
  buf_u32(&hi, (uint32_t)a->db_id);
  buf_u32(&hi, (uint32_t)t->table_id);
  buf_u32(&hi, 1);
  rc = lo.oom || hi.oom ? SQLITE_NOMEM
                        : sqlite3_prepare_v2(a->db,
                                             "SELECT key, tx_id, md FROM main._immu_entries WHERE key >= ?1 AND key < ?2"
                                             " ORDER BY key, tx_id",
                                             -1, &ents, 0);
  if (rc == SQLITE_OK) {
    unsigned char *ck = 0;
    int cn = 0, have = 0, cdel = 0;
    sqlite3_int64 ctx_id = 0;
    sqlite3_bind_blob(ents, 1, lo.p, (int)lo.n, SQLITE_STATIC);
    sqlite3_bind_blob(ents, 2, hi.p, (int)hi.n, SQLITE_STATIC);
    for (;;) {
      int step = sqlite3_step(ents), same = 0;
      const unsigned char *k = 0;
      int kn = 0;
      if (step == SQLITE_ROW) {
        k = sqlite3_column_blob(ents, 0);
        kn = sqlite3_column_bytes(ents, 0);
        same = have && kn == cn && !memcmp(k, ck, (size_t)kn);
      } else if (step != SQLITE_DONE) {
        rc = step;
        break;
      }
      if (have && !same && !cdel) {
        if (!ins_decode_key(t, ck, cn, kv)) {
          aud_add(a, "entry", t->name, 0, ctx_id, "row key does not decode with the table's key columns");
        } else {
          int r;
          for (j = 0; j < t->npk; j++) iv_bind(exists, j + 1, &kv[j]);
          r = sqlite3_step(exists);
          sqlite3_reset(exists);
          if (r == SQLITE_DONE)
            aud_add(a, "entry_without_row", t->name, ins_render_pk(kv, t->npk), ctx_id,
                    "latest entry is not a deletion but the row is absent");
          for (j = 0; j < t->npk; j++) iv_free(&kv[j]);
          if (r != SQLITE_ROW && r != SQLITE_DONE) {
            rc = r;
            break;
          }
        }
      }
      if (step == SQLITE_DONE) break;
      if (!same) {
        sqlite3_free(ck);
        ck = sqlite3_malloc(kn ? kn : 1);
        if (!ck) {
          rc = SQLITE_NOMEM;
          break;
        }
        memcpy(ck, k, (size_t)kn);
        cn = kn;
        have = 1;
      }
      ctx_id = sqlite3_column_int64(ents, 1);
      cdel = sqlite3_column_bytes(ents, 2) != 0;
    }
    sqlite3_free(ck);
  }
  sqlite3_finalize(ents);
  sqlite3_finalize(exists);
  buf_free(&lo);
  buf_free(&hi);
  return rc;
}

static int aud_backfill(audit *a, ins_table *t) {
  char *pk = 0;
  if (!t->pending) return SQLITE_OK;
  if (t->cursor_n) {
    pk = aud_pk_of_key(t, t->cursor, t->cursor_n);
    if (!pk) aud_add(a, "backfill_pending", t->name, 0, 0, "backfill cursor does not decode as a key of the table");
  }
  aud_add(a, "backfill_pending", t->name, pk, 0,
          "chunked backfill in progress: rows after the cursor (pk; NULL = start) have no entry yet;"
          " call immu_backfill('%q') until it returns 0", t->name);
  return SQLITE_OK;
}

/* Run the whole audit. Returns SQLITE_OK or an error (message in db). */
/* index: the current-value index rebuilt in memory (see the header). */
typedef struct aud_inode aud_inode;
struct aud_inode {
  aud_inode *c[2];
  int leaf, dirty;
  uint8_t kh[IMMU_HASH_SIZE], lv[IMMU_HASH_SIZE], hash[IMMU_HASH_SIZE];
};

static void aud_ifree(aud_inode *n) {
  if (!n) return;
  aud_ifree(n->c[0]);
  aud_ifree(n->c[1]);
  sqlite3_free(n);
}

static aud_inode *aud_inew(void) {
  aud_inode *n = sqlite3_malloc(sizeof *n);
  if (n) memset(n, 0, sizeof *n);
  return n;
}

/* Set K to lv in the compact tree at *slot (depth d). 0 on OOM. */
static int aud_iset(aud_inode **slot, int d, const uint8_t k[IMMU_HASH_SIZE], const uint8_t lv[IMMU_HASH_SIZE]) {
  aud_inode *n = *slot;
  for (;;) {
    if (!n) {
      if (!(n = aud_inew())) return 0;
      n->leaf = 1;
      memcpy(n->kh, k, IMMU_HASH_SIZE);
      memcpy(n->lv, lv, IMMU_HASH_SIZE);
      n->dirty = 1;
      *slot = n;
      return 1;
    }
    n->dirty = 1;
    if (n->leaf) {
      aud_inode *o;
      if (!memcmp(n->kh, k, IMMU_HASH_SIZE)) {
        memcpy(n->lv, lv, IMMU_HASH_SIZE);
        return 1;
      }
      if (d >= 256 || !(o = aud_inew())) return 0;
      /* Push the existing leaf one level down; the loop continues there. */
      *o = *n;
      memset(n, 0, sizeof *n);
      n->dirty = 1;
      n->c[(o->kh[d / 8] >> (7 - d % 8)) & 1] = o;
    }
    slot = &n->c[(k[d / 8] >> (7 - d % 8)) & 1];
    n = *slot;
    d++;
  }
}

static void aud_ihash(aud_inode *n) {
  static const uint8_t zero[IMMU_HASH_SIZE] = {0};
  if (!n || !n->dirty) return;
  if (n->leaf) immu_index_leaf_hash(n->kh, n->lv, n->hash);
  else {
    aud_ihash(n->c[0]);
    aud_ihash(n->c[1]);
    immu_index_node_hash(n->c[0] ? n->c[0]->hash : zero, n->c[1] ? n->c[1]->hash : zero, n->hash);
  }
  n->dirty = 0;
}

/* Nodes of the subtree at depth d that the chunk rows store: the leaves, and
   the internal nodes of a chunk's bottom level (the others are recomputed
   when a chunk is read). */
static sqlite3_int64 aud_icount(const aud_inode *n, int d) {
  if (!n) return 0;
  if (n->leaf) return 1;
  return (d > 0 && d % IDX_CHUNK == 0) + aud_icount(n->c[0], d + 1) + aud_icount(n->c[1], d + 1);
}

/* One chunk row (level g, prefix bits) against the rebuilt tree. */
static void aud_ichunk(audit *a, const aud_inode *root, int g, const uint8_t bits[IMMU_HASH_SIZE], const unsigned char *d,
                       int n, idx_chunk *c, sqlite3_int64 *nodes, sqlite3_int64 *nrep) {
  int pos, any = 0;
  if (idx_decode(g, d, n, c) != SQLITE_OK) {
    if ((*nrep)++ < AUD_TREE_CAP) aud_add(a, "index", 0, 0, 0, "index chunk at level %d is not in canonical encoding", g);
    return;
  }
  for (pos = 1; pos < IDX_SLOTS; pos++) {
    const idx_node *s = &c->s[pos].n;
    const aud_inode *t = root;
    uint8_t pth[IMMU_HASH_SIZE];
    int r, i, depth, bad = 0;
    if (!c->s[pos].have) continue;
    any = 1;
    (*nodes)++;
    for (r = 0; (pos >> (r + 1)) != 0; r++) {
    }
    depth = g * IDX_CHUNK + r;
    memcpy(pth, bits, IMMU_HASH_SIZE);
    for (i = 0; i < r; i++)
      if ((pos >> (r - 1 - i)) & 1) pth[(g * IDX_CHUNK + i) / 8] |= (uint8_t)(0x80 >> ((g * IDX_CHUNK + i) % 8));
    for (i = 0; t && i < depth; i++) {
      if (t->leaf) t = 0;
      else t = t->c[(pth[i / 8] >> (7 - i % 8)) & 1];
    }
    if (!t) bad = 1;
    else if (t->leaf != s->leaf) bad = 3;
    else if (s->leaf ? memcmp(s->kh, t->kh, IMMU_HASH_SIZE) || memcmp(s->lv, t->lv, IMMU_HASH_SIZE)
                     : memcmp(s->hash, t->hash, IMMU_HASH_SIZE))
      bad = s->leaf ? 3 : 2;
    if (bad && (*nrep)++ < AUD_TREE_CAP)
      aud_add(a, "index", 0, 0, 0, "index node at depth %d %s", depth,
              bad == 1 ? "is not a node of the rebuilt tree" : bad == 2 ? "has a hash that differs from the rebuilt tree"
                                                                       : "differs from the rebuilt tree in its leaf fields");
  }
  if (!any && (*nrep)++ < AUD_TREE_CAP) aud_add(a, "index", 0, 0, 0, "index chunk at level %d holds no node", g);
}

static int aud_index(audit *a) {
  sqlite3_stmt *tx = 0, *en = 0, *ix = 0;
  sqlite3_int64 on = ins_meta_int(a->db, "index", 0), from = ins_meta_int(a->db, "index_from_tx", 0), rows = 0, nrep = 0;
  aud_inode *root = 0;
  idx_chunk *ck = 0;
  uint8_t r[IMMU_HASH_SIZE];
  int rc, erc;
  /* A file of a development build before plan-changes 50: its index tables
     (one row per node) are not read. With the index off they are empty and
     unused, which is checked; with it on, that is the finding. */
  int old = index_layout_old(a->db);
  if (on == 0) {
    sqlite3_int64 n = 0;
    if (from) aud_add(a, "index", 0, 0, 0, "index_from_tx is set but the index is off");
    rc = sqlite3_prepare_v2(a->db,
                            old ? "SELECT (SELECT count(*) FROM main._immu_index) + (SELECT count(*) FROM main._immu_tx"
                                  " WHERE index_root IS NOT NULL)"
                                : "SELECT (SELECT count(*) FROM main._immu_index) + (SELECT count(*) FROM"
                                  " main._immu_index_deep) + (SELECT count(*) FROM main._immu_tx"
                                  " WHERE index_root IS NOT NULL)",
                            -1, &tx, 0);
    if (rc == SQLITE_OK && sqlite3_step(tx) == SQLITE_ROW) n = sqlite3_column_int64(tx, 0);
    sqlite3_finalize(tx);
    if (rc != SQLITE_OK) return rc;
    if (n) aud_add(a, "index", 0, 0, 0, "index is off but _immu_index, _immu_index_deep or index_root holds data");
    return SQLITE_OK;
  }
  if (on != 1 || from < 1) {
    aud_add(a, "index", 0, 0, 0, "_immu_meta index is not 1 or index_from_tx is not a positive integer");
    return SQLITE_OK;
  }
  if (old) {
    aud_add(a, "index", 0, 0, 0, "the index tables have the layout of an older development build (one row per node),"
                                 " which this build does not read; the index was not checked");
    return SQLITE_OK;
  }
  rc = sqlite3_prepare_v2(a->db, "SELECT tx_id, index_root, alh IS NOT NULL FROM main._immu_tx ORDER BY tx_id", -1, &tx, 0);
  if (rc == SQLITE_OK)
    rc = sqlite3_prepare_v2(a->db, "SELECT tx_id, key, md, hvalue FROM main._immu_entries ORDER BY tx_id, key", -1, &en, 0);
  if (rc != SQLITE_OK) goto out;
  erc = sqlite3_step(en);
  while ((rc = sqlite3_step(tx)) == SQLITE_ROW) {
    sqlite3_int64 id = sqlite3_column_int64(tx, 0);
    int fin = sqlite3_column_int(tx, 2), has = sqlite3_column_type(tx, 1) != SQLITE_NULL;
    while (erc == SQLITE_ROW && sqlite3_column_int64(en, 0) <= id) {
      uint8_t k[IMMU_HASH_SIZE], lv[IMMU_HASH_SIZE], hv[IMMU_HASH_SIZE];
      memset(hv, 0, sizeof hv);
      if (sqlite3_column_bytes(en, 3) == IMMU_HASH_SIZE) memcpy(hv, sqlite3_column_blob(en, 3), IMMU_HASH_SIZE);
      immu_sha256(sqlite3_column_blob(en, 1), (size_t)sqlite3_column_bytes(en, 1), k);
      immu_index_leaf_value((uint64_t)sqlite3_column_int64(en, 0), hv, sqlite3_column_bytes(en, 2) == 1, lv);
      if (!aud_iset(&root, 0, k, lv)) {
        rc = SQLITE_NOMEM;
        goto out;
      }
      erc = sqlite3_step(en);
    }
    if (erc != SQLITE_ROW && erc != SQLITE_DONE) {
      rc = erc;
      goto out;
    }
    if (id < from) {
      if (has) aud_add(a, "index", 0, 0, id, "index_root set on a transaction before the index was enabled (tx %lld)", (long long)from);
      else if (!fin) aud_add(a, "index", 0, 0, id, "unfinalized transaction before the index was enabled");
      continue;
    }
    if (!fin) continue; /* its root is the current tree, compared below */
    aud_ihash(root);
    if (root) memcpy(r, root->hash, IMMU_HASH_SIZE);
    else memset(r, 0, sizeof r);
    if (!has) aud_add(a, "index", 0, 0, id, "finalized transaction without index_root after the index was enabled");
    else if (sqlite3_column_bytes(tx, 1) != IMMU_HASH_SIZE || memcmp(sqlite3_column_blob(tx, 1), r, IMMU_HASH_SIZE)) {
      if (nrep++ < AUD_TREE_CAP) aud_add(a, "index", 0, 0, id, "index_root differs from the root rebuilt from the entries");
    }
  }
  if (rc != SQLITE_DONE) goto out;
  if (nrep > AUD_TREE_CAP) aud_add(a, "index", 0, 0, 0, "and %lld more index_root findings", (long long)(nrep - AUD_TREE_CAP));
  aud_ihash(root);
  /* Final index rows against the rebuilt tree: every stored node is a node
     of the tree at a distinct place and equal to it, and there are as many
     as the tree has stored nodes, so the two sets are the same. */
  nrep = 0;
  if (!(ck = sqlite3_malloc(sizeof *ck))) {
    rc = SQLITE_NOMEM;
    goto out;
  }
  rc = sqlite3_prepare_v2(a->db, "SELECT id, data FROM main._immu_index", -1, &ix, 0);
  if (rc != SQLITE_OK) goto out;
  while ((rc = sqlite3_step(ix)) == SQLITE_ROW) {
    uint8_t bits[IMMU_HASH_SIZE];
    int g = 0;
    if (!idx_cid_decode(sqlite3_column_int64(ix, 0), &g, bits)) {
      if (nrep++ < AUD_TREE_CAP)
        aud_add(a, "index", 0, 0, 0, "_immu_index id %lld is not the id of a chunk", (long long)sqlite3_column_int64(ix, 0));
      continue;
    }
    aud_ichunk(a, root, g, bits, sqlite3_column_blob(ix, 1), sqlite3_column_bytes(ix, 1), ck, &rows, &nrep);
  }
  sqlite3_finalize(ix);
  ix = 0;
  if (rc != SQLITE_DONE) goto out;
  rc = sqlite3_prepare_v2(a->db, "SELECT path, data FROM main._immu_index_deep", -1, &ix, 0);
  if (rc != SQLITE_OK) goto out;
  while ((rc = sqlite3_step(ix)) == SQLITE_ROW) {
    uint8_t bits[IMMU_HASH_SIZE];
    int g = 0;
    if (!idx_cpath_decode(sqlite3_column_blob(ix, 0), sqlite3_column_bytes(ix, 0), &g, bits)) {
      if (nrep++ < AUD_TREE_CAP) aud_add(a, "index", 0, 0, 0, "_immu_index_deep path is not the path of a deep chunk");
      continue;
    }
    aud_ichunk(a, root, g, bits, sqlite3_column_blob(ix, 1), sqlite3_column_bytes(ix, 1), ck, &rows, &nrep);
  }
  if (rc != SQLITE_DONE) goto out;
  rc = SQLITE_OK;
  if (nrep > AUD_TREE_CAP) aud_add(a, "index", 0, 0, 0, "and %lld more index row findings", (long long)(nrep - AUD_TREE_CAP));
  if (rows != aud_icount(root, 0))
    aud_add(a, "index", 0, 0, 0, "the index rows store %lld nodes, the rebuilt tree has %lld to store", (long long)rows,
            (long long)aud_icount(root, 0));
out:
  sqlite3_finalize(tx);
  sqlite3_finalize(en);
  sqlite3_finalize(ix);
  sqlite3_free(ck);
  aud_ifree(root);
  return rc == SQLITE_DONE ? SQLITE_OK : rc;
}

static int aud_run(audit *a) {
  int rc, i;
  if ((rc = sqlite3_open(":memory:", &a->mem)) != SQLITE_OK) return rc;
  if ((rc = aud_meta(a)) != SQLITE_OK) return rc;
  if ((rc = aud_shadow(a)) != SQLITE_OK) return rc;
  if ((rc = aud_load_tables(a)) != SQLITE_OK) return rc;
  if ((rc = aud_chain(a)) != SQLITE_OK) return rc;
  if ((rc = aud_tree(a)) != SQLITE_OK) return rc;
  if ((rc = aud_states(a)) != SQLITE_OK) return rc;
  if ((rc = aud_index(a)) != SQLITE_OK) return rc;
  for (i = 0; i < a->ntables; i++) {
    ins_table *t = &a->tables[i];
    int missing = 0;
    if (a->filter_id && t->table_id != a->filter_id) continue;
    aud_catalog_rows(a, t, i + 1);
    if (t->disabled_tx) continue;
    if ((rc = aud_schema(a, t, &missing)) != SQLITE_OK) return rc;
    if (missing) continue;
    if ((rc = aud_triggers(a, t)) != SQLITE_OK) return rc;
    if ((rc = aud_backfill(a, t)) != SQLITE_OK) return rc;
    if ((rc = aud_rows(a, t)) != SQLITE_OK) return rc;
  }
  if ((rc = aud_catalog_entries(a)) != SQLITE_OK) return rc;
  return a->oom ? SQLITE_NOMEM : SQLITE_OK;
}

static void aud_free(audit *a, int keep_findings) {
  int i;
  if (!keep_findings) {
    for (i = 0; i < a->nf; i++) {
      sqlite3_free(a->f[i].table);
      sqlite3_free(a->f[i].pk);
      sqlite3_free(a->f[i].detail);
    }
    sqlite3_free(a->f);
    a->f = 0;
    a->nf = 0;
  }
  for (i = 0; i < a->ntables; i++) ins_table_free(&a->tables[i]);
  sqlite3_free(a->tables);
  sqlite3_free(a->ids);
  sqlite3_free(a->ref);
  sqlite3_free(a->final);
  sqlite3_free(a->db_name);
  if (a->mem) sqlite3_close(a->mem);
  a->tables = 0;
  a->ntables = 0;
  a->ids = 0;
  a->ref = 0;
  a->final = 0;
  a->db_name = 0;
  a->mem = 0;
}

typedef struct {
  sqlite3_vtab base;
  sqlite3 *db;
  immu_conn *cs;
} aud_vtab;

typedef struct {
  sqlite3_vtab_cursor base;
  aud_finding *f;
  int n, pos;
  sqlite3_value *arg;
} aud_cursor;

static int aud_connect(sqlite3 *db, void *aux, int argc, const char *const *argv, sqlite3_vtab **pp, char **err) {
  aud_vtab *v;
  int rc;
  (void)argc;
  (void)argv;
  (void)err;
  rc = sqlite3_declare_vtab(db, "CREATE TABLE x(\"check\" TEXT, table_name TEXT, pk TEXT, tx_id INTEGER, detail TEXT,"
                                " tbl HIDDEN)");
  if (rc != SQLITE_OK) return rc;
  v = sqlite3_malloc(sizeof *v);
  if (!v) return SQLITE_NOMEM;
  memset(v, 0, sizeof *v);
  v->db = db;
  v->cs = aux;
  *pp = &v->base;
  return SQLITE_OK;
}

static int aud_best_index(sqlite3_vtab *p, sqlite3_index_info *info) {
  (void)p;
  return ins_best_index_args(info, AUD_COL_TBL, 1, 1e6, 1e6, 0);
}

static int aud_open(sqlite3_vtab *p, sqlite3_vtab_cursor **pc) {
  aud_cursor *c = sqlite3_malloc(sizeof *c);
  (void)p;
  if (!c) return SQLITE_NOMEM;
  memset(c, 0, sizeof *c);
  *pc = &c->base;
  return SQLITE_OK;
}

static void aud_cursor_reset(aud_cursor *c) {
  int i;
  for (i = 0; i < c->n; i++) {
    sqlite3_free(c->f[i].table);
    sqlite3_free(c->f[i].pk);
    sqlite3_free(c->f[i].detail);
  }
  sqlite3_free(c->f);
  c->f = 0;
  c->n = c->pos = 0;
  sqlite3_value_free(c->arg);
  c->arg = 0;
}

static int aud_close(sqlite3_vtab_cursor *pc) {
  aud_cursor_reset((aud_cursor *)pc);
  sqlite3_free(pc);
  return SQLITE_OK;
}

static int aud_filter(sqlite3_vtab_cursor *pc, int idxNum, const char *idxStr, int argc, sqlite3_value **argv) {
  aud_cursor *c = (aud_cursor *)pc;
  aud_vtab *vt = (aud_vtab *)pc->pVtab;
  audit a;
  int rc;
  (void)idxStr;
  aud_cursor_reset(c);
  memset(&a, 0, sizeof a);
  a.db = vt->db;
  a.cs = vt->cs;
  if (!ins_initialized(a.db)) {
    sqlite3_free(vt->base.zErrMsg);
    vt->base.zErrMsg = sqlite3_mprintf("immu: not initialized");
    return SQLITE_ERROR;
  }
  if ((idxNum & 1) && argc > 0 && sqlite3_value_type(argv[0]) != SQLITE_NULL) {
    sqlite3_stmt *st;
    c->arg = sqlite3_value_dup(argv[0]);
    rc = sqlite3_prepare_v2(a.db, "SELECT table_id FROM main._immu_tables WHERE name = lower(?1) AND disabled_tx IS NULL", -1,
                            &st, 0);
    if (rc != SQLITE_OK) return rc;
    sqlite3_bind_value(st, 1, argv[0]);
    if (sqlite3_step(st) == SQLITE_ROW) a.filter_id = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    if (!a.filter_id) {
      sqlite3_free(vt->base.zErrMsg);
      vt->base.zErrMsg = sqlite3_mprintf("immu: immu_audit: %s is not a ledgered table", sqlite3_value_text(argv[0]));
      return SQLITE_ERROR;
    }
  }
  rc = aud_run(&a);
  if (rc != SQLITE_OK) {
    sqlite3_free(vt->base.zErrMsg);
    vt->base.zErrMsg = rc == SQLITE_NOMEM ? 0 : sqlite3_mprintf("immu: immu_audit: %s", sqlite3_errmsg(a.db));
    aud_free(&a, 0);
    return rc;
  }
  c->f = a.f;
  c->n = a.nf;
  aud_free(&a, 1);
  return SQLITE_OK;
}

static int aud_next(sqlite3_vtab_cursor *pc) {
  ((aud_cursor *)pc)->pos++;
  return SQLITE_OK;
}

static int aud_eof(sqlite3_vtab_cursor *pc) {
  aud_cursor *c = (aud_cursor *)pc;
  return c->pos >= c->n;
}

static int aud_column(sqlite3_vtab_cursor *pc, sqlite3_context *ctx, int i) {
  aud_cursor *c = (aud_cursor *)pc;
  const aud_finding *f = &c->f[c->pos];
  const char *s = 0;
  switch (i) {
    case 0: s = f->check; break;
    case 1: s = f->table; break;
    case 2: s = f->pk; break;
    case 3:
      if (f->tx) sqlite3_result_int64(ctx, f->tx);
      else sqlite3_result_null(ctx);
      return SQLITE_OK;
    case 4: s = f->detail; break;
    default: /* tbl: the argument, or the finding's table so that any other filter on it is truthful */
      if (c->arg) sqlite3_result_value(ctx, c->arg);
      else if (f->table) sqlite3_result_text(ctx, f->table, -1, SQLITE_TRANSIENT);
      else sqlite3_result_null(ctx);
      return SQLITE_OK;
  }
  if (s) sqlite3_result_text(ctx, s, -1, SQLITE_TRANSIENT);
  else sqlite3_result_null(ctx);
  return SQLITE_OK;
}

static sqlite3_module aud_module = {
    .xConnect = aud_connect,
    .xBestIndex = aud_best_index,
    .xDisconnect = ins_disconnect,
    .xDestroy = ins_disconnect,
    .xOpen = aud_open,
    .xClose = aud_close,
    .xFilter = aud_filter,
    .xNext = aud_next,
    .xEof = aud_eof,
    .xColumn = aud_column,
    .xRowid = ins_cursor_rowid,
    /* xCreate 0: eponymous-only. Members not named stay 0; designated
       initializers also compile against older sqlite3.h (3.37 has fewer
       sqlite3_module members). */
};

/* ---- immu_check (decisions phase5.md §6) -------------------------------------
   One row per problem that keeps this connection or file from working as
   intended, each with a fix: "check, status ('error' or 'warn'), table_name,
   detail, fix". No rows = ready. Read-only and DIRECTONLY. */

enum { CHK_COL_CHECK, CHK_COL_STATUS, CHK_COL_TABLE, CHK_COL_DETAIL, CHK_COL_FIX };

typedef struct {
  sqlite3_vtab base;
  sqlite3 *db;
  immu_conn *cs;
} chk_vtab;

typedef struct {
  sqlite3_vtab_cursor base;
  check_list cl;
  int pos;
} chk_cursor;

static int chk_connect(sqlite3 *db, void *aux, int argc, const char *const *argv, sqlite3_vtab **pp, char **err) {
  chk_vtab *v;
  int rc;
  (void)argc;
  (void)argv;
  (void)err;
  rc = sqlite3_declare_vtab(db, "CREATE TABLE x(\"check\" TEXT, status TEXT, table_name TEXT, detail TEXT, fix TEXT)");
  if (rc != SQLITE_OK) return rc;
  sqlite3_vtab_config(db, SQLITE_VTAB_DIRECTONLY);
  v = sqlite3_malloc(sizeof *v);
  if (!v) return SQLITE_NOMEM;
  memset(v, 0, sizeof *v);
  v->db = db;
  v->cs = aux;
  *pp = &v->base;
  return SQLITE_OK;
}

static int chk_best_index(sqlite3_vtab *p, sqlite3_index_info *info) {
  (void)p;
  info->estimatedCost = 1e4;
  return SQLITE_OK;
}

static int chk_open(sqlite3_vtab *p, sqlite3_vtab_cursor **pc) {
  chk_cursor *c = sqlite3_malloc(sizeof *c);
  (void)p;
  if (!c) return SQLITE_NOMEM;
  memset(c, 0, sizeof *c);
  *pc = &c->base;
  return SQLITE_OK;
}

static int chk_close(sqlite3_vtab_cursor *pc) {
  chk_cursor *c = (chk_cursor *)pc;
  cl_free(&c->cl);
  sqlite3_free(c);
  return SQLITE_OK;
}

static sqlite3_int64 chk_int(sqlite3 *db, const char *sql, sqlite3_int64 dflt) {
  sqlite3_int64 v = dflt;
  if (query_int_dyn(db, &v, sql) != SQLITE_ROW) v = dflt;
  return v;
}

/* Lower-case sql with runs of white space folded to one space. */
static char *chk_norm(const char *sql) {
  size_t n = strlen(sql), i, o = 0;
  char *r = sqlite3_malloc64(n + 3);
  if (!r) return 0;
  r[o++] = ' ';
  for (i = 0; i < n; i++) {
    char ch = sql[i];
    if (ch == '\n' || ch == '\t' || ch == '\r') ch = ' ';
    if (ch == ' ' && r[o - 1] == ' ') continue;
    r[o++] = (char)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
  }
  r[o++] = ' ';
  r[o] = 0;
  return r;
}

/* A host trigger that fires on any UPDATE of its table (no UPDATE OF list,
   no WHEN) and updates that same table recurses once recursive_triggers is
   on (phase5.md E9). A heuristic over the trigger text. */
static int chk_host_trigger_risky(const char *sql, const char *tbl) {
  char *n = chk_norm(sql), *lt = chk_norm(tbl), *body;
  int risky = 0, k;
  if (n && lt && (body = strstr(n, " begin ")) != 0) {
    lt[strlen(lt) - 1] = 0; /* lt = " name" */
    *body = 0;              /* n = the header up to BEGIN */
    if (strstr(n, " update on ") && !strstr(n, " update of ") && !strstr(n, " when ")) {
      *body = ' ';
      for (k = 0; k < 3 && !risky; k++) {
        char *pat = sqlite3_mprintf(k == 0 ? " update%s " : k == 1 ? " update \"%s\" " : " update main.%s ", k ? lt + 1 : lt);
        if (pat && strstr(body, pat)) risky = 1;
        sqlite3_free(pat);
      }
    }
  }
  sqlite3_free(n);
  sqlite3_free(lt);
  return risky;
}

static int chk_run(sqlite3 *db, immu_conn *cs, check_list *cl) {
  sqlite3_stmt *st;
  int rc;
  if (!ins_initialized(db)) {
    cl_add(cl, "not_initialized", "error", 0, sqlite3_mprintf("the file has no ledger"),
           sqlite3_mprintf("SELECT immu_init('<name>') (once per file; the name is part of every signed state)"));
    return cl->oom ? SQLITE_NOMEM : SQLITE_OK;
  }
  {
    sqlite3_int64 sync = chk_int(db, "SELECT synchronous FROM pragma_synchronous('main')", -1);
    if (sync != 2 && sync != 3)
      cl_add(cl, "synchronous", "error", 0,
             sqlite3_mprintf("PRAGMA synchronous is %lld; ledgered writes and publication need FULL (2) or EXTRA (3)",
                             (long long)sync),
             sqlite3_mprintf("PRAGMA synchronous = FULL"));
  }
  if (chk_int(db, "SELECT recursive_triggers FROM pragma_recursive_triggers", 0) != 1)
    cl_add(cl, "recursive_triggers", "error", 0,
           sqlite3_mprintf("PRAGMA recursive_triggers is off; ledgered writes fail (REPLACE could delete rows"
                           " without a trace)"),
           sqlite3_mprintf("PRAGMA recursive_triggers = ON"));
  if (chk_int(db, "SELECT value FROM main._immu_meta WHERE key = 'frozen'", 0) != 0) {
    char *reason = 0;
    if (sqlite3_prepare_v2(db, "SELECT value FROM main._immu_meta WHERE key = 'frozen_reason'", -1, &st, 0) ==
        SQLITE_OK) {
      if (sqlite3_step(st) == SQLITE_ROW) reason = sqlite3_mprintf("%s", sqlite3_column_text(st, 0));
      sqlite3_finalize(st);
    }
    cl_add(cl, "frozen", "error", 0,
           sqlite3_mprintf("the ledger is frozen: %s; ledgered writes and publication stop", reason ? reason : ""),
           sqlite3_mprintf("an operator resolves the divergence (immu-ship status), then SELECT"
                           " immu_unfreeze(tx_id, alh) with the exact immu_head()"));
    sqlite3_free(reason);
  }
  rc = struct_check(cs, cl);
  if (rc != SQLITE_OK) return rc;
  rc = sqlite3_prepare_v2(db,
                          "SELECT name FROM main._immu_tables WHERE disabled_tx IS NULL AND backfill_after IS NOT NULL"
                          " ORDER BY table_id",
                          -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  while (sqlite3_step(st) == SQLITE_ROW) {
    const char *t = (const char *)sqlite3_column_text(st, 0);
    cl_add(cl, "backfill_pending", "warn", t,
           sqlite3_mprintf("existing rows of %s are not all recorded yet (enabled with chunked backfill)", t),
           sqlite3_mprintf("SELECT immu_backfill('%q') in autocommit until it returns 0", t));
  }
  sqlite3_finalize(st);
  {
    uint8_t pub[IMMU_P256_PUBKEY_SIZE];
    if (pinned_key(cs, pub) == 1 && !cs->signer)
      cl_add(cl, "signer", "warn", 0,
             sqlite3_mprintf("a signer key is pinned and this connection has no signer: publication fails"),
             sqlite3_mprintf("immu_set_signer(db, ...) in C, or sign immu_state_digest(immu_state('unsigned')) with"
                             " your own library and call immu_attach_signature(state, signature, public_key)"));
  }
  /* Attached files that carry a ledger: this connection does not record them. */
  rc = sqlite3_prepare_v2(db, "SELECT name FROM pragma_database_list WHERE name NOT IN ('main', 'temp')", -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  while (sqlite3_step(st) == SQLITE_ROW) {
    const char *a = (const char *)sqlite3_column_text(st, 0);
    char *q = sqlite3_mprintf("SELECT count(*) FROM \"%w\".sqlite_schema WHERE name = '_immu_meta'", a);
    if (q && chk_int(db, q, 0) > 0)
      cl_add(cl, "attached_ledger", "warn", 0,
             sqlite3_mprintf("attached database %s has a ledger; writes to its ledgered tables through this"
                             " connection fail, and nothing is published for it",
                             a),
             sqlite3_mprintf("open that file as the main database of its own connection"));
    sqlite3_free(q);
  }
  sqlite3_finalize(st);
  /* Host triggers at risk under recursive_triggers. */
  rc = sqlite3_prepare_v2(db,
                          "SELECT name, tbl_name, sql FROM main.sqlite_schema WHERE type = 'trigger'"
                          " AND name NOT LIKE '\\_immu\\_%' ESCAPE '\\' ORDER BY name",
                          -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  while (sqlite3_step(st) == SQLITE_ROW) {
    const char *name = (const char *)sqlite3_column_text(st, 0), *tbl = (const char *)sqlite3_column_text(st, 1);
    const char *sql = (const char *)sqlite3_column_text(st, 2);
    if (name && tbl && sql && chk_host_trigger_risky(sql, tbl))
      cl_add(cl, "host_trigger", "warn", tbl,
             sqlite3_mprintf("trigger %s fires on every UPDATE of %s and updates %s itself; with recursive_triggers"
                             " on (required by the extension) it re-fires until \"too many levels of trigger"
                             " recursion\"",
                             name, tbl, tbl),
             sqlite3_mprintf("limit it to the columns it reacts to (AFTER UPDATE OF <columns> ON %s) or add a WHEN"
                             " guard",
                             tbl));
  }
  sqlite3_finalize(st);
  /* A trigger that ends a statement with RAISE(IGNORE) can skip or undo a change after it was recorded. */
  rc = sqlite3_prepare_v2(db,
                          "SELECT name, tbl_name FROM (SELECT name, tbl_name, sql FROM main.sqlite_schema WHERE type = 'trigger'"
                          " UNION ALL SELECT name, tbl_name, sql FROM temp.sqlite_schema WHERE type = 'trigger')"
                          " WHERE name NOT LIKE '\\_immu\\_%' ESCAPE '\\' AND sql LIKE '%raise%ignore%'"
                          " AND lower(tbl_name) IN (SELECT lower(name) FROM main._immu_tables WHERE disabled_tx IS NULL)"
                          " ORDER BY name",
                          -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  while (sqlite3_step(st) == SQLITE_ROW)
    cl_add(cl, "host_trigger", "warn", (const char *)sqlite3_column_text(st, 1),
           sqlite3_mprintf("trigger %s uses RAISE(IGNORE): a change it skips can stay out of the ledger, or be recorded"
                           " although it did not happen; immu_audit then reports the row",
                           (const char *)sqlite3_column_text(st, 0)),
           sqlite3_mprintf("use RAISE(ABORT, ...) so the statement fails, or filter in the application"));
  sqlite3_finalize(st);
  {
    int on = 1;
    sqlite3_db_config(db, SQLITE_DBCONFIG_ENABLE_TRIGGER, -1, &on);
    if (!on)
      cl_add(cl, "triggers_off", "error", 0, sqlite3_mprintf("triggers are switched off on this connection: no change is recorded"),
             sqlite3_mprintf("switch them on (SQLITE_DBCONFIG_ENABLE_TRIGGER, or .dbconfig enable_trigger on)"));
  }
  return cl->oom ? SQLITE_NOMEM : SQLITE_OK;
}

static int chk_filter(sqlite3_vtab_cursor *pc, int idxNum, const char *idxStr, int argc, sqlite3_value **argv) {
  chk_cursor *c = (chk_cursor *)pc;
  chk_vtab *vt = (chk_vtab *)pc->pVtab;
  int rc;
  (void)idxNum;
  (void)idxStr;
  (void)argc;
  (void)argv;
  cl_free(&c->cl);
  c->pos = 0;
  rc = chk_run(vt->db, vt->cs, &c->cl);
  if (rc != SQLITE_OK) {
    sqlite3_free(vt->base.zErrMsg);
    vt->base.zErrMsg = rc == SQLITE_NOMEM ? 0 : sqlite3_mprintf("immu: immu_check: %s", sqlite3_errmsg(vt->db));
  }
  return rc;
}

static int chk_next(sqlite3_vtab_cursor *pc) {
  ((chk_cursor *)pc)->pos++;
  return SQLITE_OK;
}

static int chk_eof(sqlite3_vtab_cursor *pc) {
  chk_cursor *c = (chk_cursor *)pc;
  return c->pos >= c->cl.n;
}

static int chk_column(sqlite3_vtab_cursor *pc, sqlite3_context *ctx, int i) {
  chk_cursor *c = (chk_cursor *)pc;
  const check_row *r = &c->cl.r[c->pos];
  const char *s = i == CHK_COL_CHECK    ? r->check
                  : i == CHK_COL_STATUS ? r->status
                  : i == CHK_COL_TABLE  ? r->table
                  : i == CHK_COL_DETAIL ? r->detail
                                        : r->fix;
  if (s) sqlite3_result_text(ctx, s, -1, SQLITE_TRANSIENT);
  else sqlite3_result_null(ctx);
  return SQLITE_OK;
}

static sqlite3_module chk_module = {
    .xConnect = chk_connect,
    .xBestIndex = chk_best_index,
    .xDisconnect = ins_disconnect,
    .xDestroy = ins_disconnect,
    .xOpen = chk_open,
    .xClose = chk_close,
    .xFilter = chk_filter,
    .xNext = chk_next,
    .xEof = chk_eof,
    .xColumn = chk_column,
    .xRowid = ins_cursor_rowid,
    /* xCreate 0: eponymous-only. */
};

static int inspect_register(sqlite3 *db, immu_conn *cs) {
  int rc;
  (void)db;
  rc = reg_module(cs, "immu_history", &hist_module);
  if (rc == SQLITE_OK) rc = reg_module(cs, "immu_audit", &aud_module);
  if (rc == SQLITE_OK) rc = reg_module(cs, "immu_check", &chk_module);
  return rc;
}

#else /* SQLITE_OMIT_VIRTUALTABLE: no table-valued functions */

static int inspect_register(sqlite3 *db, immu_conn *cs) {
  (void)db;
  (void)cs;
  return SQLITE_OK;
}

#endif
