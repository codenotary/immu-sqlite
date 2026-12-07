/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Checks the outputs of the wrapper harnesses (decisions phase5.md §2), using
 * only the standalone verifier (build/dist/immu_verify.c, no SQLite):
 *
 *   wrapcheck OUT_FILE...
 *
 * For each file (k=v lines from report.sql):
 *  - every check of checks.tsv passed (checks=n/n);
 *  - immu_audit returned 0 rows;
 *  - the table holds exactly the rows scenario.sql leaves behind;
 *  - immu_state() decodes, names database "wrappers" and is at tx_count;
 *  - immu_verifiable_sql_get('orders', 1, 0) verifies with
 *    immu_verify_sql_entry against row 1's final value, and
 *    immu_verifiable_sql_get('orders', 2, 0) against row 2's deletion with its
 *    last value; both end at the published state (trust on first use);
 *  - immu_verifiable_sql_get('orders', 1, 2) verifies from the trusted state
 *    (2, immu_tx_alh(2)), so the consistency proof is checked as well;
 *  - the same three verified in SQL by the wrapper (sqlverify_*, through
 *    immu_verify_sql_entry / immu_verify_tx) end at the published state, and
 *    a wrong expectation gave NULL;
 *  - immu_check returned 0 rows, synchronous is FULL in WAL mode (set by the
 *    extension, P6), immu_version() reports IMMU_EXPECT_VERSION;
 * and across files: tx_count and the SHA-256 of the entries are identical.
 * Prints one canonical line per file. Exit status 0 only if everything holds.
 */
#include "immu_verify.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXF 32
#define DBNAME "wrappers"
#define ROWS "1:acme:130.0,3:initech:42.0"

#ifndef IMMU_EXPECT_VERSION
#error "build with -DIMMU_EXPECT_VERSION=\"x.y.z\""
#endif

typedef struct {
  char *wrapper, *checks, *sqlite_version, *tx_count, *table_id, *rows, *entries, *audit_rows, *state, *proof_live,
      *proof_deleted, *alh_tx2, *proof_since2, *version, *check_rows, *synchronous, *journal_mode, *sqlverify_live,
      *sqlverify_deleted, *sqlverify_since2, *sqlverify_wrong, *signed_state, *signer_pub;
} report;

static char *dup_str(const char *s) {
  char *d = malloc(strlen(s) + 1);
  if (!d) exit(2);
  strcpy(d, s);
  return d;
}

static int load(const char *path, report *r) {
  FILE *f = fopen(path, "rb");
  static char line[1 << 20];
  if (!f) return 0;
  memset(r, 0, sizeof *r);
  while (fgets(line, sizeof line, f)) {
    char *eq = strchr(line, '='), *nl = strchr(line, '\n');
    if (nl) *nl = 0;
    if (!eq) continue;
    *eq = 0;
#define K(name) \
  if (strcmp(line, #name) == 0) r->name = dup_str(eq + 1);
    K(wrapper) K(checks) K(sqlite_version) K(tx_count) K(table_id) K(rows) K(entries) K(audit_rows) K(state)
        K(proof_live) K(proof_deleted) K(alh_tx2) K(proof_since2) K(version) K(check_rows) K(synchronous)
            K(journal_mode) K(sqlverify_live) K(sqlverify_deleted) K(sqlverify_since2) K(sqlverify_wrong)
                K(signed_state) K(signer_pub)
#undef K
  }
  fclose(f);
  return 1;
}

static size_t unhex(const char *h, uint8_t **out) {
  size_t n = h ? strlen(h) / 2 : 0, i;
  uint8_t *b = malloc(n ? n : 1);
  if (!b) exit(2);
  for (i = 0; i < n; i++) {
    unsigned v;
    if (sscanf(h + 2 * i, "%2x", &v) != 1) {
      free(b);
      *out = 0;
      return 0;
    }
    b[i] = (uint8_t)v;
  }
  *out = b;
  return n;
}

static int varint(const uint8_t **p, const uint8_t *end, uint64_t *v) {
  int shift = 0;
  *v = 0;
  while (*p < end && shift < 64) {
    uint8_t c = *(*p)++;
    *v |= (uint64_t)(c & 0x7f) << shift;
    if (!(c & 0x80)) return 1;
    shift += 7;
  }
  return 0;
}

/* immudb schema.ImmutableState: 1 db, 2 txId, 3 txHash, 4 signature. */
static int decode_state(const uint8_t *b, size_t n, char *db, size_t dbcap, immu_state *s, int *signed_) {
  const uint8_t *p = b, *end = b + n;
  int have_hash = 0;
  memset(s, 0, sizeof *s);
  db[0] = 0;
  *signed_ = 0;
  while (p < end) {
    uint64_t key, v;
    if (!varint(&p, end, &key)) return 0;
    if ((key & 7) == 0) {
      if (!varint(&p, end, &v)) return 0;
      if ((key >> 3) == 2) s->tx_id = v;
      else return 0;
    } else if ((key & 7) == 2) {
      if (!varint(&p, end, &v) || v > (uint64_t)(end - p)) return 0;
      if ((key >> 3) == 1) {
        if (v >= dbcap) return 0;
        memcpy(db, p, (size_t)v);
        db[v] = 0;
      } else if ((key >> 3) == 3) {
        if (v != IMMU_HASH_SIZE) return 0;
        memcpy(s->alh, p, IMMU_HASH_SIZE);
        have_hash = 1;
      } else if ((key >> 3) == 4)
        *signed_ = 1;
      else
        return 0;
      p += v;
    } else
      return 0;
  }
  return have_hash;
}

/* A state signed by the wrapper's own crypto library (P4: immu_state_digest,
   immu_attach_signature): field 4 {1 publicKey, 2 signature} verifies over
   immudb's state digest under signer_pub. */
static int signed_state_ok(const char *hex, const char *pubhex) {
  uint8_t *b, *pk;
  size_t n = unhex(hex, &b), pn = unhex(pubhex, &pk);
  const uint8_t *p = b, *end = b + n, *sig = 0, *kp = 0;
  uint64_t key, len, tx = 0;
  size_t sn = 0, kn = 0, dbn = 0;
  const uint8_t *db = 0, *alh = 0;
  uint8_t d[IMMU_HASH_SIZE];
  int ok = 0;
  while (b && p < end && varint(&p, end, &key)) {
    if ((key & 7) == 0) {
      if (!varint(&p, end, &tx)) break;
      continue;
    }
    if ((key & 7) != 2 || !varint(&p, end, &len) || len > (uint64_t)(end - p)) break;
    if ((key >> 3) == 1) db = p, dbn = (size_t)len;
    else if ((key >> 3) == 3 && len == IMMU_HASH_SIZE) alh = p;
    else if ((key >> 3) == 4) {
      const uint8_t *q = p, *qe = p + len;
      uint64_t k2, l2;
      while (q < qe && varint(&q, qe, &k2) && (k2 & 7) == 2 && varint(&q, qe, &l2) && l2 <= (uint64_t)(qe - q)) {
        if ((k2 >> 3) == 1) kp = q, kn = (size_t)l2;
        else if ((k2 >> 3) == 2) sig = q, sn = (size_t)l2;
        q += l2;
      }
    }
    p += len;
  }
  if (p == end && db && alh && sig && kp && kn == IMMU_P256_PUBKEY_SIZE && pn == kn && memcmp(kp, pk, kn) == 0) {
    immu_state_digest((const char *)db, dbn, tx, alh, d);
    ok = immu_ecdsa_verify(pk, d, sig, sn);
  }
  free(b);
  free(pk);
  return ok;
}

/* A state returned by the SQL verify functions equals the published one. */
static int same_state(const char *hex, const immu_state *published) {
  uint8_t *b;
  size_t n = unhex(hex, &b);
  char db[64];
  immu_state s;
  int sig, ok = b && n && decode_state(b, n, db, sizeof db, &s, &sig) && !sig && strcmp(db, DBNAME) == 0 &&
                s.tx_id == published->tx_id && memcmp(s.alh, published->alh, IMMU_HASH_SIZE) == 0;
  free(b);
  return ok;
}

static int verify_row(const char *hex, uint32_t table_id, int64_t id, const char *customer, double total, int deleted,
                      const immu_state *trusted_in, const immu_state *published, const char **why) {
  static const immu_key_column pk_cols[1] = {{1, IMMU_V_INTEGER, 0}};
  immu_value pk;
  immu_column_value row[3];
  immu_expect e;
  immu_state trusted, next;
  uint8_t *pb;
  size_t n = unhex(hex, &pb);
  int ok;
  memset(&pk, 0, sizeof pk);
  memset(row, 0, sizeof row);
  memset(&e, 0, sizeof e);
  memset(&trusted, 0, sizeof trusted); /* NULL: trust on first use, tx 0 */
  if (trusted_in) trusted = *trusted_in;
  pk.type = IMMU_V_INTEGER;
  pk.i = id;
  row[0].col_id = 1;
  row[0].v = pk;
  row[1].col_id = 2;
  row[1].v.type = IMMU_V_VARCHAR;
  row[1].v.p = (const uint8_t *)customer;
  row[1].v.n = strlen(customer);
  row[2].col_id = 3;
  row[2].v.type = IMMU_V_FLOAT;
  row[2].v.f = total;
  e.db_name = DBNAME;
  e.db_id = 1;
  e.table_id = table_id;
  e.pk_cols = pk_cols;
  e.pk = &pk;
  e.pk_count = 1;
  e.row = row;
  e.row_count = 3;
  e.deleted = deleted;
  if (!pb || !n) {
    *why = "no proof bytes";
    free(pb);
    return 0;
  }
  ok = immu_verify_sql_entry(pb, n, &e, &trusted, &next) == 1;
  free(pb);
  if (!ok) {
    *why = immu_verify_last_error();
    return 0;
  }
  if (next.tx_id != published->tx_id || memcmp(next.alh, published->alh, IMMU_HASH_SIZE) != 0) {
    *why = "proof does not end at the published state";
    return 0;
  }
  return 1;
}

int main(int argc, char **argv) {
  report r[MAXF];
  char sha[MAXF][2 * IMMU_HASH_SIZE + 1];
  int nf = argc - 1, bad = 0;
  if (nf < 1 || nf > MAXF) {
    fprintf(stderr, "usage: wrapcheck OUT_FILE... (1 to %d)\n", MAXF);
    return 2;
  }
  for (int i = 0; i < nf; i++) {
    const char *file = argv[i + 1], *why = 0;
    char db[64];
    uint8_t *sb, h[IMMU_HASH_SIZE];
    size_t sn;
    immu_state st;
    int sig, ok = 1, proofs = 0, sqlv = 0;
    char cl[16];
    if (!load(file, &r[i]) || !r[i].tx_count || !r[i].entries || !r[i].checks) {
      printf("FAIL %s: missing or incomplete output\n", file);
      bad = 1;
      r[i].tx_count = r[i].entries = 0;
      sha[i][0] = 0;
      continue;
    }
    immu_sha256(r[i].entries, strlen(r[i].entries), h);
    for (int j = 0; j < IMMU_HASH_SIZE; j++) snprintf(sha[i] + 2 * j, 3, "%02x", h[j]);
    snprintf(cl, sizeof cl, "%s", r[i].checks);
    {
      const char *slash = strchr(cl, '/');
      if (!slash || strncmp(cl, slash + 1, (size_t)(slash - cl)) != 0 || slash[1 + (slash - cl)] != 0) {
        why = "a check of checks.tsv failed";
        ok = 0;
      }
    }
    if (ok && (!r[i].audit_rows || strcmp(r[i].audit_rows, "0") != 0)) why = "immu_audit returned rows", ok = 0;
    if (ok && (!r[i].check_rows || strcmp(r[i].check_rows, "0") != 0)) why = "immu_check returned rows", ok = 0;
    if (ok && (!r[i].synchronous || strcmp(r[i].synchronous, "2") != 0)) why = "synchronous is not FULL", ok = 0;
    if (ok && (!r[i].journal_mode || strcmp(r[i].journal_mode, "wal") != 0)) why = "not in WAL mode", ok = 0;
    if (ok && (!r[i].version || strcmp(r[i].version, IMMU_EXPECT_VERSION) != 0)) why = "immu_version() differs", ok = 0;
    if (ok && (!r[i].rows || strcmp(r[i].rows, ROWS) != 0)) why = "table content differs from scenario.sql", ok = 0;
    sn = unhex(r[i].state, &sb);
    if (ok && (!sb || !decode_state(sb, sn, db, sizeof db, &st, &sig))) why = "immu_state() does not decode", ok = 0;
    free(sb);
    if (ok && strcmp(db, DBNAME) != 0) why = "state names another database", ok = 0;
    if (ok && st.tx_id != strtoull(r[i].tx_count, 0, 10)) why = "state is not at tx_count", ok = 0;
    if (ok) {
      uint32_t tid = (uint32_t)strtoul(r[i].table_id ? r[i].table_id : "0", 0, 10);
      immu_state t2;
      uint8_t *ab;
      memset(&t2, 0, sizeof t2);
      t2.tx_id = 2;
      if (unhex(r[i].alh_tx2, &ab) == IMMU_HASH_SIZE) memcpy(t2.alh, ab, IMMU_HASH_SIZE);
      else why = "no alh_tx2", ok = 0;
      free(ab);
      if (ok && verify_row(r[i].proof_live, tid, 1, "acme", 130.0, 0, 0, &st, &why)) proofs++;
      else ok = 0;
      if (ok && verify_row(r[i].proof_deleted, tid, 2, "globex", 7.5, 1, 0, &st, &why)) proofs++;
      else ok = 0;
      if (ok && verify_row(r[i].proof_since2, tid, 1, "acme", 130.0, 0, &t2, &st, &why)) proofs++;
      else ok = 0;
      /* The wrapper's own SQL verification gave the same answers. */
      if (ok && same_state(r[i].sqlverify_live, &st)) sqlv++;
      else if (ok) why = "SQL verification of row 1 did not give the published state", ok = 0;
      if (ok && same_state(r[i].sqlverify_deleted, &st)) sqlv++;
      else if (ok) why = "SQL verification of row 2's deletion did not give the published state", ok = 0;
      if (ok && same_state(r[i].sqlverify_since2, &st)) sqlv++;
      else if (ok) why = "SQL verification from tx 2 did not give the published state", ok = 0;
      if (ok && r[i].sqlverify_wrong && strcmp(r[i].sqlverify_wrong, "NULL") == 0) sqlv++;
      else if (ok) why = "SQL verification accepted a wrong expectation", ok = 0;
      if (ok && r[i].signed_state && !signed_state_ok(r[i].signed_state, r[i].signer_pub))
        why = "the state signed by the wrapper does not verify", ok = 0;
    }
    printf("%s %s | sqlite %s | tx=%s entries_sha256=%.16s audit_rows=%s checks=%s proofs_verified=%d/3"
           " sql_verify=%d/4%s%s%s\n",
           ok ? "ok  " : "FAIL", r[i].wrapper ? r[i].wrapper : file, r[i].sqlite_version ? r[i].sqlite_version : "?",
           r[i].tx_count, sha[i], r[i].audit_rows ? r[i].audit_rows : "?", r[i].checks, proofs, sqlv,
           r[i].signed_state ? " signed_by_wrapper=ok" : "", ok ? "" : " | ", ok ? "" : why);
    if (!ok) bad = 1;
  }
  for (int i = 1; i < nf; i++) {
    if (!r[i].tx_count || !r[0].tx_count || strcmp(r[i].tx_count, r[0].tx_count) != 0 ||
        strcmp(sha[i], sha[0]) != 0) {
      printf("FAIL %s differs from %s (tx_count or entries)\n", argv[i + 1], argv[1]);
      bad = 1;
    }
  }
  if (!bad) printf("wrapcheck: %d outputs verified; tx count and entries identical (entries_sha256 %s)\n", nf, sha[0]);
  return bad;
}
