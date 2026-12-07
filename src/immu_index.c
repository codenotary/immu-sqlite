/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Current-value index (plan, "Current-value index"; decisions
 * docs/decisions/phase3-4.md §5, §6, §7; storage changed in Phase 4b,
 * docs/plan-changes.md). Included by immu.c after the transaction tree
 * helpers, so the statement cache and buffers are visible.
 *
 * A compact sparse Merkle tree over K = sha256(immudb key). A leaf sits at
 * the shallowest depth where its subtree holds no other key; an internal
 * node has two non-empty children or one internal child. Hashing is in
 * immu_verify.c (immu_index_leaf_value, _leaf_hash, _node_hash) so the
 * producer and the verifier share one definition; the tests recompute it
 * independently. The tree (roots, hashes, proofs) does not depend on how it
 * is stored.
 *
 * Storage, one row per chunk (plan-changes 50): the levels are cut into
 * chunks of IDX_CHUNK levels (depths 0..C in chunk level 0, then C+1..2C,
 * 2C+1..3C, ...). A chunk is named by its level g (0 for depth 0, else
 * (depth - 1) / C) and the first C*g bits of K, and it is one row:
 *
 *   _immu_index      (id INTEGER PRIMARY KEY, data BLOB)   C*g <= 56 bits
 *   _immu_index_deep (path BLOB PRIMARY KEY, data BLOB)    deeper chunks
 *
 *   id   = g << 56 | the first C*g bits of K as an integer
 *   path = g (1 byte) || the first C*g bits of K (unused bits 0)
 *
 * Two keys share 56 bits only in constructed input or with far more than
 * 2^27 keys, so in practice every chunk is in _immu_index, a rowid table
 * whose rows of up to 4 KiB stay on one page. The deep table keeps the
 * layout complete for any key set.
 *
 * Within a chunk a node has pos = 1 followed by the depth - C*g bits of its
 * prefix below the chunk's (a heap index, 1..2^(C+1)-1; pos 1 is the root
 * and exists in level 0 only). A node and its sibling are in the same
 * chunk. The row's data is
 *
 *   present bitmap || leaf bitmap      IDX_SLOTS / 8 bytes each, bit pos
 *   then per present pos, ascending:   a leaf's key_hash || leaf_value
 *                                      (64 bytes), or the hash (32 bytes) of
 *                                      an internal node of the bottom level
 *
 * Only what cannot be derived is stored: the leaves, and the internal nodes
 * of the chunk's bottom level (their children are in other chunks). Leaf
 * hashes and the internal nodes above the bottom level are recomputed when
 * the chunk is read. A path from the root to a leaf at depth d touches
 * 1 + (d-1)/C rows, and a change rewrites those rows and nothing else.
 *
 * Maintained in the write path: put_entry() calls index_update() after the
 * entry upsert, so every node change is part of the same SQLite statement
 * and transaction as the row. ROLLBACK and savepoints undo it; the tree in a
 * committed snapshot is the tree after the last committed transaction.
 * Finalizing a transaction (on the first change of the next one, before that
 * change touches the tree) copies the current root into _immu_tx.index_root.
 *
 * Batching: index_update() queues (K, leaf value); the queue is applied by
 * index_flush() in one pass over the sorted keys, which reads and writes the
 * shared upper part of the paths once and each node at most once. A single
 * row change flushes at once (end of put_entry). Callers that record many
 * entries in one SQL function call (backfill, immu_index_enable) open a batch
 * with index_batch_begin() and flush at index_batch_end(), still inside the
 * same statement, so nothing outside ever sees a tree that lags its entries.
 * The same key queued twice is applied once, with its last value. A flush
 * keeps one chunk per level in memory, changes it there and writes each
 * changed chunk once; that cache lives only for the flush.
 *
 * Decoded chunks across flushes (plan-changes 55): reading a chunk decodes
 * its row and recomputes its internal hashes (idx_derive), about 120 SHA-256
 * per chunk. The chunks of levels 0..IDX_CACHE_G (the root chunk and the 64
 * below it) are read by almost every flush, so the connection keeps their
 * last row data and decoded nodes. A read uses them only if the row it just
 * read is byte for byte the kept data: the same bytes decode to the same
 * nodes, so neither a rollback nor another connection's write can make the
 * cache wrong, only miss. A chunk written by a flush is kept with the nodes
 * the flush computed; -DIMMU_IDX_CACHE_CHECK decodes on every hit as well
 * and fails with SQLITE_CORRUPT if they differ (make index-cachecheck).
 *
 * Never removes a leaf: an immudb delete is an entry, a deleted key stays in
 * the tree with its deleted flag set.
 */

#include <stdlib.h> /* qsort */

/* Defined later in immu.c (protobuf encoder). */
static void pb_uint(buf *b, int field, uint64_t v);
static void pb_len(buf *b, int field, const void *p, size_t n);
static void pb_bytes(buf *b, int field, const void *p, size_t n);

#define IDX_MAX_DEPTH 256
#ifndef IDX_CHUNK
#define IDX_CHUNK 6 /* levels per storage chunk, 2..7 (pos must fit a byte) */
#endif
#define IDX_SLOTS (1 << (IDX_CHUNK + 1))                  /* pos 1..IDX_SLOTS-1 */
#define IDX_BM (IDX_SLOTS / 8)                            /* bytes per bitmap */
#define IDX_MAX_G ((IDX_MAX_DEPTH - 1) / IDX_CHUNK)         /* chunk level of depth 256 */
#define IDX_PATH_MAX (1 + (IDX_MAX_G * IDX_CHUNK + 7) / 8)  /* longest chunk path */
#define IDX_ID_BITS 56                                    /* prefix bits that fit an id */
#define IDX_DATA_MAX (2 * IDX_BM + IDX_SLOTS * 64)          /* more than any chunk's data */
#define IDX_QUEUE_MAX 65536 /* queued changes before an automatic flush */
#ifndef IDX_CACHE_G
#define IDX_CACHE_G 1 /* chunk levels kept decoded between flushes: 0..IDX_CACHE_G */
#endif
#define IDX_CACHE_N (((1 << (IDX_CACHE_G * IDX_CHUNK + IDX_CHUNK)) - 1) / ((1 << IDX_CHUNK) - 1)) /* chunks in those levels */

typedef struct {
  uint8_t hash[IMMU_HASH_SIZE];
  int leaf;
  uint8_t kh[IMMU_HASH_SIZE], lv[IMMU_HASH_SIZE];
} idx_node;

typedef struct {
  int have;   /* 0 absent, 1 present */
  idx_node n;
} idx_slot;

/* One chunk in memory: every node of it by pos, derived ones included. */
typedef struct {
  int valid;  /* holds the chunk named by path */
  int stored; /* its row exists */
  int dirty;  /* changed since it was read */
  int g, plen;
  uint8_t path[IDX_PATH_MAX];
  idx_slot s[IDX_SLOTS];
} idx_chunk;

static int idx_bit(const uint8_t k[IMMU_HASH_SIZE], int i) { return (k[i / 8] >> (7 - i % 8)) & 1; }

static int idx_gof(int depth) { return depth == 0 ? 0 : (depth - 1) / IDX_CHUNK; }

/* pos of the node at depth on k's path, within its chunk. */
static int idx_pos(const uint8_t k[IMMU_HASH_SIZE], int depth) {
  int i, pos = 1;
  for (i = idx_gof(depth) * IDX_CHUNK; i < depth; i++) pos = (pos << 1) | idx_bit(k, i);
  return pos;
}

/* Path of the chunk at level g on k's path. Returns its length. */
static int idx_cpath(const uint8_t k[IMMU_HASH_SIZE], int g, uint8_t p[IDX_PATH_MAX]) {
  int pb = g * IDX_CHUNK, n = (pb + 7) / 8;
  p[0] = (uint8_t)g;
  if (n) {
    memcpy(p + 1, k, (size_t)n);
    if (pb % 8) p[n] &= (uint8_t)(0xff << (8 - pb % 8));
  }
  return n + 1;
}

/* 1 and *id if the chunk with this path is stored by id (_immu_index), 0 if
   it is a deep chunk (_immu_index_deep). */
static int idx_cid(const uint8_t *p, sqlite3_int64 *id) {
  int g = p[0], pb = g * IDX_CHUNK, i;
  sqlite3_uint64 v = 0;
  if (pb > IDX_ID_BITS) return 0;
  for (i = 0; i < pb; i++) v = (v << 1) | (sqlite3_uint64)idx_bit(p + 1, i);
  *id = (sqlite3_int64)(((sqlite3_uint64)g << IDX_ID_BITS) | v);
  return 1;
}

#ifndef SQLITE_OMIT_VIRTUALTABLE /* used by immu_audit only */
/* Inverses for immu_audit: the chunk level and the chunk's prefix bits (rest
   0) from an id or a deep path. 0 if it is not the canonical name of a chunk
   of that table. */
static int idx_cid_decode(sqlite3_int64 id, int *g, uint8_t bits[IMMU_HASH_SIZE]) {
  sqlite3_uint64 v;
  int pb, i;
  if (id < 0) return 0;
  *g = (int)(id >> IDX_ID_BITS);
  pb = *g * IDX_CHUNK;
  if (pb > IDX_ID_BITS) return 0;
  v = (sqlite3_uint64)id & (((sqlite3_uint64)1 << IDX_ID_BITS) - 1);
  if (pb < IDX_ID_BITS && (v >> pb)) return 0;
  memset(bits, 0, IMMU_HASH_SIZE);
  for (i = 0; i < pb; i++)
    if ((v >> (pb - 1 - i)) & 1) bits[i / 8] |= (uint8_t)(0x80 >> (i % 8));
  return 1;
}

static int idx_cpath_decode(const unsigned char *p, int len, int *g, uint8_t bits[IMMU_HASH_SIZE]) {
  int pb, n;
  if (len < 1) return 0;
  *g = p[0];
  pb = *g * IDX_CHUNK;
  n = (pb + 7) / 8;
  if (*g > IDX_MAX_G || pb <= IDX_ID_BITS || len != n + 1) return 0;
  if (pb % 8 && (p[n] & (0xff >> (pb % 8)))) return 0;
  memset(bits, 0, IMMU_HASH_SIZE);
  memcpy(bits, p + 1, (size_t)n);
  return 1;
}
#endif

/* Decode a row's data into c->s: the stored nodes only (leaves with their
   hash, bottom-level internal nodes). Strict: anything that idx_encode
   would not write is SQLITE_CORRUPT. */
static int idx_decode(int g, const unsigned char *d, int n, idx_chunk *c) {
  const unsigned char *q = d + 2 * IDX_BM, *e = d + n;
  int pos, first = g ? 2 : 1, depth_left = IDX_MAX_DEPTH - g * IDX_CHUNK; /* levels below the chunk's prefix */
  memset(c->s, 0, sizeof c->s);
  if (n < 2 * IDX_BM || !d) return SQLITE_CORRUPT;
  for (pos = 0; pos < IDX_SLOTS; pos++) {
    int have = (d[pos / 8] >> (pos % 8)) & 1, leaf = (d[IDX_BM + pos / 8] >> (pos % 8)) & 1, r;
    idx_slot *s = &c->s[pos];
    if (!have) {
      if (leaf) return SQLITE_CORRUPT;
      continue;
    }
    if (pos < first || (!leaf && pos < IDX_SLOTS / 2)) return SQLITE_CORRUPT;
    for (r = 0; (pos >> (r + 1)) != 0; r++) {
    }
    if (r > depth_left) return SQLITE_CORRUPT; /* deeper than 256 */
    s->have = 1;
    s->n.leaf = leaf;
    if (leaf) {
      if (e - q < 2 * IMMU_HASH_SIZE) return SQLITE_CORRUPT;
      memcpy(s->n.kh, q, IMMU_HASH_SIZE);
      memcpy(s->n.lv, q + IMMU_HASH_SIZE, IMMU_HASH_SIZE);
      q += 2 * IMMU_HASH_SIZE;
      immu_index_leaf_hash(s->n.kh, s->n.lv, s->n.hash);
    } else {
      if (e - q < IMMU_HASH_SIZE) return SQLITE_CORRUPT;
      memcpy(s->n.hash, q, IMMU_HASH_SIZE);
      q += IMMU_HASH_SIZE;
    }
  }
  return q == e ? SQLITE_OK : SQLITE_CORRUPT;
}

/* Recompute the internal nodes above the bottom level from their children. */
static int idx_derive(int g, idx_chunk *c) {
  static const uint8_t zero[IMMU_HASH_SIZE] = {0};
  int pos;
  for (pos = IDX_SLOTS / 2 - 1; pos >= (g ? 2 : 1); pos--) {
    idx_slot *s = &c->s[pos], *l = &c->s[2 * pos], *r = &c->s[2 * pos + 1];
    if (!l->have && !r->have) continue;
    if (s->have) return SQLITE_CORRUPT; /* a leaf with nodes below it */
    s->have = 1;
    s->n.leaf = 0;
    immu_index_node_hash(l->have ? l->n.hash : zero, r->have ? r->n.hash : zero, s->n.hash);
  }
  return SQLITE_OK;
}

/* A chunk's row data. Returns its length. */
static int idx_encode(const idx_chunk *c, unsigned char d[IDX_DATA_MAX]) {
  unsigned char *q = d + 2 * IDX_BM;
  int pos;
  memset(d, 0, 2 * IDX_BM);
  for (pos = 1; pos < IDX_SLOTS; pos++) {
    const idx_slot *s = &c->s[pos];
    if (!s->have || (!s->n.leaf && pos < IDX_SLOTS / 2)) continue; /* absent, or derived on read */
    d[pos / 8] |= (unsigned char)(1 << (pos % 8));
    if (s->n.leaf) {
      d[IDX_BM + pos / 8] |= (unsigned char)(1 << (pos % 8));
      memcpy(q, s->n.kh, IMMU_HASH_SIZE);
      memcpy(q + IMMU_HASH_SIZE, s->n.lv, IMMU_HASH_SIZE);
      q += 2 * IMMU_HASH_SIZE;
    } else {
      memcpy(q, s->n.hash, IMMU_HASH_SIZE);
      q += IMMU_HASH_SIZE;
    }
  }
  return (int)(q - d);
}

/* One kept chunk (see "Decoded chunks across flushes" above). */
typedef struct {
  int len, cap;     /* len 0 = nothing kept */
  unsigned char *d; /* the row data as last read or written */
  idx_slot s[IDX_SLOTS];
} idx_kept;

static idx_kept *idx_kept_of(immu_conn *cs, int g, sqlite3_int64 id);

#ifdef IMMU_IDX_CACHE_CHECK
static long idx_cache_hits; /* hits checked, for the test's report */

/* Same nodes, as far as the tree uses them. */
static int idx_slots_equal(const idx_slot *a, const idx_slot *b) {
  int pos;
  for (pos = 0; pos < IDX_SLOTS; pos++) {
    if (a[pos].have != b[pos].have) return 0;
    if (!a[pos].have) continue;
    if (a[pos].n.leaf != b[pos].n.leaf || memcmp(a[pos].n.hash, b[pos].n.hash, IMMU_HASH_SIZE)) return 0;
    if (a[pos].n.leaf && (memcmp(a[pos].n.kh, b[pos].n.kh, IMMU_HASH_SIZE) || memcmp(a[pos].n.lv, b[pos].n.lv, IMMU_HASH_SIZE)))
      return 0;
  }
  return 1;
}
#endif

/* Keep row data d (n bytes) and nodes s for a chunk. Best effort: without
   memory nothing is kept. */
static void idx_keep(idx_kept *e, const unsigned char *d, int n, const idx_slot *s) {
  if (!e) return;
  if (n > e->cap) {
    unsigned char *p = sqlite3_realloc(e->d, n);
    if (!p) {
      e->len = 0;
      return;
    }
    e->d = p;
    e->cap = n;
  }
  memcpy(e->d, d, (size_t)n);
  memcpy(e->s, s, sizeof e->s);
  e->len = n;
}

/* The SQL literals' addresses are the statement cache keys. */
static const char idx_sel[] = "SELECT data FROM main._immu_index WHERE id = ?1",
                  idx_sel_deep[] = "SELECT data FROM main._immu_index_deep WHERE path = ?1";

/* Read the chunk at level g on k's path into c (empty if it has no row). */
static int idx_chunk_read(immu_conn *cs, const uint8_t k[IMMU_HASH_SIZE], int g, idx_chunk *c) {
  sqlite3_stmt *st;
  sqlite3_int64 id = 0;
  int rc, byid;
  c->valid = c->stored = c->dirty = 0;
  c->g = g;
  c->plen = idx_cpath(k, g, c->path);
  byid = idx_cid(c->path, &id);
  rc = stmt_get(cs, byid ? idx_sel : idx_sel_deep, &st);
  if (rc != SQLITE_OK) return rc;
  if (byid) sqlite3_bind_int64(st, 1, id);
  else sqlite3_bind_blob(st, 1, c->path, c->plen, SQLITE_STATIC);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) {
    const unsigned char *d = sqlite3_column_blob(st, 0);
    int n = sqlite3_column_bytes(st, 0);
    idx_kept *e = byid && g <= IDX_CACHE_G ? idx_kept_of(cs, g, id) : 0;
    c->stored = 1;
    if (e && e->len == n && n > 0 && !memcmp(e->d, d, (size_t)n)) {
      memcpy(c->s, e->s, sizeof c->s);
      rc = SQLITE_OK;
#ifdef IMMU_IDX_CACHE_CHECK
      {
        idx_chunk *t = sqlite3_malloc(sizeof *t);
        if (!t) rc = SQLITE_NOMEM;
        else {
          rc = idx_decode(g, d, n, t);
          if (rc == SQLITE_OK) rc = idx_derive(g, t);
          if (rc == SQLITE_OK && !idx_slots_equal(t->s, c->s)) rc = SQLITE_CORRUPT;
          idx_cache_hits++;
          sqlite3_free(t);
        }
      }
#endif
    } else {
      rc = idx_decode(g, d, n, c);
      if (rc == SQLITE_OK) rc = idx_derive(g, c);
      if (rc == SQLITE_OK) idx_keep(e, d, n, c->s);
      else if (e) e->len = 0;
    }
  } else if (rc == SQLITE_DONE) {
    memset(c->s, 0, sizeof c->s);
    rc = SQLITE_OK;
  }
  stmt_put(cs, st);
  if (rc != SQLITE_OK) return rc;
  c->valid = 1;
  return SQLITE_OK;
}

/* ---- batched update ------------------------------------------------------ */

typedef struct {
  uint8_t k[IMMU_HASH_SIZE], lv[IMMU_HASH_SIZE];
  sqlite3_int64 seq; /* queue order: the last change of a key wins */
} idx_kv;

struct idx_state {
  idx_kv *q;
  sqlite3_int64 nq, capq, seq;
  int batch;                       /* index_batch_begin() nesting */
  idx_chunk *chunk[IDX_MAX_G + 1]; /* per chunk level, the chunk a flush works on (allocated on first use) */
  idx_kept *kept[IDX_CACHE_N];     /* decoded chunks of levels 0..IDX_CACHE_G (allocated on first use) */
};

static void index_state_free(immu_conn *cs) {
  int g;
  if (!cs->idx) return;
  for (g = 0; g <= IDX_MAX_G; g++) sqlite3_free(cs->idx->chunk[g]);
  for (g = 0; g < IDX_CACHE_N; g++)
    if (cs->idx->kept[g]) {
      sqlite3_free(cs->idx->kept[g]->d);
      sqlite3_free(cs->idx->kept[g]);
    }
  sqlite3_free(cs->idx->q);
  sqlite3_free(cs->idx);
  cs->idx = 0;
}

static struct idx_state *idx_state_of(immu_conn *cs) {
  if (!cs->idx) {
    cs->idx = sqlite3_malloc(sizeof *cs->idx);
    if (cs->idx) memset(cs->idx, 0, sizeof *cs->idx);
  }
  return cs->idx;
}

/* The kept chunk for (g, id), g <= IDX_CACHE_G; 0 without memory. Levels are
   laid out one after another: level g starts at (2^(C*g) - 1) / (2^C - 1). */
static idx_kept *idx_kept_of(immu_conn *cs, int g, sqlite3_int64 id) {
  struct idx_state *x = idx_state_of(cs);
  sqlite3_uint64 low = (sqlite3_uint64)id & (((sqlite3_uint64)1 << IDX_ID_BITS) - 1);
  int i = (int)((((sqlite3_uint64)1 << (g * IDX_CHUNK)) - 1) / ((1 << IDX_CHUNK) - 1) + low);
  if (!x || g > IDX_CACHE_G || i < 0 || i >= IDX_CACHE_N) return 0;
  if (!x->kept[i]) {
    x->kept[i] = sqlite3_malloc(sizeof *x->kept[i]);
    if (!x->kept[i]) return 0;
    x->kept[i]->len = x->kept[i]->cap = 0;
    x->kept[i]->d = 0;
  }
  return x->kept[i];
}

/* Chunk writes. Each statement run inside the caller's statement is nested
   in it, and a nested statement that can abort halfway gets its own
   statement journal: SQLite copies every page it changes into that journal
   once per statement. OR IGNORE statements cannot abort on a constraint, so
   they run without a journal of their own; the caller's statement (or
   savepoint) still journals each page once and undoes the writes if it
   fails. Nothing is ignored in fact: whether a row is stored is known from
   the flush's read of it (a new row is inserted, a stored one updated), and
   every statement's change count is checked (a mismatch is SQLITE_CORRUPT). */
static const char idx_ins[] = "INSERT OR IGNORE INTO main._immu_index (id, data) VALUES (?1, ?2)",
                  idx_upd[] = "UPDATE OR IGNORE main._immu_index SET data = ?2 WHERE id = ?1",
                  idx_ins_deep[] = "INSERT OR IGNORE INTO main._immu_index_deep (path, data) VALUES (?1, ?2)",
                  idx_upd_deep[] = "UPDATE OR IGNORE main._immu_index_deep SET data = ?2 WHERE path = ?1";

static int idx_chunk_write(immu_conn *cs, idx_chunk *c) {
  unsigned char d[IDX_DATA_MAX];
  sqlite3_stmt *st;
  sqlite3_int64 id = 0;
  int n = idx_encode(c, d), byid = idx_cid(c->path, &id), rc;
  rc = stmt_get(cs, byid ? (c->stored ? idx_upd : idx_ins) : (c->stored ? idx_upd_deep : idx_ins_deep), &st);
  if (rc != SQLITE_OK) return rc;
  if (byid) sqlite3_bind_int64(st, 1, id);
  else sqlite3_bind_blob(st, 1, c->path, c->plen, SQLITE_STATIC);
  sqlite3_bind_blob(st, 2, d, n, SQLITE_STATIC);
  rc = sqlite3_step(st);
  stmt_put(cs, st);
  if (rc != SQLITE_DONE) return rc;
  if (sqlite3_changes64(cs->db) != 1) return SQLITE_CORRUPT; /* not where the read said */
  c->stored = 1;
  c->dirty = 0;
  if (byid && c->g <= IDX_CACHE_G) idx_keep(idx_kept_of(cs, c->g, id), d, n, c->s);
  return SQLITE_OK;
}

/* The flush's chunk for the node at depth on k's path: one read per chunk.
   The walk is depth first over sorted keys, so a chunk that gives way to
   another one of its level is never needed again; it is written out then if
   it changed. */
static int idx_at(immu_conn *cs, struct idx_state *x, const uint8_t k[IMMU_HASH_SIZE], int depth, idx_chunk **out) {
  uint8_t p[IDX_PATH_MAX];
  int g = idx_gof(depth), pl = idx_cpath(k, g, p), rc;
  idx_chunk *c = x->chunk[g];
  if (!c) {
    c = x->chunk[g] = sqlite3_malloc(sizeof *c);
    if (!c) return SQLITE_NOMEM;
    c->valid = 0;
  }
  if (!c->valid || c->plen != pl || memcmp(c->path, p, (size_t)pl)) {
    if (c->valid && c->dirty && (rc = idx_chunk_write(cs, c)) != SQLITE_OK) return rc;
    if ((rc = idx_chunk_read(cs, k, g, c)) != SQLITE_OK) return rc;
  }
  *out = c;
  return SQLITE_OK;
}

/* Existing node at (depth, prefix of k). out->have = 0 if absent. */
static int idx_load(immu_conn *cs, struct idx_state *x, const uint8_t k[IMMU_HASH_SIZE], int depth, idx_slot *out) {
  idx_chunk *c;
  int rc = idx_at(cs, x, k, depth, &c);
  if (rc != SQLITE_OK) return rc;
  *out = c->s[idx_pos(k, depth)];
  return SQLITE_OK;
}

/* Write out the chunks the flush changed and still holds. */
static int idx_wflush(immu_conn *cs, struct idx_state *x) {
  int g, rc;
  for (g = 0; g <= IDX_MAX_G; g++)
    if (x->chunk[g] && x->chunk[g]->valid && x->chunk[g]->dirty && (rc = idx_chunk_write(cs, x->chunk[g])) != SQLITE_OK)
      return rc;
  return SQLITE_OK;
}

/* Set the node at (depth, prefix of k) in its chunk; kh/lv NULL = internal
   node. The chunk's row is written once, when the flush leaves the chunk. */
static int idx_put(immu_conn *cs, struct idx_state *x, const uint8_t k[IMMU_HASH_SIZE], int depth,
                   const uint8_t hash[IMMU_HASH_SIZE], const uint8_t *kh, const uint8_t *lv) {
  idx_chunk *c;
  idx_slot *s;
  int rc = idx_at(cs, x, k, depth, &c);
  if (rc != SQLITE_OK) return rc;
  s = &c->s[idx_pos(k, depth)];
  s->have = 1;
  s->n.leaf = kh != 0;
  memcpy(s->n.hash, hash, IMMU_HASH_SIZE);
  if (kh) {
    memcpy(s->n.kh, kh, IMMU_HASH_SIZE);
    memcpy(s->n.lv, lv, IMMU_HASH_SIZE);
  }
  c->dirty = 1;
  return SQLITE_OK;
}

/* First index in a[0..n) whose key has bit d set (keys sorted). */
static sqlite3_int64 idx_split(const idx_kv *a, sqlite3_int64 n, int d) {
  sqlite3_int64 lo = 0, hi = n;
  while (lo < hi) {
    sqlite3_int64 m = lo + (hi - lo) / 2;
    if (idx_bit(a[m].k, d)) hi = m;
    else lo = m + 1;
  }
  return lo;
}

/* Build the subtree at depth d where nothing is stored yet, or only a leaf
   at depth d: keys a[0..n) plus `extra` (that leaf, when it moves down),
   all sharing the first d bits. Sets every node, hash into out. */
static int idx_fresh(immu_conn *cs, struct idx_state *x, int d, const idx_kv *a, sqlite3_int64 n, const idx_node *extra,
                     uint8_t out[IMMU_HASH_SIZE]) {
  static const uint8_t zero[IMMU_HASH_SIZE] = {0};
  uint8_t lh[IMMU_HASH_SIZE], rh[IMMU_HASH_SIZE];
  const idx_node *el = 0, *er = 0;
  sqlite3_int64 m;
  int rc;
  if (n + (extra != 0) == 1) {
    if (extra) {
      memcpy(out, extra->hash, IMMU_HASH_SIZE);
      return idx_put(cs, x, extra->kh, d, out, extra->kh, extra->lv);
    }
    immu_index_leaf_hash(a->k, a->lv, out);
    return idx_put(cs, x, a->k, d, out, a->k, a->lv);
  }
  if (d >= IDX_MAX_DEPTH) return SQLITE_CORRUPT; /* equal key hashes */
  m = idx_split(a, n, d);
  if (extra) {
    if (idx_bit(extra->kh, d)) er = extra;
    else el = extra;
  }
  rc = SQLITE_OK;
  if (m + (el != 0)) rc = idx_fresh(cs, x, d + 1, a, m, el, lh);
  else memcpy(lh, zero, IMMU_HASH_SIZE);
  if (rc == SQLITE_OK) {
    if (n - m + (er != 0)) rc = idx_fresh(cs, x, d + 1, a + m, n - m, er, rh);
    else memcpy(rh, zero, IMMU_HASH_SIZE);
  }
  if (rc != SQLITE_OK) return rc;
  immu_index_node_hash(lh, rh, out);
  return idx_put(cs, x, n ? a->k : extra->kh, d, out, 0, 0);
}

/* Apply a[0..n) (sorted, distinct, sharing the first d bits; n >= 1) to the
   subtree at depth d whose stored node is *ex. Hash into out. */
static int idx_apply(immu_conn *cs, struct idx_state *x, int d, const idx_kv *a, sqlite3_int64 n, const idx_slot *ex,
                     uint8_t out[IMMU_HASH_SIZE]) {
  uint8_t lh[IMMU_HASH_SIZE], rh[IMMU_HASH_SIZE], probe[IMMU_HASH_SIZE];
  idx_slot c;
  sqlite3_int64 m, i;
  int rc, side;
  if (!ex->have) return idx_fresh(cs, x, d, a, n, 0, out);
  if (ex->n.leaf) {
    for (i = 0; i < n && memcmp(a[i].k, ex->n.kh, IMMU_HASH_SIZE); i++) {
    }
    /* The stored key is among the changes (its leaf is replaced) or moves
       down next to them. */
    return idx_fresh(cs, x, d, a, n, i < n ? 0 : &ex->n, out);
  }
  if (d >= IDX_MAX_DEPTH) return SQLITE_CORRUPT; /* an internal node at depth 256 */
  m = idx_split(a, n, d);
  for (side = 0; side < 2; side++) {
    const idx_kv *sa = side ? a + m : a;
    sqlite3_int64 sn = side ? n - m : m;
    uint8_t *h = side ? rh : lh;
    /* A key with the child's prefix: a change on that side, or the first
       change with bit d set to `side`. */
    if (sn) memcpy(probe, sa->k, IMMU_HASH_SIZE);
    else {
      memcpy(probe, a->k, IMMU_HASH_SIZE);
      probe[d / 8] ^= (uint8_t)(0x80 >> (d % 8));
    }
    rc = idx_load(cs, x, probe, d + 1, &c);
    if (rc != SQLITE_OK) return rc;
    if (sn) rc = idx_apply(cs, x, d + 1, sa, sn, &c, h);
    else if (c.have) memcpy(h, c.n.hash, IMMU_HASH_SIZE);
    else memset(h, 0, IMMU_HASH_SIZE);
    if (rc != SQLITE_OK) return rc;
  }
  immu_index_node_hash(lh, rh, out);
  if (!memcmp(out, ex->n.hash, IMMU_HASH_SIZE)) return SQLITE_OK; /* unchanged (same values again) */
  return idx_put(cs, x, a->k, d, out, 0, 0);
}

static int idx_kv_cmp(const void *pa, const void *pb) {
  const idx_kv *a = pa, *b = pb;
  int c = memcmp(a->k, b->k, IMMU_HASH_SIZE);
  if (c) return c;
  return a->seq < b->seq ? -1 : a->seq > b->seq;
}

/* Apply and clear the queued changes. */
static int index_flush(immu_conn *cs) {
  struct idx_state *x = cs->idx;
  sqlite3_int64 n, i, j;
  uint8_t root[IMMU_HASH_SIZE];
  idx_slot ex;
  int g, rc;
  if (!x || !x->nq) return SQLITE_OK;
  n = x->nq;
  x->nq = 0;
  if (n > 1) { /* sort by key, keep the last change of each key */
    qsort(x->q, (size_t)n, sizeof *x->q, idx_kv_cmp);
    for (i = 0, j = 0; i < n; i++) {
      if (i + 1 < n && !memcmp(x->q[i].k, x->q[i + 1].k, IMMU_HASH_SIZE)) continue;
      if (j != i) x->q[j] = x->q[i];
      j++;
    }
    n = j;
  }
  for (g = 0; g <= IDX_MAX_G; g++)
    if (x->chunk[g]) x->chunk[g]->valid = 0;
  rc = idx_load(cs, x, x->q[0].k, 0, &ex);
  if (rc == SQLITE_OK) rc = idx_apply(cs, x, 0, x->q, n, &ex, root);
  if (rc == SQLITE_OK) rc = idx_wflush(cs, x);
  /* Nothing in memory outlives the flush: a rollback or another connection
     may change the rows. */
  for (g = 0; g <= IDX_MAX_G; g++)
    if (x->chunk[g]) x->chunk[g]->valid = 0;
  return rc;
}

/* Queue the change of key K (= sha256(immudb key)) to leaf value lv. */
static int index_queue(immu_conn *cs, const uint8_t k[IMMU_HASH_SIZE], const uint8_t lv[IMMU_HASH_SIZE]) {
  struct idx_state *x = idx_state_of(cs);
  if (!x) return SQLITE_NOMEM;
  if (x->nq == x->capq) {
    sqlite3_int64 cap = x->capq ? x->capq * 2 : 16;
    idx_kv *q = sqlite3_realloc64(x->q, (sqlite3_uint64)cap * sizeof *q);
    if (!q) return SQLITE_NOMEM;
    x->q = q;
    x->capq = cap;
  }
  memcpy(x->q[x->nq].k, k, IMMU_HASH_SIZE);
  memcpy(x->q[x->nq].lv, lv, IMMU_HASH_SIZE);
  x->q[x->nq].seq = x->seq++;
  x->nq++;
  return SQLITE_OK;
}

/* Set key K (= sha256(immudb key)) to leaf value lv: applied at once unless
   a batch is open (then at index_batch_end, or when the queue is full). */
static int index_set(immu_conn *cs, const uint8_t k[IMMU_HASH_SIZE], const uint8_t lv[IMMU_HASH_SIZE]) {
  int rc;
  if (!cs) return SQLITE_MISUSE;
  rc = index_queue(cs, k, lv);
  if (rc == SQLITE_OK && (!cs->idx->batch || cs->idx->nq >= IDX_QUEUE_MAX)) rc = index_flush(cs);
  return rc;
}

/* Index the entry just upserted: key, its transaction, value hash, deleted. */
static int index_update(immu_conn *cs, const unsigned char *key, size_t key_len, sqlite3_int64 tx,
                        const uint8_t hvalue[IMMU_HASH_SIZE], int deleted) {
  uint8_t k[IMMU_HASH_SIZE], lv[IMMU_HASH_SIZE];
  immu_sha256(key, key_len, k);
  immu_index_leaf_value((uint64_t)tx, hvalue, deleted, lv);
  return index_set(cs, k, lv);
}

/* Open a batch: index_update() queues until the matching index_batch_end(),
   which must be called in the same SQL function call (statement). */
static void index_batch_begin(immu_conn *cs) {
  struct idx_state *x = idx_state_of(cs);
  if (x) x->batch++;
}

/* Close a batch. ok: apply the queue (outermost batch); else drop it (the
   caller rolls the statement or savepoint back). Returns rc, or the flush's
   error when rc was SQLITE_OK. */
static int index_batch_end(immu_conn *cs, int rc) {
  struct idx_state *x = cs->idx;
  if (!x) return rc == SQLITE_OK ? SQLITE_NOMEM : rc; /* begin could not allocate */
  if (x->batch > 0) x->batch--;
  if (rc != SQLITE_OK) {
    x->nq = 0;
    return rc;
  }
  return x->batch ? SQLITE_OK : index_flush(cs);
}

/* Current root (32 zero bytes for an empty tree). */
static int index_root(immu_conn *cs, uint8_t out[IMMU_HASH_SIZE]) {
  static const uint8_t none[IMMU_HASH_SIZE] = {0};
  idx_chunk *c = sqlite3_malloc(sizeof *c);
  int rc;
  if (!c) return SQLITE_NOMEM;
  rc = idx_chunk_read(cs, none, 0, c);
  if (rc == SQLITE_OK) {
    if (c->s[1].have) memcpy(out, c->s[1].n.hash, IMMU_HASH_SIZE);
    else memset(out, 0, IMMU_HASH_SIZE);
  }
  sqlite3_free(c);
  return rc;
}

/* Build the tree from the latest entry of every key (immu_index_enable), in
   batches of sorted keys. */
static int index_build(sqlite3 *db, immu_conn *cs) {
  sqlite3_stmt *st;
  int rc;
  /* The bare columns come from the row holding max(tx_id) (SQLite's
     documented min/max rule). */
  rc = sqlite3_prepare_v2(db, "SELECT key, max(tx_id), md, hvalue FROM main._immu_entries GROUP BY key", -1, &st, 0);
  if (rc != SQLITE_OK) return rc;
  index_batch_begin(cs);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    int mdn = sqlite3_column_bytes(st, 2);
    if (sqlite3_column_bytes(st, 3) != IMMU_HASH_SIZE || (mdn != 0 && mdn != 1)) {
      rc = SQLITE_CORRUPT;
      break;
    }
    rc = index_update(cs, sqlite3_column_blob(st, 0), (size_t)sqlite3_column_bytes(st, 0),
                      sqlite3_column_int64(st, 1), sqlite3_column_blob(st, 3), mdn == 1);
    if (rc != SQLITE_OK) break;
  }
  sqlite3_finalize(st);
  return index_batch_end(cs, rc == SQLITE_DONE ? SQLITE_OK : rc);
}

/* ImmuIndexProof for key hash k (index_prove: an immudb key) against the current tree, as field
   `field` of b. have_entry/tx/hvalue/deleted: the key's latest entry, which
   a MEMBER leaf must match (anything else means the tree and the entries
   disagree: SQLITE_CORRUPT). */
static int index_prove_k(immu_conn *cs, buf *b, int field, const uint8_t k[IMMU_HASH_SIZE], int have_entry,
                         sqlite3_int64 tx, const uint8_t hvalue[IMMU_HASH_SIZE], int deleted) {
  uint8_t lv[IMMU_HASH_SIZE];
  idx_node n;
  buf m = {0, 0, 0, 0};
  int d, rc = SQLITE_OK, kind = 0, i, cg = -1;
  /* One chunk at a time, and the sibling hash of every depth walked. */
  struct idx_walk {
    idx_chunk c;
    uint8_t sib[IDX_MAX_DEPTH][IMMU_HASH_SIZE];
  } *w = sqlite3_malloc(sizeof *w);
  if (!w) return SQLITE_NOMEM;
  memset(&n, 0, sizeof n);
  for (d = 0; d <= IDX_MAX_DEPTH; d++) {
    int pos = idx_pos(k, d);
    if (idx_gof(d) != cg) {
      cg = idx_gof(d);
      rc = idx_chunk_read(cs, k, cg, &w->c);
      if (rc != SQLITE_OK) break;
    }
    if (d) { /* the sibling is in the same chunk */
      if (w->c.s[pos ^ 1].have) memcpy(w->sib[d - 1], w->c.s[pos ^ 1].n.hash, IMMU_HASH_SIZE);
      else memset(w->sib[d - 1], 0, IMMU_HASH_SIZE);
    }
    if (!w->c.s[pos].have) {
      kind = IMMU_INDEX_ABSENT_EMPTY;
      break;
    }
    n = w->c.s[pos].n;
    if (n.leaf) {
      kind = memcmp(n.kh, k, IMMU_HASH_SIZE) == 0 ? IMMU_INDEX_MEMBER : IMMU_INDEX_ABSENT_OTHER_LEAF;
      break;
    }
  }
  if (rc == SQLITE_OK && !kind) rc = SQLITE_CORRUPT;
  if (rc == SQLITE_OK && (kind == IMMU_INDEX_MEMBER) != (have_entry != 0)) rc = SQLITE_CORRUPT;
  if (rc == SQLITE_OK && kind == IMMU_INDEX_MEMBER) {
    immu_index_leaf_value((uint64_t)tx, hvalue, deleted, lv);
    if (memcmp(lv, n.lv, IMMU_HASH_SIZE) != 0) rc = SQLITE_CORRUPT; /* leaf is not the latest entry */
  }
  if (rc != SQLITE_OK) {
    sqlite3_free(w);
    return rc;
  }
  pb_uint(&m, 1, (uint64_t)kind);
  for (i = 0; i < d; i++) pb_len(&m, 2, w->sib[i], IMMU_HASH_SIZE);
  sqlite3_free(w);
  if (kind == IMMU_INDEX_MEMBER) {
    pb_uint(&m, 3, (uint64_t)tx);
    pb_bytes(&m, 4, hvalue, IMMU_HASH_SIZE);
    pb_uint(&m, 5, (uint64_t)(deleted != 0));
  } else if (kind == IMMU_INDEX_ABSENT_OTHER_LEAF) {
    pb_bytes(&m, 6, n.kh, IMMU_HASH_SIZE);
    pb_bytes(&m, 7, n.lv, IMMU_HASH_SIZE);
  }
  if (field) pb_len(b, field, m.p, m.n);
  else buf_put(b, m.p, m.n); /* field 0: the message itself */
  if (m.oom) b->oom = 1;
  buf_free(&m);
  return SQLITE_OK;
}

static int index_prove(immu_conn *cs, buf *b, int field, const unsigned char *key, size_t key_len, int have_entry,
                       sqlite3_int64 tx, const uint8_t hvalue[IMMU_HASH_SIZE], int deleted) {
  uint8_t k[IMMU_HASH_SIZE];
  immu_sha256(key, key_len, k);
  return index_prove_k(cs, b, field, k, have_entry, tx, hvalue, deleted);
}
