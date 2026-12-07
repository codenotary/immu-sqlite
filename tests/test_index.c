/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Phase 4: the opt-in current-value index (decisions phase3-4 §5-7).
 *
 * This file includes src/immu.c directly (build it without linking immu.c),
 * so the tree code's internal functions can be driven with constructed key
 * hashes. Parts:
 *
 *  1. Known answers from the Go reference SMT (tests/vectors/smt.json):
 *     roots, stored node counts in three insertion orders, leaf hashes,
 *     every proof byte for byte, every proof verified, 20 invalid proofs
 *     rejected at the stated stage.
 *  2. The metadata form (immu_index_md / immu_index_root_from_md), strict.
 *  3. immudb's vector script replayed with the index on, against
 *     tests/vectors/index_extra.json: entries, index_root, tx md, header
 *     bytes, inner hash, Alh and export bytes of every transaction.
 *  4. Ledgers with the index on (immu_init option) and enabled later
 *     (immu_index_enable): roots and node counts after every commit against
 *     an independent recursive recomputation from the entries, rollback and
 *     savepoints, finalized index_root of every transaction, audit clean,
 *     immu_verify_tx on headers with the md.
 *  5. immu_verifiable_latest + immu_verify_latest: present, deleted, absent,
 *     proven (index) and claimed (signer), IMMU_REQUIRE_PROOF, wrong
 *     expectations, stale states, removed entries, byte flips.
 *  6. Audit tamper cases for the named check `index`.
 *  7. Storage (plan-changes 50): the rows are decoded here independently of
 *     src/immu_index.c; they hold exactly the leaves and the bottom-level
 *     internal nodes, and the nodes they imply are the vector's node count.
 *     Deep chunks land in _immu_index_deep. An older layout is refused.
 *
 * With a second argument "bench": CPU cost per changed row, index on vs off.
 */
#include "immu.c"

#include "index_vectors.h"

#include <stdio.h>
#include <stdlib.h>

static int checks, failures;
static char g_err[1024];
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
#define MUST(db, sql) CHECK(run(db, sql) == SQLITE_OK, "%s -> %s", sql, g_err)
#define MUST_FAIL(db, sql, n) \
  CHECK(run(db, sql) != SQLITE_OK && strstr(g_err, n), "%s should fail with '%s', got '%s'", sql, n, g_err)

static sqlite3_int64 one_int(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st;
  sqlite3_int64 v = -1;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return v;
}

/* Result blob of a query (malloc'd, *n its length), NULL on error (g_err). */
static unsigned char *get_blob(sqlite3 *db, const char *sql, size_t *n) {
  sqlite3_stmt *st;
  unsigned char *p = 0;
  *n = 0;
  g_err[0] = 0;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW &&
      sqlite3_column_type(st, 0) == SQLITE_BLOB) {
    *n = (size_t)sqlite3_column_bytes(st, 0);
    p = malloc(*n ? *n : 1);
    memcpy(p, sqlite3_column_blob(st, 0), *n);
  } else {
    snprintf(g_err, sizeof g_err, "%s", sqlite3_errmsg(db));
  }
  sqlite3_finalize(st);
  return p;
}

static int64_t fixed_clock(void *ctx) {
  (void)ctx;
  return IX_FIXED_TS;
}

static sqlite3 *open_db(const char *dir, const char *name) {
  char path[1024];
  sqlite3 *db;
  if (dir) {
    snprintf(path, sizeof path, "%s/%s.db", dir, name);
    remove(path);
  } else {
    snprintf(path, sizeof path, ":memory:");
  }
  if (sqlite3_open(path, &db) != SQLITE_OK || immu_register(db) != SQLITE_OK) exit(2);
  immu_set_clock(db, fixed_clock, 0);
  sqlite3_exec(db, "PRAGMA synchronous = FULL", 0, 0, 0);
  return db;
}

/* ---- independent recomputation (the spec, recursively) ---------------- */

typedef struct {
  uint8_t k[32], lv[32];
} kv;

static int kv_cmp(const void *a, const void *b) { return memcmp(((const kv *)a)->k, ((const kv *)b)->k, 32); }

static void n_leaf_value(uint64_t tx, const uint8_t *hv, int del, uint8_t out[32]) {
  uint8_t b[41];
  int i;
  for (i = 0; i < 8; i++) b[i] = (uint8_t)(tx >> (56 - 8 * i));
  memcpy(b + 8, hv, 32);
  b[40] = (uint8_t)(del ? 1 : 0);
  immu_sha256(b, sizeof b, out);
}

static void n_pair(uint8_t prefix, const uint8_t *a, const uint8_t *b, uint8_t out[32]) {
  uint8_t x[65];
  x[0] = prefix;
  memcpy(x + 1, a, 32);
  memcpy(x + 33, b, 32);
  immu_sha256(x, sizeof x, out);
}

/* Levels per storage chunk (src/immu_index.c): only what the rows are
   expected to hold depends on it, never a hash. */
#define T_CHUNK IDX_CHUNK
#define T_SLOTS (1 << (T_CHUNK + 1))

/* Nodes of the last n_root() that the rows store: leaves, and internal nodes
   of a chunk's bottom level (depth a positive multiple of T_CHUNK). */
static long long n_stored, n_deep; /* n_deep: those in chunks named by a path, not an id */

/* subtree(S) over sorted a[0..n) at depth d; *nodes += node count (the
   vectors' stored_rows). */
static void n_root(const kv *a, size_t n, int d, uint8_t out[32], long long *nodes) {
  uint8_t l[32], r[32];
  size_t m = 0;
  if (d == 0) n_stored = n_deep = 0;
  if (n == 0) {
    memset(out, 0, 32);
    return;
  }
  (*nodes)++;
  if (n == 1 || (d > 0 && d % T_CHUNK == 0)) {
    n_stored++;
    if (d > 0 && (d - 1) / T_CHUNK * T_CHUNK > 56) n_deep++;
  }
  if (n == 1) {
    n_pair(0x02, a[0].k, a[0].lv, out);
    return;
  }
  while (m < n && !((a[m].k[d / 8] >> (7 - d % 8)) & 1)) m++;
  n_root(a, m, d + 1, l, nodes);
  n_root(a + m, n - m, d + 1, r, nodes);
  n_pair(0x03, l, r, out);
}

/* Root over the latest entry of every key with tx_id <= upto (0 = all). */
static void naive_db_root(sqlite3 *db, sqlite3_int64 upto, uint8_t out[32], long long *nodes, long long *keys) {
  sqlite3_stmt *st;
  kv *a = 0;
  size_t n = 0, cap = 0;
  sqlite3_prepare_v2(db,
                     "SELECT key, tx_id, md, hvalue FROM _immu_entries e WHERE (?1 = 0 OR tx_id <= ?1) AND tx_id ="
                     " (SELECT max(tx_id) FROM _immu_entries f WHERE f.key = e.key AND (?1 = 0 OR f.tx_id <= ?1))",
                     -1, &st, 0);
  sqlite3_bind_int64(st, 1, upto);
  while (sqlite3_step(st) == SQLITE_ROW) {
    if (n == cap) a = realloc(a, (cap = cap ? 2 * cap : 64) * sizeof *a);
    immu_sha256(sqlite3_column_blob(st, 0), (size_t)sqlite3_column_bytes(st, 0), a[n].k);
    n_leaf_value((uint64_t)sqlite3_column_int64(st, 1), sqlite3_column_blob(st, 3), sqlite3_column_bytes(st, 2) == 1,
                 a[n].lv);
    n++;
  }
  sqlite3_finalize(st);
  if (n) qsort(a, n, sizeof *a, kv_cmp);
  *nodes = 0;
  n_root(a, n, 0, out, nodes);
  if (keys) *keys = (long long)n;
  free(a);
}

/* The index rows, decoded here from the documented format: *stored = nodes
   in the rows, *total = those plus the internal nodes they imply (a node
   above a chunk's bottom level exists when a child does). -1 if a row is
   malformed. */
static void db_nodes(sqlite3 *db, long long *stored, long long *total) {
  static const char *const q[2] = {"SELECT id >> 56, data FROM _immu_index", "SELECT path, data FROM _immu_index_deep"};
  int t;
  *stored = *total = 0;
  for (t = 0; t < 2; t++) {
    sqlite3_stmt *st;
    if (sqlite3_prepare_v2(db, q[t], -1, &st, 0) != SQLITE_OK) {
      *stored = *total = -1;
      return;
    }
    while (sqlite3_step(st) == SQLITE_ROW) {
      const unsigned char *d = sqlite3_column_blob(st, 1);
      int n = sqlite3_column_bytes(st, 1), bm = T_SLOTS / 8, pos, len = 2 * bm, have[T_SLOTS];
      int g = t ? ((const unsigned char *)sqlite3_column_blob(st, 0))[0] : sqlite3_column_int(st, 0);
      if (n < 2 * bm) {
        *stored = *total = -1;
        break;
      }
      for (pos = 0; pos < T_SLOTS; pos++) {
        int leaf = (d[bm + pos / 8] >> (pos % 8)) & 1;
        have[pos] = (d[pos / 8] >> (pos % 8)) & 1;
        if (!have[pos]) continue;
        len += leaf ? 64 : 32;
        (*stored)++;
        (*total)++;
      }
      if (len != n) *stored = *total = -1000000;
      for (pos = T_SLOTS / 2 - 1; pos >= (g ? 2 : 1); pos--)
        if (!have[pos] && (have[2 * pos] || have[2 * pos + 1])) {
          have[pos] = 1;
          (*total)++;
        }
    }
    sqlite3_finalize(st);
  }
}

static void cur_root(sqlite3 *db, uint8_t out[32]) {
  if (index_root(conn_of(db), out) != SQLITE_OK) memset(out, 0xee, 32);
}

/* Current tree equals the recomputation from the entries. */
static void check_tree(sqlite3 *db, const char *what) {
  uint8_t a[32], b[32];
  long long nodes, stored, total;
  cur_root(db, a);
  naive_db_root(db, 0, b, &nodes, 0);
  db_nodes(db, &stored, &total);
  CHECK(!memcmp(a, b, 32), "%s: index root differs from the recomputation", what);
  CHECK(total == nodes && stored == n_stored, "%s: rows hold %lld nodes (%lld with derived), recomputation %lld (%lld)",
        what, stored, total, n_stored, nodes);
}

/* Every finalized transaction's index_root (from `from` on) equals the
   recomputation as of that transaction; earlier ones have none. */
static void check_finalized_roots(sqlite3 *db, sqlite3_int64 from, const char *what) {
  sqlite3_int64 last = one_int(db, "SELECT max(tx_id) FROM _immu_tx"), t;
  int bad = 0;
  for (t = 1; t <= last; t++) {
    sqlite3_stmt *st;
    uint8_t r[32];
    long long nodes;
    int fin = 0, has = 0, eq = 0;
    sqlite3_prepare_v2(db, "SELECT alh IS NOT NULL, index_root FROM _immu_tx WHERE tx_id = ?1", -1, &st, 0);
    sqlite3_bind_int64(st, 1, t);
    if (sqlite3_step(st) == SQLITE_ROW) {
      fin = sqlite3_column_int(st, 0);
      has = sqlite3_column_type(st, 1) != SQLITE_NULL;
      if (has && fin && t >= from) {
        naive_db_root(db, t, r, &nodes, 0);
        eq = sqlite3_column_bytes(st, 1) == 32 && !memcmp(sqlite3_column_blob(st, 1), r, 32);
      }
    }
    sqlite3_finalize(st);
    if (!fin) continue;
    if (t < from ? has : !(has && eq)) bad++;
  }
  CHECK(!bad, "%s: %d finalized transactions with a wrong or missing index_root", what, bad);
}

static int audit_count(sqlite3 *db, const char *check) {
  char sql[200];
  snprintf(sql, sizeof sql, "SELECT count(*) FROM immu_audit WHERE \"check\" %s", check);
  return (int)one_int(db, sql);
}

static void audit_clean(sqlite3 *db, const char *what) {
  int n = audit_count(db, "IS NOT NULL");
  if (n) {
    sqlite3_stmt *st;
    sqlite3_prepare_v2(db, "SELECT \"check\", tx_id, detail FROM immu_audit LIMIT 5", -1, &st, 0);
    while (sqlite3_step(st) == SQLITE_ROW)
      printf("  audit: %s tx %lld: %s\n", sqlite3_column_text(st, 0), sqlite3_column_int64(st, 1), sqlite3_column_text(st, 2));
    sqlite3_finalize(st);
  }
  CHECK(n == 0, "%s: audit reports %d findings", what, n);
}

/* ---- 1. known answers (smt.json) --------------------------------------- */

static void kat_case(const smt_case *c) {
  static const char *orders[3] = {"forward", "reverse", "interleaved"};
  int o;
  size_t i;
  long long want_stored = 0, want_deep = 0;
  /* Leaf hashes and the recursive root, independent of src/. */
  {
    kv *a = calloc(c->nleaves + 1, sizeof *a);
    long long nodes = 0;
    uint8_t r[32], lv[32], lh[32];
    for (i = 0; i < c->nleaves; i++) {
      const smt_leaf *l = &c->leaves[i];
      if (l->key) {
        immu_sha256(l->key, l->key_len, lh);
        CHECK(!memcmp(lh, l->kh, 32), "%s leaf %zu: key_hash != sha256(key)", c->name, i);
      }
      n_leaf_value((uint64_t)l->tx, (const uint8_t *)l->hv, l->deleted, lv);
      CHECK(!memcmp(lv, l->lv, 32), "%s leaf %zu: leaf_value (test)", c->name, i);
      immu_index_leaf_value((uint64_t)l->tx, (const uint8_t *)l->hv, l->deleted, lv);
      CHECK(!memcmp(lv, l->lv, 32), "%s leaf %zu: leaf_value (src)", c->name, i);
      immu_index_leaf_hash((const uint8_t *)l->kh, lv, lh);
      CHECK(!memcmp(lh, l->lh, 32), "%s leaf %zu: leaf_hash (src)", c->name, i);
      memcpy(a[i].k, l->kh, 32);
      memcpy(a[i].lv, l->lv, 32);
    }
    qsort(a, c->nleaves, sizeof *a, kv_cmp);
    n_root(a, c->nleaves, 0, r, &nodes);
    CHECK(!memcmp(r, c->root, 32) && nodes == c->stored_rows, "%s: recursive recomputation disagrees with the vector",
          c->name);
    want_stored = n_stored;
    want_deep = n_deep;
    free(a);
  }
  /* The stored tree, built by index_set in three orders. */
  for (o = 0; o < 3; o++) {
    sqlite3 *db = open_db(0, 0);
    uint8_t r[32];
    MUST(db, "SELECT immu_init('t'); BEGIN;");
    for (i = 0; i < c->nleaves; i++) {
      size_t j = o == 0 ? i : o == 1 ? c->nleaves - 1 - i : (i % 2 ? c->nleaves - 1 - i / 2 : i / 2);
      CHECK(index_set(conn_of(db), (const uint8_t *)c->leaves[j].kh, (const uint8_t *)c->leaves[j].lv) == SQLITE_OK,
            "%s: index_set failed", c->name);
    }
    cur_root(db, r);
    CHECK(!memcmp(r, c->root, 32), "%s (%s): root differs from the Go reference", c->name, orders[o]);
    {
      long long stored, total;
      db_nodes(db, &stored, &total);
      CHECK(total == c->stored_rows && stored == want_stored, "%s (%s): rows hold %lld nodes (%lld with derived), vector %lld",
            c->name, orders[o], stored, total, c->stored_rows);
      /* Chunks below 56 bits of shared prefix are in the deep table, the others by id. */
      CHECK((one_int(db, "SELECT count(*) FROM _immu_index_deep") > 0) == (want_deep > 0),
            "%s (%s): %lld deep rows, %lld nodes expected in deep chunks", c->name, orders[o],
            one_int(db, "SELECT count(*) FROM _immu_index_deep"), want_deep);
    }
    if (o == 0) {
      size_t p;
      for (p = 0; p < c->nproofs; p++) {
        const smt_proof *v = &c->proofs[p];
        buf b = {0, 0, 0, 0};
        immu_index_result res;
        int rc = index_prove_k(conn_of(db), &b, 0, (const uint8_t *)v->kh, v->kind == IMMU_INDEX_MEMBER, v->leaf_tx,
                               (const uint8_t *)v->leaf_hv, v->leaf_deleted);
        CHECK(rc == SQLITE_OK && b.n == v->pb_len && !memcmp(b.p, v->pb, b.n), "%s/%s: proof bytes differ (rc %d, %zu vs %zu)",
              c->name, v->name, rc, b.n, v->pb_len);
        CHECK(immu_verify_index_proof((const uint8_t *)v->pb, v->pb_len, (const uint8_t *)v->kh, (const uint8_t *)c->root,
                                      &res) &&
                  res.kind == v->kind && (int)res.depth == v->depth &&
                  (v->kind != IMMU_INDEX_MEMBER || (res.leaf_tx == (uint64_t)v->leaf_tx && res.leaf_deleted == v->leaf_deleted &&
                                                    !memcmp(res.leaf_hvalue, v->leaf_hv, 32))),
              "%s/%s: vector proof does not verify: %s", c->name, v->name, immu_verify_last_error());
        if (v->key) { /* the same through the immudb key */
          buf b2 = {0, 0, 0, 0};
          rc = index_prove(conn_of(db), &b2, 0, (const unsigned char *)v->key, v->key_len, v->kind == IMMU_INDEX_MEMBER, v->leaf_tx,
                           (const uint8_t *)v->leaf_hv, v->leaf_deleted);
          CHECK(rc == SQLITE_OK && b2.n == v->pb_len && !memcmp(b2.p, v->pb, b2.n), "%s/%s: proof by key differs", c->name,
                v->name);
          buf_free(&b2);
        }
        /* A MEMBER proof refuses a wrong latest entry, an absent one refuses an entry. */
        if (v->kind == IMMU_INDEX_MEMBER) {
          buf b3 = {0, 0, 0, 0};
          CHECK(index_prove_k(conn_of(db), &b3, 0, (const uint8_t *)v->kh, 1, v->leaf_tx + 1, (const uint8_t *)v->leaf_hv,
                              v->leaf_deleted) == SQLITE_CORRUPT,
                "%s/%s: proof for a stale entry not refused", c->name, v->name);
          buf_free(&b3);
        }
        buf_free(&b);
      }
    }
    MUST(db, "COMMIT");
    sqlite3_close(db);
  }
  /* Phase 4b: the same tree from batched flushes (immu_index.c, "Batching"):
     (a) every leaf in one batch, each queued first with a wrong value that
     the later change must replace; (b) the first half one by one, then the
     rest in one batch over the stored tree; (c) a batch that sets every
     key again to its value changes nothing. */
  for (o = 0; o < 3; o++) {
    sqlite3 *db = open_db(0, 0);
    uint8_t r[32], wrong[32];
    size_t half = c->nleaves / 2;
    memset(wrong, 0x5a, sizeof wrong);
    MUST(db, "SELECT immu_init('t'); BEGIN;");
    if (o == 0) {
      index_batch_begin(conn_of(db));
      for (i = 0; i < c->nleaves; i++) index_set(conn_of(db), (const uint8_t *)c->leaves[i].kh, wrong);
      for (i = c->nleaves; i-- > 0;) index_set(conn_of(db), (const uint8_t *)c->leaves[i].kh, (const uint8_t *)c->leaves[i].lv);
      CHECK(index_batch_end(conn_of(db), SQLITE_OK) == SQLITE_OK, "%s: batch (a) failed", c->name);
    } else {
      for (i = 0; i < half; i++) index_set(conn_of(db), (const uint8_t *)c->leaves[i].kh, (const uint8_t *)c->leaves[i].lv);
      index_batch_begin(conn_of(db));
      for (i = half; i < c->nleaves; i++) index_set(conn_of(db), (const uint8_t *)c->leaves[i].kh, (const uint8_t *)c->leaves[i].lv);
      CHECK(index_batch_end(conn_of(db), SQLITE_OK) == SQLITE_OK, "%s: batch (b) failed", c->name);
      if (o == 2) {
        index_batch_begin(conn_of(db));
        for (i = 0; i < c->nleaves; i++) index_set(conn_of(db), (const uint8_t *)c->leaves[i].kh, (const uint8_t *)c->leaves[i].lv);
        CHECK(index_batch_end(conn_of(db), SQLITE_OK) == SQLITE_OK, "%s: batch (c) failed", c->name);
      }
    }
    cur_root(db, r);
    CHECK(!memcmp(r, c->root, 32), "%s (batch %c): root differs from the Go reference", c->name, 'a' + o);
    {
      long long stored, total;
      db_nodes(db, &stored, &total);
      CHECK(total == c->stored_rows && stored == want_stored, "%s (batch %c): rows hold %lld nodes (%lld with derived), vector %lld",
            c->name, 'a' + o, stored, total, c->stored_rows);
    }
    /* A dropped batch (the caller's statement failed) leaves the tree alone. */
    index_batch_begin(conn_of(db));
    if (c->nleaves) index_set(conn_of(db), (const uint8_t *)c->leaves[0].kh, wrong);
    CHECK(index_batch_end(conn_of(db), SQLITE_ERROR) == SQLITE_ERROR, "%s: dropped batch result", c->name);
    CHECK(index_flush(conn_of(db)) == SQLITE_OK, "%s: flush after a dropped batch", c->name);
    cur_root(db, r);
    CHECK(!memcmp(r, c->root, 32), "%s (batch %c): a dropped batch changed the tree", c->name, 'a' + o);
    MUST(db, "COMMIT");
    sqlite3_close(db);
  }
}

static void part_kat(void) {
  int i;
  for (i = 0; i < SMT_CASE_COUNT; i++) kat_case(&smt_cases[i]);
  for (i = 0; i < SMT_INVALID_COUNT; i++) {
    const smt_invalid *v = &smt_invalid_proofs[i];
    int ok = immu_verify_index_proof((const uint8_t *)v->pb, v->pb_len, (const uint8_t *)v->kh, (const uint8_t *)v->root, 0);
    const char *e = immu_verify_last_error();
    int at_decode = !strncmp(e, "protobuf", 8) || !strncmp(e, "index proof decode", 18);
    CHECK(!ok, "invalid proof %s accepted", v->name);
    CHECK(ok || at_decode == v->at_decode, "invalid proof %s rejected at the wrong stage: %s", v->name, e);
  }
  /* Byte flips of every vector proof: all rejected. */
  {
    int c;
    size_t p, k;
    long flips = 0, passed = 0;
    for (c = 0; c < SMT_CASE_COUNT; c++)
      for (p = 0; p < smt_cases[c].nproofs; p++) {
        const smt_proof *v = &smt_cases[c].proofs[p];
        uint8_t *m = malloc(v->pb_len);
        for (k = 0; k < v->pb_len; k++) {
          memcpy(m, v->pb, v->pb_len);
          m[k] ^= 0x01;
          flips++;
          passed += immu_verify_index_proof(m, v->pb_len, (const uint8_t *)v->kh, (const uint8_t *)smt_cases[c].root, 0);
        }
        free(m);
      }
    CHECK(passed == 0, "%ld of %ld byte flips of proofs still verify", passed, flips);
    printf("part 1: %d SMT cases, %d invalid proofs, %ld proof byte flips rejected\n", SMT_CASE_COUNT, SMT_INVALID_COUNT,
           flips);
  }
}

/* ---- 2. metadata form ---------------------------------------------------- */

static void part_md(void) {
  uint8_t root[32], md[IMMU_INDEX_MD_LEN], bad[IMMU_INDEX_MD_LEN + 20], r2[32];
  int i;
  immu_sha256("example", 7, root);
  immu_index_md(root, md);
  CHECK(!memcmp(md, "\x01\x00\x4c\x07\x41immu.idx01", 15), "md prefix (decisions §5 example)");
  CHECK(immu_index_root_from_md(md, sizeof md, r2) == 1 && !memcmp(r2, root, 32), "md parses back");
  CHECK(immu_index_root_from_md(md, 0, r2) == 0, "empty md: no root");
  for (i = 0; i < IX_TX_COUNT; i++) {
    immu_index_md((const uint8_t *)ix_txs[i].root, md);
    CHECK(ix_txs[i].md_len == sizeof md && !memcmp(md, ix_txs[i].md, sizeof md) &&
              !memcmp(md + 3, ix_txs[i].extra, IMMU_INDEX_EXTRA_LEN),
          "tx %d: md/extra differ from immudb's schema.Metadata", i + 1);
  }
  /* Rejected forms. */
  memcpy(bad, md, sizeof md);
  bad[20] = (uint8_t)(bad[20] >= 'a' ? bad[20] - 32 : 'G'); /* uppercase or non-hex */
  CHECK(immu_index_root_from_md(bad, sizeof md, r2) == -1, "uppercase hex rejected");
  memcpy(bad, md, sizeof md);
  bad[14] = '2';
  CHECK(immu_index_root_from_md(bad, sizeof md, r2) == -1, "tag 02 rejected");
  memcpy(bad, md, sizeof md);
  bad[9] = 'X';
  CHECK(immu_index_root_from_md(bad, sizeof md, r2) == -1, "other key rejected");
  memcpy(bad, md, sizeof md);
  bad[0] = 0x00;
  CHECK(immu_index_root_from_md(bad, sizeof md, r2) == -1, "other attribute rejected");
  /* truncatedTxID attribute before the extra */
  bad[0] = 0x00;
  memset(bad + 1, 0, 8);
  memcpy(bad + 9, md, sizeof md);
  CHECK(immu_index_root_from_md(bad, sizeof md + 9, r2) == -1, "truncation attribute rejected");
  /* two Metadata entries */
  memcpy(bad, md, sizeof md);
  bad[2] = IMMU_INDEX_EXTRA_LEN + 4;
  memcpy(bad + sizeof md, "\x00\x00xy", 4);
  CHECK(immu_index_root_from_md(bad, sizeof md + 4, r2) == -1, "a second entry rejected");
  CHECK(immu_index_root_from_md(md, sizeof md - 1, r2) == -1, "short md rejected");
}

/* ---- 3. immudb's script with the index on (index_extra.json) ------------- */

static void part_vectors(const char *dir) {
  sqlite3 *db = open_db(dir, "index_script1");
  static const char *steps[] = {
      "BEGIN; CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT;"
      " SELECT immu_enable('orders'); COMMIT;",
      "BEGIN; CREATE TABLE tags (name TEXT PRIMARY KEY, note TEXT, data BLOB) STRICT;"
      " SELECT immu_enable('tags', 'versioned', '{\"max_len\": {\"name\": 32}}'); COMMIT;",
      "INSERT INTO orders VALUES (1, 'acme', 120.0)",
      "BEGIN; INSERT INTO orders VALUES (2, 'globex', NULL), (3, 'initech', -0.5);"
      " INSERT INTO tags VALUES ('alpha', 'n', x'00ff'); COMMIT;",
      "INSERT INTO orders VALUES (-5, 'neg', 0.0)",
      "UPDATE orders SET total = 130.25 WHERE id = 1",
      "DELETE FROM orders WHERE id = 2",
      "SELECT immu_alter('orders', 'ALTER TABLE orders ADD COLUMN note TEXT')",
      "UPDATE orders SET note = 'hi' WHERE id = 3",
      "SELECT immu_alter('orders', 'ALTER TABLE orders RENAME COLUMN customer TO client')",
      "SELECT immu_alter('orders', 'ALTER TABLE orders DROP COLUMN note')",
      "INSERT INTO orders VALUES (4, 'umbrella', 1.0)",
      "BEGIN; UPDATE orders SET total = 1.5 WHERE id = 4; UPDATE orders SET total = 2.5 WHERE id = 4; COMMIT;",
      "DELETE FROM tags WHERE name = 'alpha'",
  };
  int i, n = (int)(sizeof steps / sizeof steps[0]), same = 1;
  MUST(db, "SELECT immu_init('vectors', '{\"index\": true}')");
  CHECK(IX_TX_COUNT == n, "index_extra.json has %d transactions", IX_TX_COUNT);
  for (i = 0; i < n; i++) {
    MUST(db, steps[i]);
    /* The current root after each commit equals immudb-side vector's root. */
    if (i < IX_TX_COUNT) {
      uint8_t r[32];
      cur_root(db, r);
      CHECK(!memcmp(r, ix_txs[i].root, 32), "tx %d: tree root after commit differs from the vector", i + 1);
    }
  }
  for (i = 0; i < n && i < IX_TX_COUNT; i++) {
    const ix_tx *v = &ix_txs[i];
    tx_hdr h;
    uint8_t alh[32], hb[400], inner[32];
    size_t hl;
    sqlite3_stmt *st;
    size_t k = 0;
    char sql[80];
    unsigned char *ex;
    size_t exn;
    CHECK(tx_compute(conn_of(db), i + 1, &h, alh) == SQLITE_OK, "tx %d: tx_compute", i + 1);
    hl = immu_tx_header_bytes(&h.h, hb, sizeof hb);
    immu_tx_inner_hash(&h.h, inner);
    CHECK(h.has_root && !memcmp(h.root, v->root, 32), "tx %d: index_root differs", i + 1);
    CHECK(h.h.md_len == v->md_len && !memcmp(h.h.md, v->md, v->md_len), "tx %d: tx md differs", i + 1);
    CHECK(hl == v->header_len && !memcmp(hb, v->header, hl), "tx %d: header bytes differ (%zu vs %zu)", i + 1, hl,
          v->header_len);
    CHECK(!memcmp(inner, v->inner, 32), "tx %d: inner hash differs", i + 1);
    CHECK(!memcmp(alh, v->alh, 32), "tx %d: Alh differs", i + 1);
    /* entries, in key order (the vector's are sorted by key) */
    sqlite3_prepare_v2(db, "SELECT key, md, value FROM _immu_entries WHERE tx_id = ?1 ORDER BY key", -1, &st, 0);
    sqlite3_bind_int(st, 1, i + 1);
    while (sqlite3_step(st) == SQLITE_ROW) {
      if (k < v->n) {
        const ix_entry *e = &v->entries[k];
        int ok = (size_t)sqlite3_column_bytes(st, 0) == e->key_len && !memcmp(sqlite3_column_blob(st, 0), e->key, e->key_len) &&
                 (size_t)sqlite3_column_bytes(st, 1) == e->md_len &&
                 (!e->md_len || !memcmp(sqlite3_column_blob(st, 1), e->md, e->md_len)) &&
                 (size_t)sqlite3_column_bytes(st, 2) == e->value_len &&
                 (!e->value_len || !memcmp(sqlite3_column_blob(st, 2), e->value, e->value_len));
        same &= ok;
        CHECK(ok, "tx %d entry %zu differs", i + 1, k);
      }
      k++;
    }
    sqlite3_finalize(st);
    CHECK(k == v->n, "tx %d: %zu entries, vector %zu", i + 1, k, v->n);
    snprintf(sql, sizeof sql, "SELECT immu_export_tx(%d)", i + 1);
    ex = get_blob(db, sql, &exn);
    CHECK(ex && exn == v->export_len && !memcmp(ex, v->export_tx, exn), "tx %d: export bytes differ (%zu vs %zu)", i + 1, exn,
          v->export_len);
    free(ex);
  }
  {
    long long keys;
    uint8_t r[32];
    long long nodes;
    naive_db_root(db, 0, r, &nodes, &keys);
    CHECK(keys == ix_txs[IX_TX_COUNT - 1].index_keys, "keys in the tree %lld, vector %lld", keys,
          ix_txs[IX_TX_COUNT - 1].index_keys);
  }
  check_finalized_roots(db, 1, "script1");
  /* Not audit_clean: the audit reports row_mismatch for orders id 3, whose
     latest entry (tx 9) still holds the dropped column `note`. That finding
     is independent of the index (same without it) and reported separately;
     here only the index-related checks must be clean. */
  CHECK(audit_count(db, "NOT IN ('row_mismatch')") == 0, "script1 with index: audit findings besides row_mismatch");
  CHECK(audit_count(db, "= 'index'") == 0, "script1 with index: index findings");
  /* The vector's Alh again through immu_state (computed on the fly for the
     unfinalized last transaction). */
  {
    unsigned char *s;
    size_t sn;
    s = get_blob(db, "SELECT immu_state()", &sn);
    CHECK(s && sn > 34 && !memcmp(s + sn - 32, ix_txs[IX_TX_COUNT - 1].alh, 32), "immu_state Alh of the last transaction");
    free(s);
  }
  printf("part 3: vector script with the index on (expected bytes recorded from immudb): %s\n", same ? "entries identical" : "DIFFERS");
  sqlite3_close(db);
}

/* ---- 4. ledgers with the index on --------------------------------------- */

#define NKEYS 40
typedef struct {
  int state; /* 0 never written, 1 live, 2 deleted */
  char v[32];
} model_row;

static unsigned rng_state = 12345;
static unsigned rnd(void) {
  rng_state = rng_state * 1103515245u + 12345u;
  return (rng_state >> 8) & 0xffffff;
}

/* One random transaction over the model; commit or not. */
static void random_tx(sqlite3 *db, model_row *m, int txno, int commit, int use_savepoint) {
  model_row saved[NKEYS + 1], before_sp[NKEYS + 1];
  int ops = 1 + (int)(rnd() % 5), i, sp_open = 0;
  char sql[200];
  memcpy(saved, m, sizeof saved);
  MUST(db, "BEGIN");
  for (i = 0; i < ops; i++) {
    int id = 1 + (int)(rnd() % NKEYS);
    if (use_savepoint && i == ops / 2 && !sp_open) {
      MUST(db, "SAVEPOINT sp");
      memcpy(before_sp, m, sizeof before_sp);
      sp_open = 1;
    }
    if (m[id].state != 1) {
      snprintf(m[id].v, sizeof m[id].v, "v%d_%d", txno, i);
      snprintf(sql, sizeof sql, "INSERT INTO t VALUES (%d, '%s')", id, m[id].v);
      MUST(db, sql);
      m[id].state = 1;
    } else if (rnd() % 3) {
      snprintf(m[id].v, sizeof m[id].v, "u%d_%d", txno, i);
      snprintf(sql, sizeof sql, "UPDATE t SET v = '%s' WHERE id = %d", m[id].v, id);
      MUST(db, sql);
      if (rnd() % 4 == 0) { /* the same key twice in one transaction */
        snprintf(m[id].v, sizeof m[id].v, "w%d_%d", txno, i);
        snprintf(sql, sizeof sql, "UPDATE t SET v = '%s' WHERE id = %d", m[id].v, id);
        MUST(db, sql);
      }
    } else {
      snprintf(sql, sizeof sql, "DELETE FROM t WHERE id = %d", id);
      MUST(db, sql);
      m[id].state = 2;
    }
  }
  if (sp_open) {
    MUST(db, "ROLLBACK TO sp; RELEASE sp");
    memcpy(m, before_sp, sizeof before_sp);
  }
  if (commit) {
    MUST(db, "COMMIT");
  } else {
    MUST(db, "ROLLBACK");
    memcpy(m, saved, sizeof saved);
  }
}

static void check_headers_carry_root(sqlite3 *db, sqlite3_int64 from, const char *what) {
  sqlite3_int64 last = one_int(db, "SELECT max(tx_id) FROM _immu_tx"), t;
  int bad = 0;
  for (t = 1; t <= last; t++) {
    tx_hdr h;
    uint8_t alh[32];
    if (tx_compute(conn_of(db), t, &h, alh) != SQLITE_OK || h.has_root != (t >= from) ||
        (int)h.h.md_len != (t >= from ? IMMU_INDEX_MD_LEN : 0))
      bad++;
  }
  CHECK(!bad, "%s: %d headers with the wrong metadata", what, bad);
}

/* immu_verifiable_tx with the md in headers, checked by the C verifier. */
static void check_vtx(sqlite3 *db, const char *what) {
  sqlite3_int64 last = one_int(db, "SELECT max(tx_id) FROM _immu_tx"), t, s;
  immu_expect ex;
  int bad = 0, n = 0;
  memset(&ex, 0, sizeof ex);
  ex.db_name = "idx";
  for (t = 1; t <= last; t += 3)
    for (s = 0; s <= last; s += 4) {
      char sql[100];
      unsigned char *m;
      size_t mn;
      immu_state tr, nx;
      tx_hdr h;
      memset(&tr, 0, sizeof tr);
      if (s) {
        tx_compute(conn_of(db), s, &h, tr.alh);
        tr.tx_id = (uint64_t)s;
      }
      snprintf(sql, sizeof sql, "SELECT immu_verifiable_tx(%lld, %lld)", t, s);
      m = get_blob(db, sql, &mn);
      n++;
      if (!m || !immu_verify_tx(m, mn, &ex, (uint64_t)t, &tr, &nx)) {
        if (bad++ < 3) printf("  vtx %lld since %lld: %s\n", t, s, m ? immu_verify_last_error() : g_err);
      }
      free(m);
    }
  CHECK(!bad, "%s: %d of %d VerifiableTx with index md rejected", what, bad, n);
}

static void tx_alh(sqlite3 *db, sqlite3_int64 t, uint8_t out[32]) {
  tx_hdr h;
  if (tx_compute(conn_of(db), t, &h, out) != SQLITE_OK) memset(out, 0xee, 32);
}

/* ---- 5. latest ------------------------------------------------------------ */

static uint8_t g_priv[32], g_pub[65];
static int test_signer(void *ctx, const uint8_t digest[32], uint8_t *sig, size_t *sig_len, uint8_t pub[65]) {
  (void)ctx;
  *sig_len = immu_ecdsa_sign(g_priv, digest, sig);
  memcpy(pub, g_pub, 65);
  return *sig_len ? 0 : 1;
}

/* Fill an expectation for t(id, v) row id from the model; mode 0 = as the
   model says, 1 = deleted without value, 2 = wrong value. */
typedef struct {
  immu_expect ex;
  immu_key_column kc;
  immu_value pk;
  immu_column_value row[2];
} expect_buf;

static void make_expect(expect_buf *e, const model_row *m, int id, int signed_, int mode) {
  memset(e, 0, sizeof *e);
  e->ex.db_name = "idx";
  e->ex.db_id = 1;
  e->ex.table_id = 1;
  e->kc.col_id = 1;
  e->kc.type = IMMU_V_INTEGER;
  e->ex.pk_cols = &e->kc;
  e->pk.type = IMMU_V_INTEGER;
  e->pk.i = id;
  e->ex.pk = &e->pk;
  e->ex.pk_count = 1;
  if (signed_) {
    e->ex.public_key = g_pub;
    e->ex.public_key_len = 65;
  }
  if (m[id].state == 0) return;
  e->ex.deleted = m[id].state == 2;
  if (mode == 1 && e->ex.deleted) return;
  e->row[0].col_id = 1;
  e->row[0].v = e->pk;
  e->row[1].col_id = 2;
  e->row[1].v.type = IMMU_V_VARCHAR;
  e->row[1].v.p = (const uint8_t *)m[id].v;
  e->row[1].v.n = strlen(m[id].v) - (mode == 2 ? 1 : 0);
  e->ex.row = e->row;
  e->ex.row_count = 2;
}

static unsigned char *latest_msg(sqlite3 *db, int id, sqlite3_int64 trusted, size_t *n) {
  char sql[120];
  snprintf(sql, sizeof sql, "SELECT immu_verifiable_latest('t', %d, %lld)", id, trusted);
  return get_blob(db, sql, n);
}

/* Remove top-level field `num` (single-byte tags) from a message. */
static size_t drop_field(const unsigned char *m, size_t n, int num, unsigned char *out) {
  size_t off = 0, o = 0;
  while (off < n) {
    int tag = m[off];
    size_t start = off, len = 0;
    int shift = 0;
    off++;
    while (off < n) {
      len |= (size_t)(m[off] & 0x7f) << shift;
      shift += 7;
      if (!(m[off++] & 0x80)) break;
    }
    off += len;
    if ((tag >> 3) != num) {
      memcpy(out + o, m + start, off - start);
      o += off - start;
    }
  }
  return o;
}

static void latest_checks(sqlite3 *db, const model_row *m, int signed_, int proven, const char *what) {
  sqlite3_int64 last = one_int(db, "SELECT max(tx_id) FROM _immu_tx");
  int id, seen[4] = {0, 0, 0, 0}, bad = 0;
  uint8_t alh_last[32];
  tx_alh(db, last, alh_last);
  for (id = 1; id <= NKEYS + 2; id++) {
    model_row mm[NKEYS + 3];
    expect_buf e;
    unsigned char *msg;
    size_t n;
    immu_state tr, nx;
    immu_latest_result out;
    int want = 0, ok, flags;
    sqlite3_int64 trusted;
    memset(mm, 0, sizeof mm);
    memcpy(mm, m, (NKEYS + 1) * sizeof *m); /* ids above NKEYS: never written */
    want = mm[id].state == 0 ? IMMU_LATEST_ABSENT : mm[id].state == 1 ? IMMU_LATEST_PRESENT : IMMU_LATEST_DELETED;
    for (trusted = 0; trusted <= last; trusted += (last / 3 > 0 ? last / 3 : 1)) {
      memset(&tr, 0, sizeof tr);
      if (trusted) {
        tr.tx_id = (uint64_t)trusted;
        tx_alh(db, trusted, tr.alh);
      }
      msg = latest_msg(db, id, trusted, &n);
      if (!msg) {
        CHECK(0, "%s: immu_verifiable_latest(%d, %lld): %s", what, id, trusted, g_err);
        continue;
      }
      make_expect(&e, mm, id, signed_, 0);
      memset(&nx, 0, sizeof nx);
      ok = immu_verify_latest(msg, n, &e.ex, 0, &tr, &nx, &out);
      if (!ok || (int)out.status != want || (int)out.strength != (proven ? IMMU_LATEST_PROVEN : IMMU_LATEST_CLAIMED) ||
          nx.tx_id != (uint64_t)last || memcmp(nx.alh, alh_last, 32) || out.state.tx_id != nx.tx_id) {
        if (bad++ < 5) printf("  %s id %d trusted %lld: %s\n", what, id, trusted, immu_verify_last_error());
      }
      seen[want]++;
      /* flags */
      flags = immu_verify_latest(msg, n, &e.ex, IMMU_REQUIRE_PROOF, &tr, &nx, &out);
      CHECK(flags == proven, "%s id %d: IMMU_REQUIRE_PROOF %s", what, id, proven ? "rejected a proof" : "accepted a claim");
      /* deleted without the value */
      if (want == IMMU_LATEST_DELETED) {
        expect_buf e1;
        make_expect(&e1, mm, id, signed_, 1);
        CHECK(immu_verify_latest(msg, n, &e1.ex, 0, &tr, &nx, &out) && out.status == IMMU_LATEST_DELETED,
              "%s id %d: deleted without value: %s", what, id, immu_verify_last_error());
      }
      /* wrong expectations */
      if (want == IMMU_LATEST_PRESENT) {
        expect_buf e2;
        model_row gone[NKEYS + 3];
        make_expect(&e2, mm, id, signed_, 2);
        CHECK(!immu_verify_latest(msg, n, &e2.ex, 0, &tr, &nx, &out), "%s id %d: wrong value accepted", what, id);
        memcpy(gone, mm, sizeof gone);
        gone[id].state = 0;
        make_expect(&e2, gone, id, signed_, 0);
        CHECK(!immu_verify_latest(msg, n, &e2.ex, 0, &tr, &nx, &out), "%s id %d: present key accepted as absent", what, id);
        gone[id].state = 2;
        make_expect(&e2, gone, id, signed_, 1);
        CHECK(!immu_verify_latest(msg, n, &e2.ex, 0, &tr, &nx, &out), "%s id %d: live key accepted as deleted", what, id);
      }
      if (want == IMMU_LATEST_ABSENT) {
        expect_buf e2;
        model_row fake[NKEYS + 3];
        memcpy(fake, mm, sizeof fake);
        fake[id].state = 2;
        make_expect(&e2, fake, id, signed_, 1);
        CHECK(!immu_verify_latest(msg, n, &e2.ex, 0, &tr, &nx, &out), "%s id %d: absent key accepted as deleted", what, id);
      }
      /* the entry withheld */
      if (want != IMMU_LATEST_ABSENT) {
        unsigned char *cut = malloc(n);
        size_t cn = drop_field(msg, n, 4, cut);
        expect_buf e3;
        model_row gone[NKEYS + 3];
        memcpy(gone, mm, sizeof gone);
        gone[id].state = 0;
        make_expect(&e3, gone, id, signed_, 0);
        CHECK(cn < n && !immu_verify_latest(cut, cn, &e3.ex, 0, &tr, &nx, &out), "%s id %d: withheld entry accepted as absent",
              what, id);
        free(cut);
      }
      /* trusted state with a wrong Alh */
      if (trusted) {
        immu_state t2 = tr;
        t2.alh[0] ^= 1;
        CHECK(!immu_verify_latest(msg, n, &e.ex, 0, &t2, &nx, &out), "%s id %d: forked trusted state accepted", what, id);
      }
      free(msg);
    }
  }
  CHECK(!bad, "%s: %d latest answers rejected or wrong", what, bad);
  CHECK(seen[1] && seen[2] && seen[3], "%s: statuses covered present %d deleted %d absent %d", what, seen[1], seen[2], seen[3]);
}

/* Byte flips of one answer never produce a different accepted answer. */
static void latest_flips(sqlite3 *db, const model_row *m, int id, int signed_, const char *what) {
  expect_buf e;
  unsigned char *msg, *x;
  size_t n, k;
  immu_state tr, nx;
  immu_latest_result out, ref;
  long passed = 0, wrong = 0;
  memset(&tr, 0, sizeof tr);
  tr.tx_id = 2;
  tx_alh(db, 2, tr.alh);
  msg = latest_msg(db, id, 2, &n);
  make_expect(&e, m, id, signed_, 0);
  if (!msg || !immu_verify_latest(msg, n, &e.ex, 0, &tr, &nx, &ref)) {
    CHECK(0, "%s: flips: base answer fails: %s", what, immu_verify_last_error());
    free(msg);
    return;
  }
  x = malloc(n);
  for (k = 0; k < n; k++) {
    memcpy(x, msg, n);
    x[k] ^= 0x01;
    if (immu_verify_latest(x, n, &e.ex, 0, &tr, &nx, &out)) {
      passed++;
      if (out.status != ref.status || out.entry_tx != ref.entry_tx || out.state.tx_id != ref.state.tx_id ||
          memcmp(out.state.alh, ref.state.alh, 32))
        wrong++;
    }
  }
  CHECK(wrong == 0, "%s: %ld byte flips gave another accepted answer", what, wrong);
  printf("  %s: %zu byte flips, %ld still verify with the same answer (ignored column-name map fields), 0 wrong\n", what,
         n, passed);
  free(x);
  free(msg);
}

/* Top-level field `num` of a message (first occurrence): pointer and length
   of the whole field (tag, length, content). */
static const unsigned char *find_field(const unsigned char *m, size_t n, int num, size_t *flen) {
  size_t off = 0;
  while (off < n) {
    int tag = m[off];
    size_t start = off, len = 0;
    int shift = 0;
    off++;
    while (off < n) {
      len |= (size_t)(m[off] & 0x7f) << shift;
      shift += 7;
      if (!(m[off++] & 0x80)) break;
    }
    off += len;
    if ((tag >> 3) == num) {
      *flen = off - start;
      return m + start;
    }
  }
  *flen = 0;
  return 0;
}

static void put_len_field(unsigned char *out, size_t *o, int num, const unsigned char *p, size_t n) {
  size_t v = n;
  out[(*o)++] = (unsigned char)(num << 3 | 2);
  do {
    out[*o] = (unsigned char)(v & 0x7f);
    v >>= 7;
    if (v) out[*o] |= 0x80;
    (*o)++;
  } while (v);
  memcpy(out + *o, p, n);
  *o += n;
}

/* Splices that only the latest-specific checks can catch: an older entry
   (genuinely included and proven up to S) with the current index proof,
   and a signed claim in place of the index proof while S carries a root.
   Leaves the ledger as it was (the forgery is built inside a rolled-back
   transaction). */
static void latest_splices(sqlite3 *db, const char *what) {
  immu_conn *cs = conn_of(db);
  sqlite3_int64 Y, S;
  unsigned char *m, *f5, *forged, *claim;
  size_t mn, f5n, cn, o = 0, fl;
  buf old = {0, 0, 0, 0}, rk = {0, 0, 0, 0};
  struct table_def *td;
  const char *err = 0;
  int rc = SQLITE_OK;
  expect_buf e;
  model_row mm[NKEYS + 3];
  immu_state tr, nx;
  immu_latest_result out;
  MUST(db, "INSERT OR REPLACE INTO t VALUES (7, 'splice-old')");
  MUST(db, "UPDATE t SET v = 'splice-new' WHERE id = 7");
  Y = one_int(db, "SELECT max(tx_id) FROM _immu_tx");
  MUST(db, "INSERT OR REPLACE INTO t VALUES (8, 'a'); INSERT OR REPLACE INTO t VALUES (9, 'b');");
  S = one_int(db, "SELECT max(tx_id) FROM _immu_tx");
  m = latest_msg(db, 7, 0, &mn);
  f5 = (unsigned char *)find_field(m, mn, 5, &f5n);
  /* The older entry of id 7, proven up to S: hide tx Y's entry for a moment. */
  MUST(db, "BEGIN; DROP TRIGGER _immu_entries_bd;");
  {
    char sql[120];
    snprintf(sql, sizeof sql, "DELETE FROM _immu_entries WHERE tx_id = %lld AND table_id = 1", Y);
    MUST(db, sql);
  }
  buf_u8(&rk, IMMU_SQL_PREFIX);
  buf_put(&rk, "R.", 2);
  buf_u32(&rk, 1);
  buf_u32(&rk, 1);
  buf_u32(&rk, 0);
  buf_u8(&rk, 0x80);
  buf_u64(&rk, (uint64_t)7 ^ ((uint64_t)1 << 63));
  td = table_of(cs, 1, &err, &rc);
  CHECK(td && pb_sql_entry(cs, &old, 0, "t", td, 1, &rk, S) == SQLITE_OK, "%s: building the older entry", what);
  MUST(db, "ROLLBACK");
  forged = malloc(mn + old.n + 16);
  o = drop_field(m, mn, 4, forged);
  o = drop_field(forged, o, 5, forged);
  put_len_field(forged, &o, 4, old.p, old.n);
  memcpy(forged + o, f5, f5n);
  o += f5n;
  memset(mm, 0, sizeof mm);
  mm[7].state = 1;
  snprintf(mm[7].v, sizeof mm[7].v, "splice-old");
  make_expect(&e, mm, 7, 0, 0);
  memset(&tr, 0, sizeof tr);
  CHECK(!immu_verify_latest(forged, o, &e.ex, 0, &tr, &nx, &out) && strstr(immu_verify_last_error(), "newer entry"),
        "%s: older entry with the current index proof accepted (%s)", what, immu_verify_last_error());
  /* Control: the same splice with the honest entry verifies. */
  snprintf(mm[7].v, sizeof mm[7].v, "splice-new");
  make_expect(&e, mm, 7, 0, 0);
  CHECK(immu_verify_latest(m, mn, &e.ex, 0, &tr, &nx, &out), "%s: honest answer: %s", what, immu_verify_last_error());
  /* A signed claim instead of the index proof while S carries a root. */
  immu_set_signer(db, test_signer, 0);
  free(m);
  m = latest_msg(db, 7, 0, &mn);
  claim = get_blob(db, "SELECT immu_latest_claim('t', 7)", &cn);
  fl = drop_field(m, mn, 5, forged);
  put_len_field(forged, &fl, 6, claim, cn);
  make_expect(&e, mm, 7, 1, 0);
  CHECK(immu_verify_latest(m, mn, &e.ex, 0, &tr, &nx, &out), "%s: signed honest answer: %s", what, immu_verify_last_error());
  CHECK(!immu_verify_latest(forged, fl, &e.ex, 0, &tr, &nx, &out) && strstr(immu_verify_last_error(), "index root"),
        "%s: claim accepted although S carries an index root (%s)", what, immu_verify_last_error());
  immu_set_signer(db, 0, 0);
  free(m);
  free(claim);
  free(forged);
  buf_free(&old);
  buf_free(&rk);
}

static void part_ledgers(const char *dir) {
  model_row m[NKEYS + 1];
  sqlite3 *db;
  int i;
  uint8_t r1[32], r2[32];
  char what[64];

  /* A: index from immu_init. */
  memset(m, 0, sizeof m);
  db = open_db(dir, "index_a");
  MUST_FAIL(db, "SELECT immu_init('idx', '{\"index\": 1}')", "true or false");
  MUST_FAIL(db, "SELECT immu_init('idx', '{\"indx\": true}')", "unknown option");
  MUST_FAIL(db, "SELECT immu_init('idx', '[1]')", "JSON object");
  MUST(db, "SELECT immu_init('idx', '{\"index\": true}')");
  CHECK(one_int(db, "SELECT value FROM _immu_meta WHERE key = 'index_from_tx'") == 1, "index_from_tx 1");
  MUST(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT) STRICT; SELECT immu_enable('t');");
  check_tree(db, "A after enable");
  for (i = 0; i < 80; i++) {
    int commit = rnd() % 6 != 0, sp = rnd() % 4 == 0;
    cur_root(db, r1);
    random_tx(db, m, i, commit, sp);
    if (!commit) {
      cur_root(db, r2);
      CHECK(!memcmp(r1, r2, 32), "A tx %d: ROLLBACK did not restore the tree", i);
    }
    snprintf(what, sizeof what, "A step %d", i);
    check_tree(db, what);
  }
  /* explicit savepoint round trip on a new key */
  cur_root(db, r1);
  MUST(db, "BEGIN; SAVEPOINT a; INSERT INTO t VALUES (1000, 'x'); ROLLBACK TO a; RELEASE a; COMMIT;");
  cur_root(db, r2);
  CHECK(!memcmp(r1, r2, 32), "A: savepoint rollback did not restore the tree");
  check_finalized_roots(db, 1, "A");
  check_headers_carry_root(db, 1, "A");
  check_vtx(db, "A");
  audit_clean(db, "A");
  latest_checks(db, m, 0, 1, "A latest (index, unsigned)");
  for (i = 1; i <= NKEYS && m[i].state != 1; i++) {
  }
  latest_flips(db, m, i, 0, "A latest present");
  for (i = 1; i <= NKEYS && m[i].state != 2; i++) {
  }
  if (i <= NKEYS) latest_flips(db, m, i, 0, "A latest deleted");
  /* Signed, with the index: proven and signed. */
  immu_ecdsa_make_key(g_priv, g_pub);
  immu_set_signer(db, test_signer, 0);
  latest_checks(db, m, 1, 1, "A latest (index, signed)");
  immu_set_signer(db, 0, 0);
  /* A stale answer against a newer trusted state. */
  {
    size_t n;
    unsigned char *old = latest_msg(db, 1, 0, &n);
    expect_buf e;
    immu_state tr, nx;
    immu_latest_result out;
    model_row mm[NKEYS + 1];
    MUST(db, "INSERT OR REPLACE INTO t VALUES (1, 'newest')");
    memcpy(mm, m, sizeof mm);
    make_expect(&e, mm, 1, 0, 0);
    tr.tx_id = (uint64_t)one_int(db, "SELECT max(tx_id) FROM _immu_tx");
    tx_alh(db, (sqlite3_int64)tr.tx_id, tr.alh);
    CHECK(old && !immu_verify_latest(old, n, &e.ex, 0, &tr, &nx, &out), "A: stale answer accepted against a newer state");
    free(old);
    m[1].state = 1;
    snprintf(m[1].v, sizeof m[1].v, "newest");
    check_tree(db, "A after REPLACE");
  }
  latest_splices(db, "A splices");
  m[7].state = 1;
  snprintf(m[7].v, sizeof m[7].v, "splice-new");
  m[8].state = 1;
  snprintf(m[8].v, sizeof m[8].v, "a");
  m[9].state = 1;
  snprintf(m[9].v, sizeof m[9].v, "b");
  check_tree(db, "A after splices");
  /* Audit tamper: the index rows, then repair by rollback. */
  MUST(db, "BEGIN; UPDATE _immu_index SET data = substr(data, 1, length(data) - 32) || zeroblob(32)"
           " WHERE id = (SELECT max(id) FROM _immu_index)");
  CHECK(audit_count(db, "= 'index'") > 0, "A: tampered index node not reported");
  MUST(db, "ROLLBACK");
  MUST(db, "BEGIN; DELETE FROM _immu_index WHERE id = (SELECT max(id) FROM _immu_index)");
  CHECK(audit_count(db, "= 'index'") > 0, "A: removed chunk not reported");
  MUST(db, "ROLLBACK");
  MUST(db, "BEGIN; INSERT INTO _immu_index VALUES (1 << 62, zeroblob(32))");
  CHECK(audit_count(db, "= 'index'") > 0, "A: row whose id is no chunk not reported");
  MUST(db, "ROLLBACK");
  MUST(db, "BEGIN; INSERT INTO _immu_index VALUES ((9 << 56) | 1, zeroblob(32))");
  CHECK(audit_count(db, "= 'index'") > 0, "A: chunk row without a node not reported");
  MUST(db, "ROLLBACK");
  MUST(db, "BEGIN; UPDATE _immu_index SET data = data || x'00' WHERE id = (SELECT max(id) FROM _immu_index)");
  CHECK(audit_count(db, "= 'index'") > 0, "A: non-canonical chunk encoding not reported");
  MUST(db, "ROLLBACK");
  MUST(db, "BEGIN; UPDATE _immu_index SET id = id + 1 WHERE id = (SELECT max(id) FROM _immu_index)");
  CHECK(audit_count(db, "= 'index'") > 0, "A: chunk under another id not reported");
  MUST(db, "ROLLBACK");
  MUST(db, "BEGIN; INSERT INTO _immu_index_deep VALUES (x'00', (SELECT data FROM _immu_index WHERE id = 0))");
  CHECK(audit_count(db, "= 'index'") > 0, "A: row in the deep table that is no deep chunk not reported");
  MUST(db, "ROLLBACK");
  MUST(db, "BEGIN; DROP TRIGGER _immu_tx_bu; UPDATE _immu_tx SET index_root = zeroblob(32) WHERE tx_id = 5");
  CHECK(audit_count(db, "= 'index'") > 0 && audit_count(db, "= 'alh'") > 0, "A: tampered index_root not reported (index and alh)");
  MUST(db, "ROLLBACK");
  MUST(db, "BEGIN; DROP TRIGGER _immu_meta_bd; DELETE FROM _immu_meta WHERE key = 'index'");
  CHECK(audit_count(db, "= 'index'") > 0, "A: index meta removed not reported");
  MUST(db, "ROLLBACK");
  audit_clean(db, "A after tamper rollbacks");
  sqlite3_close(db);

  /* An index in the layout of older development builds (one row per node)
     is refused with a message, for writes and for immu_index_enable. */
  {
    char path[1024];
    snprintf(path, sizeof path, "%s/index_a.db", dir);
    CHECK(sqlite3_open(path, &db) == SQLITE_OK && immu_register(db) == SQLITE_OK, "A: reopen");
    MUST(db, "BEGIN; DROP TABLE _immu_index_deep; DROP TABLE _immu_index;"
             " CREATE TABLE _immu_index (depth INTEGER NOT NULL, path BLOB NOT NULL, hash BLOB NOT NULL, key_hash BLOB,"
             " leaf_value BLOB, PRIMARY KEY (path)) WITHOUT ROWID;");
    MUST_FAIL(db, "INSERT INTO t VALUES (9001, 'old layout')", "older development build");
    CHECK(audit_count(db, "= 'index'") == 1, "A: old layout with the index on is one audit finding");
    MUST(db, "ROLLBACK");
    sqlite3_close(db);
    /* With the index off the old table is empty and unused: writes work, the
       audit reports the two tables under `shadow` and nothing under `index`,
       and turning the index on is refused. */
    db = open_db(dir, "index_old");
    MUST(db, "SELECT immu_init('old'); CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT) STRICT; SELECT immu_enable('t');");
    MUST(db, "DROP TABLE _immu_index_deep; DROP TABLE _immu_index;"
             " CREATE TABLE _immu_index (depth INTEGER NOT NULL, path BLOB NOT NULL, hash BLOB NOT NULL, key_hash BLOB,"
             " leaf_value BLOB, PRIMARY KEY (path)) WITHOUT ROWID;");
    MUST(db, "INSERT INTO t VALUES (1, 'a'); INSERT INTO t VALUES (2, 'b');");
    CHECK(audit_count(db, "= 'shadow'") == 2 && audit_count(db, "= 'index'") == 0 && audit_count(db, "IS NOT NULL") == 2,
          "old layout, index off: audit should report the two index tables and nothing else");
    MUST_FAIL(db, "SELECT immu_index_enable()", "older development build");
    MUST(db, "INSERT INTO t VALUES (3, 'c')");
    CHECK(audit_count(db, "IS NOT NULL") == 2, "old layout, index off, after the refused enable: two findings");
    sqlite3_close(db);
  }

  /* B: an existing ledger, then immu_index_enable. */
  memset(m, 0, sizeof m);
  rng_state = 777;
  db = open_db(dir, "index_b");
  MUST(db, "SELECT immu_init('idx')");
  MUST(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT) STRICT; SELECT immu_enable('t');");
  for (i = 0; i < 25; i++) random_tx(db, m, i, 1, 0);
  CHECK(one_int(db, "SELECT count(*) FROM _immu_index") + one_int(db, "SELECT count(*) FROM _immu_index_deep") == 0,
        "B: no index rows while off");
  audit_clean(db, "B before enable");
  {
    sqlite3_int64 L = one_int(db, "SELECT max(tx_id) FROM _immu_tx");
    uint8_t alh_before[32], alh_after[32];
    tx_alh(db, L, alh_before);
    MUST_FAIL(db, "BEGIN; INSERT INTO t VALUES (500, 'z'); SELECT immu_index_enable();", "before any ledgered change");
    MUST(db, "ROLLBACK");
    MUST(db, "BEGIN; SELECT immu_index_enable(); ROLLBACK;");
    CHECK(one_int(db, "SELECT count(*) FROM _immu_index") == 0 && one_int(db, "SELECT count(*) FROM _immu_meta WHERE key = 'index'") == 0,
          "B: rolled-back enable left nothing");
    CHECK(one_int(db, "SELECT alh IS NULL FROM _immu_tx WHERE tx_id = (SELECT max(tx_id) FROM _immu_tx)") == 1,
          "B: rolled-back enable did not finalize");
    CHECK(one_int(db, "SELECT immu_index_enable()") == 1, "B: enable returns 1");
    CHECK(one_int(db, "SELECT immu_index_enable()") == 0, "B: second enable returns 0");
    CHECK(one_int(db, "SELECT value FROM _immu_meta WHERE key = 'index_from_tx'") == L + 1, "B: index_from_tx = L + 1");
    tx_alh(db, L, alh_after);
    CHECK(!memcmp(alh_before, alh_after, 32), "B: last transaction's Alh changed by enabling");
    CHECK(one_int(db, "SELECT alh IS NOT NULL AND index_root IS NULL FROM _immu_tx WHERE tx_id = (SELECT max(tx_id) FROM _immu_tx)") == 1,
          "B: last transaction finalized without a root");
    check_tree(db, "B after enable");
    audit_clean(db, "B right after enable");
    /* The window: S has no root yet; without a signer there is no evidence. */
    {
      size_t n;
      unsigned char *msg = latest_msg(db, 1, 0, &n);
      expect_buf e;
      immu_state tr, nx;
      immu_latest_result out;
      memset(&tr, 0, sizeof tr);
      make_expect(&e, m, 1, 0, 0);
      CHECK(msg && !immu_verify_latest(msg, n, &e.ex, 0, &tr, &nx, &out) && strstr(immu_verify_last_error(), "neither"),
            "B: answer without index root or claim accepted (%s)", immu_verify_last_error());
      free(msg);
    }
    MUST(db, "BEGIN; SELECT immu_index_enable(); INSERT INTO t VALUES (501, 'first with root'); COMMIT;");
    m[0].state = 0; /* id 501 is outside the model; fine */
    for (i = 25; i < 50; i++) random_tx(db, m, i, rnd() % 5 != 0, rnd() % 3 == 0);
    check_tree(db, "B after more transactions");
    check_finalized_roots(db, L + 1, "B");
    check_headers_carry_root(db, L + 1, "B");
    check_vtx(db, "B (across the enabling point)");
    audit_clean(db, "B");
    latest_checks(db, m, 0, 1, "B latest (index enabled later)");
  }
  sqlite3_close(db);

  /* D (Phase 4b): chunked backfill with the index on; each immu_backfill
     call applies its chunk's index changes as one batch. Rows changed by
     triggers during the window, a rolled-back backfill call, and a
     savepoint around one. */
  db = open_db(dir, "index_d");
  MUST(db, "SELECT immu_init('idx', '{\"index\": true}')");
  MUST(db, "CREATE TABLE big (id INTEGER PRIMARY KEY, v TEXT) STRICT;"
           " WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 2500)"
           " INSERT INTO big SELECT i, 'row ' || i FROM c;");
  MUST(db, "SELECT immu_enable('big', 'versioned', '{\"backfill\": \"chunked\"}')");
  MUST(db, "UPDATE big SET v = 'changed in the window' WHERE id IN (7, 1500, 2499)");
  MUST(db, "INSERT INTO big VALUES (3000, 'new in the window')");
  MUST(db, "BEGIN; SELECT immu_backfill('big'); ROLLBACK;");
  check_tree(db, "D after a rolled-back backfill call");
  MUST(db, "BEGIN; SAVEPOINT s; SELECT immu_backfill('big'); ROLLBACK TO s; RELEASE s; COMMIT;");
  check_tree(db, "D after a backfill call rolled back to a savepoint");
  {
    long long n, calls = 0;
    while ((n = one_int(db, "SELECT immu_backfill('big')")) > 0) {
      calls++;
      check_tree(db, "D during backfill");
    }
    CHECK(calls >= 3, "D: backfill took %lld calls", calls);
  }
  MUST(db, "UPDATE big SET v = 'after backfill' WHERE id = 1");
  check_tree(db, "D after backfill");
  check_finalized_roots(db, 1, "D");
  check_headers_carry_root(db, 1, "D");
  audit_clean(db, "D");
  sqlite3_close(db);

  /* C: index off, signer: claims. */
  memset(m, 0, sizeof m);
  rng_state = 4242;
  db = open_db(dir, "index_c");
  immu_set_signer(db, test_signer, 0);
  MUST(db, "SELECT immu_init('idx')");
  MUST(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT) STRICT; SELECT immu_enable('t');");
  for (i = 0; i < 30; i++) random_tx(db, m, i, 1, 0);
  check_headers_carry_root(db, 1000000, "C (index off: no md)");
  latest_checks(db, m, 1, 0, "C latest (claim)");
  latest_flips(db, m, 1, 1, "C latest claim");
  /* Unsigned and index off: no evidence, rejected. */
  immu_set_signer(db, 0, 0);
  {
    size_t n;
    unsigned char *msg = latest_msg(db, 1, 0, &n);
    expect_buf e;
    immu_state tr, nx;
    immu_latest_result out;
    memset(&tr, 0, sizeof tr);
    make_expect(&e, m, 1, 0, 0);
    CHECK(msg && !immu_verify_latest(msg, n, &e.ex, 0, &tr, &nx, &out), "C: unsigned answer without index accepted");
    free(msg);
  }
  MUST_FAIL(db, "SELECT immu_verifiable_latest('t', 1, 999)", "bad arguments");
  MUST_FAIL(db, "SELECT immu_verifiable_latest('nope', 1, 0)", "not ledgered");
  MUST_FAIL(db, "BEGIN IMMEDIATE; SELECT immu_verifiable_latest('t', 1, 0)", "write transaction");
  MUST(db, "ROLLBACK");
  audit_clean(db, "C");
  sqlite3_close(db);
  printf("part 4/5: ledgers with the index from init, enabled later, and claims: done\n");
}

/* ---- bench ------------------------------------------------------------- */

static double bench_one(const char *dir, int index, int n) {
  sqlite3 *db = open_db(dir, index ? "bench_on" : "bench_off");
  clock_t t0;
  int i;
  sqlite3_stmt *st;
  run(db, "PRAGMA journal_mode = WAL; PRAGMA fullfsync = OFF;");
  run(db, index ? "SELECT immu_init('b', '{\"index\": true}')" : "SELECT immu_init('b')");
  run(db, "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT) STRICT; SELECT immu_enable('t');");
  sqlite3_prepare_v2(db, "INSERT INTO t VALUES (?1, ?2)", -1, &st, 0);
  t0 = clock();
  for (i = 0; i < n; i++) {
    sqlite3_bind_int(st, 1, i + 1);
    sqlite3_bind_text(st, 2, "some value of a row", -1, SQLITE_STATIC);
    if (sqlite3_step(st) != SQLITE_DONE) printf("bench insert failed: %s\n", sqlite3_errmsg(db));
    sqlite3_reset(st);
  }
  sqlite3_finalize(st);
  {
    double cpu = (double)(clock() - t0) / CLOCKS_PER_SEC;
    printf("bench: index %s, %d single-row transactions: %.3f s CPU, %.1f us/row, %lld index rows\n", index ? "on " : "off", n,
           cpu, cpu * 1e6 / n, one_int(db, "SELECT count(*) FROM _immu_index"));
    sqlite3_close(db);
    return cpu * 1e6 / n;
  }
}

int main(int argc, char **argv) {
  if (argc < 2) return 2;
  if (argc > 2 && (!strcmp(argv[2], "bench-on") || !strcmp(argv[2], "bench-off"))) {
    bench_one(argv[1], !strcmp(argv[2], "bench-on"), argc > 3 ? atoi(argv[3]) : 10000);
    return 0;
  }
  if (argc > 2 && !strcmp(argv[2], "bench")) {
    int n = argc > 3 ? atoi(argv[3]) : 10000, r;
    double off = 0, on = 0;
    for (r = 0; r < 3; r++) {
      off += bench_one(argv[1], 0, n);
      on += bench_one(argv[1], 1, n);
    }
    printf("bench: mean over 3 runs: off %.1f us/row, on %.1f us/row, index cost %.1f us per changed row\n", off / 3, on / 3,
           (on - off) / 3);
    return 0;
  }
  printf("SQLite %s\n", sqlite3_libversion());
  part_kat();
  part_md();
  printf("part 2: metadata form: done\n");
  part_vectors(argv[1]);
  part_ledgers(argv[1]);
#ifdef IMMU_IDX_CACHE_CHECK
  CHECK(idx_cache_hits > 1000, "the decoded-chunk cache was used (%ld hits)", idx_cache_hits);
  printf("decoded-chunk cache: %ld hits, each checked against a fresh decode\n", idx_cache_hits);
#endif
  printf("test_index: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
