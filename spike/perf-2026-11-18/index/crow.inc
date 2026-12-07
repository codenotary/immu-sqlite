/* SPDX-License-Identifier: AGPL-3.0-only */
/* perf-research prototype (not for src/): one row per chunk.
 *
 *   _immu_idx2 (id INTEGER PRIMARY KEY, data BLOB)
 *   id   = g << 56 | first C*g bits of K   (prototype: C*g <= 52)
 *   data = present bitmap, leaf bitmap (IDX_SLOTS/8 bytes each), then per
 *          stored pos ascending: hash (32), and for a leaf kh, lv (32 each).
 * With IDX_DERIVE only leaves (kh, lv; no hash) and the internal nodes of
 * the chunk's bottom level are stored; the inner internal nodes and leaf
 * hashes are recomputed when the chunk is read. The tree is unchanged. */
#define IDX_BM (IDX_SLOTS / 8 < 1 ? 1 : IDX_SLOTS / 8)

static int crow_pos(const uint8_t k[IMMU_HASH_SIZE], int depth) {
  int g = idx_gof(depth), i, pos = 1;
  for (i = g * IDX_CHUNK; i < depth; i++) pos = (pos << 1) | idx_bit(k, i);
  return pos;
}

static int crow_id(const uint8_t k[IMMU_HASH_SIZE], int g, sqlite3_int64 *id) {
  int i;
  sqlite3_uint64 v = 0;
  if (g * IDX_CHUNK > 52) return SQLITE_CORRUPT; /* prototype limit */
  for (i = 0; i < g * IDX_CHUNK; i++) v = (v << 1) | (sqlite3_uint64)idx_bit(k, i);
  *id = (sqlite3_int64)(((sqlite3_uint64)g << 56) | v);
  return SQLITE_OK;
}

static int crow_ensure(immu_conn *cs) {
#ifndef CROW_NOCACHE
  static sqlite3 *done;
  if (done == cs->db) return SQLITE_OK;
  done = cs->db;
#endif
  return sqlite3_exec(cs->db, "CREATE TABLE IF NOT EXISTS main._immu_idx2 (id INTEGER PRIMARY KEY, data BLOB NOT NULL)", 0, 0, 0);
}

static int crow_read(immu_conn *cs, int g, sqlite3_int64 id, idx_chunk *c) {
  sqlite3_stmt *st;
  int rc, pos;
  memset(c, 0, sizeof *c);
  c->g = g;
  c->id = id;
  if ((rc = crow_ensure(cs)) != SQLITE_OK) return rc;
  immu_idx_stat[2]++;
  rc = stmt_get(cs, "SELECT data FROM main._immu_idx2 WHERE id = ?1", &st);
  if (rc != SQLITE_OK) return rc;
  sqlite3_bind_int64(st, 1, id);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) {
    const unsigned char *d = sqlite3_column_blob(st, 0), *e;
    int n = sqlite3_column_bytes(st, 0);
    e = d + n;
    c->stored = 1;
    if (n < 2 * IDX_BM) rc = SQLITE_CORRUPT;
    else {
      const unsigned char *pm = d, *lm = d + IDX_BM, *q = d + 2 * IDX_BM;
      rc = SQLITE_DONE;
      for (pos = 1; pos < IDX_SLOTS; pos++) {
        idx_slot *s = &c->s[pos];
        if (!(pm[pos / 8] >> (pos % 8) & 1)) continue;
        s->have = 1;
        s->n.leaf = lm[pos / 8] >> (pos % 8) & 1;
#ifdef IDX_DERIVE
        if (s->n.leaf) {
          if (q + 64 > e) { rc = SQLITE_CORRUPT; break; }
          memcpy(s->n.kh, q, 32); memcpy(s->n.lv, q + 32, 32); q += 64;
          immu_index_leaf_hash(s->n.kh, s->n.lv, s->n.hash);
        } else {
          if (q + 32 > e) { rc = SQLITE_CORRUPT; break; }
          memcpy(s->n.hash, q, 32); q += 32;
        }
#else
        if (q + 32 + (s->n.leaf ? 64 : 0) > e) { rc = SQLITE_CORRUPT; break; }
        memcpy(s->n.hash, q, 32); q += 32;
        if (s->n.leaf) { memcpy(s->n.kh, q, 32); memcpy(s->n.lv, q + 32, 32); q += 64; }
#endif
      }
    }
  }
  stmt_put(cs, st);
  if (rc != SQLITE_DONE) return rc == SQLITE_ROW ? SQLITE_CORRUPT : rc;
#ifdef IDX_DERIVE
  { static const uint8_t zero[IMMU_HASH_SIZE] = {0};
    for (pos = IDX_SLOTS / 2 - 1; pos >= (g ? 2 : 1); pos--) {
      idx_slot *s = &c->s[pos], *l = &c->s[2 * pos], *r = &c->s[2 * pos + 1];
      if (s->have || !(l->have || r->have)) continue;
      s->have = 1; s->n.leaf = 0;
      immu_index_node_hash(l->have ? l->n.hash : zero, r->have ? r->n.hash : zero, s->n.hash);
    } }
#endif
  c->valid = 1;
  return SQLITE_OK;
}

static int crow_write(immu_conn *cs, idx_chunk *c) {
  unsigned char d[2 * IDX_BM + IDX_SLOTS * 96], *q = d + 2 * IDX_BM;
  sqlite3_stmt *st;
  int pos, rc;
  memset(d, 0, 2 * IDX_BM);
  for (pos = 1; pos < IDX_SLOTS; pos++) {
    idx_slot *s = &c->s[pos];
    if (!s->have) continue;
#ifdef IDX_DERIVE
    if (!s->n.leaf && pos < IDX_SLOTS / 2) continue; /* recomputed on read */
#endif
    d[pos / 8] |= (unsigned char)(1 << (pos % 8));
    if (s->n.leaf) d[IDX_BM + pos / 8] |= (unsigned char)(1 << (pos % 8));
#ifdef IDX_DERIVE
    if (s->n.leaf) { memcpy(q, s->n.kh, 32); memcpy(q + 32, s->n.lv, 32); q += 64; }
    else { memcpy(q, s->n.hash, 32); q += 32; }
#else
    memcpy(q, s->n.hash, 32); q += 32;
    if (s->n.leaf) { memcpy(q, s->n.kh, 32); memcpy(q + 32, s->n.lv, 32); q += 64; }
#endif
  }
  immu_idx_stat[6]++;
  immu_idx_stat[c->stored ? 4 : 3]++;
  rc = stmt_get(cs, c->stored ? "UPDATE OR IGNORE main._immu_idx2 SET data = ?2 WHERE id = ?1"
                              : "INSERT OR IGNORE INTO main._immu_idx2 (id, data) VALUES (?1, ?2)", &st);
  if (rc != SQLITE_OK) return rc;
  sqlite3_bind_int64(st, 1, c->id);
  sqlite3_bind_blob(st, 2, d, (int)(q - d), SQLITE_STATIC);
  rc = sqlite3_step(st);
  stmt_put(cs, st);
  if (rc != SQLITE_DONE) return rc;
  if (sqlite3_changes64(cs->db) != 1) return SQLITE_CORRUPT;
  c->stored = 1;
  c->dirty = 0;
  return SQLITE_OK;
}

/* The flush's cached chunk at level g for key k (writes out a dirty chunk it replaces). */
static int crow_at(immu_conn *cs, struct idx_state *x, const uint8_t k[IMMU_HASH_SIZE], int depth, idx_chunk **out) {
  int g = idx_gof(depth), rc;
  sqlite3_int64 id;
  idx_chunk *c = &x->chunk[g];
  if ((rc = crow_id(k, g, &id)) != SQLITE_OK) return rc;
  if (!c->valid || c->id != id) {
    if (c->valid && c->dirty && (rc = crow_write(cs, c)) != SQLITE_OK) return rc;
    if ((rc = crow_read(cs, g, id, c)) != SQLITE_OK) return rc;
  }
  *out = c;
  return SQLITE_OK;
}

static int idx_load(immu_conn *cs, struct idx_state *x, const uint8_t k[IMMU_HASH_SIZE], int depth, idx_slot *out) {
  idx_chunk *c;
  int rc = crow_at(cs, x, k, depth, &c);
  if (rc != SQLITE_OK) return rc;
  *out = c->s[crow_pos(k, depth)];
  return SQLITE_OK;
}

static int idx_wflush(immu_conn *cs, struct idx_state *x) {
  int g, rc;
  for (g = 0; g <= IDX_MAX_G; g++)
    if (x->chunk[g].valid && x->chunk[g].dirty && (rc = crow_write(cs, &x->chunk[g])) != SQLITE_OK) return rc;
  x->nw = 0;
  return SQLITE_OK;
}

static int idx_put(immu_conn *cs, struct idx_state *x, const uint8_t k[IMMU_HASH_SIZE], int depth,
                   const uint8_t hash[IMMU_HASH_SIZE], const uint8_t *kh, const uint8_t *lv, int exists) {
  idx_chunk *c;
  idx_slot *s;
  int rc = crow_at(cs, x, k, depth, &c);
  (void)exists;
  if (rc != SQLITE_OK) return rc;
  s = &c->s[crow_pos(k, depth)];
  s->have = 1;
  s->n.leaf = kh != 0;
  memcpy(s->n.hash, hash, IMMU_HASH_SIZE);
  if (kh) { memcpy(s->n.kh, kh, IMMU_HASH_SIZE); memcpy(s->n.lv, lv, IMMU_HASH_SIZE); }
  c->dirty = 1;
  return SQLITE_OK;
}

static int idx_get(immu_conn *cs, const uint8_t k[IMMU_HASH_SIZE], int depth, int flip, idx_node *n) {
  static idx_chunk c; /* prototype: single-threaded */
  uint8_t kk[IMMU_HASH_SIZE];
  sqlite3_int64 id;
  int rc, pos;
  memcpy(kk, k, IMMU_HASH_SIZE);
  if (flip) kk[(depth - 1) / 8] ^= (uint8_t)(0x80 >> ((depth - 1) % 8));
  if ((rc = crow_id(kk, idx_gof(depth), &id)) != SQLITE_OK) return rc;
  if ((rc = crow_read(cs, idx_gof(depth), id, &c)) != SQLITE_OK) return rc;
  pos = crow_pos(kk, depth);
  if (!c.s[pos].have) return SQLITE_DONE;
  *n = c.s[pos].n;
  return SQLITE_ROW;
}
