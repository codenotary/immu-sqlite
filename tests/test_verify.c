/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Tests for the verifier contract (immu_verify_tx, immu_verify_sql_entry).
 *
 * Build and run (no SQLite needed):
 *
 *   make proofs      # writes build/proofs/proofs.json (signed, our producer)
 *   python3 -I tests/gen_proof_vectors.py build/proof_vectors.h tests/vectors build/proofs/proofs.json
 *   cc -std=c99 -pedantic -O1 -g -Wall -Wextra -Werror -Isrc -Ibuild \
 *      src/immu_verify.c tests/test_verify.c -o build/test_verify
 *   build/test_verify
 *
 * Inputs: immudb's own VerifiableTx / VerifiableSQLEntry (tests/vectors,
 * unsigned, db "vectors") and every message of `make proofs` (signed with
 * its public key, db "proofs"). Each message must verify against its trusted
 * state and return the expected next state; then tampered copies (byte flips
 * in every proof term, header field, entry, row value and signature;
 * truncation; appended unknown and duplicated fields; structural rewrites)
 * and wrong expectations must all fail with *next untouched and *trusted
 * unchanged.
 */
#include "immu_verify.h"
#include "proof_vectors.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned long checks, failures;
static int verbose_limit = 40;

static void fail_msg(const char *what, unsigned m, const char *detail) {
  failures++;
  if (verbose_limit-- > 0)
    fprintf(stderr, "FAIL %s: message %u (set %d, %s, tx %llu, trusted %llu): %s [%s]\n", what, m,
            tv_msgs[m].set, tv_msgs[m].sql ? "sql" : "vtx", (unsigned long long)tv_msgs[m].tx,
            (unsigned long long)tv_msgs[m].trusted_id, detail ? detail : "", immu_verify_last_error());
}

static uint8_t *buf;
static size_t buf_cap;

static void reserve(size_t n) {
  if (n > buf_cap) {
    buf_cap = n * 2;
    buf = realloc(buf, buf_cap);
    if (!buf) {
      perror("realloc");
      exit(2);
    }
  }
}

/* Everything a run needs; tampers change copies of these. */
typedef struct {
  immu_expect e;
  immu_key_column pkc[4];
  immu_value pk[4];
  immu_column_value row[16];
  uint8_t pub[65];
  immu_state trusted;
  uint64_t tx; /* immu_verify_tx */
} ctx;

static void base_ctx(unsigned m, ctx *c) {
  const tv_msg *t = &tv_msgs[m];
  memset(c, 0, sizeof *c);
  c->e.db_name = tv_set_db[t->set];
  if (tv_set_pub[t->set]) {
    memcpy(c->pub, tv_set_pub[t->set], 65);
    c->e.public_key = c->pub;
    c->e.public_key_len = 65;
  }
  c->e.db_id = 1;
  if (t->sql) {
    const tv_exp *x = &tv_exps[t->exp];
    c->e.table_id = x->table_id;
    memcpy(c->pkc, x->pk_cols, x->pk_count * sizeof *c->pkc);
    memcpy(c->pk, x->pk, x->pk_count * sizeof *c->pk);
    memcpy(c->row, x->row, x->row_count * sizeof *c->row);
    c->e.pk_count = x->pk_count;
    c->e.row_count = x->row_count;
    c->e.deleted = x->deleted;
  }
  c->e.pk_cols = c->pkc;
  c->e.pk = c->pk;
  c->e.row = c->row;
  c->trusted.tx_id = t->trusted_id;
  memcpy(c->trusted.alh, t->trusted_alh, 32);
  c->tx = t->tx;
}

static int run(unsigned m, const ctx *c, const uint8_t *pb, size_t n, immu_state *next) {
  if (tv_msgs[m].sql) return immu_verify_sql_entry(pb, n, &c->e, &c->trusted, next);
  return immu_verify_tx(pb, n, &c->e, c->tx, &c->trusted, next);
}

/* Runs and checks the outcome. want 1: must pass with the message's
   expected next state; want 0: must fail, next and trusted untouched. */
static void expect_run(const char *what, unsigned m, const ctx *c, const uint8_t *pb, size_t n, int want) {
  const tv_msg *t = &tv_msgs[m];
  immu_state next, before;
  immu_state trusted_copy = c->trusted;
  int r;
  memset(&next, 0xa5, sizeof next);
  before = next;
  r = run(m, c, pb, n, &next);
  checks++;
  if (memcmp(&trusted_copy, &c->trusted, sizeof trusted_copy) != 0) fail_msg(what, m, "trusted changed");
  if (want) {
    if (r != 1)
      fail_msg(what, m, "should verify");
    else if (next.tx_id != t->next_id || memcmp(next.alh, t->next_alh, 32) != 0)
      fail_msg(what, m, "wrong next state");
  } else {
    if (r != 0)
      fail_msg(what, m, "should fail");
    else if (memcmp(&next, &before, sizeof next) != 0)
      fail_msg(what, m, "next written on failure");
  }
}

static const uint8_t *msg_bytes(unsigned m) { return tv_blob + tv_msgs[m].off; }

/* ---- positive -------------------------------------------------------- */

static void positive(void) {
  unsigned m;
  ctx c;
  unsigned long before = failures;
  for (m = 0; m < TV_NMSGS; m++) {
    base_ctx(m, &c);
    expect_run(tv_msgs[m].want ? "positive" : "crafted invalid message", m, &c, msg_bytes(m), tv_msgs[m].len,
               tv_msgs[m].want);
  }
  printf("as given: %u messages (set 0 immudb, 1 producer, 2 synthetic)%s\n", (unsigned)TV_NMSGS,
         failures == before ? ", ok" : "");
}

/* The client's loop: start without a trusted state, verify each next
   transaction against the state the previous call returned. */
static void chain(void) {
  immu_state st, next;
  ctx c;
  uint64_t tx;
  unsigned long before = failures;
  memset(&st, 0, sizeof st);
  for (tx = 1; tx <= TV_NTX1; tx++) {
    int m = tv_vtx1[tx][st.tx_id];
    if (m < 0) {
      fail_msg("chain", 0, "no message for this pair");
      return;
    }
    base_ctx((unsigned)m, &c);
    checks++;
    if (!immu_verify_tx(msg_bytes((unsigned)m), tv_msgs[m].len, &c.e, tx, &st, &next) || next.tx_id != tx ||
        memcmp(next.alh, tv_alh1[tx], 32) != 0) {
      fail_msg("chain", (unsigned)m, "client loop broke");
      return;
    }
    st = next;
  }
  /* jumps forward, back (trusted stays) and forward again; next may alias trusted */
  {
    static const uint64_t steps[][2] = {{5, 0}, {3, 5}, {37, 5}, {20, 37}, {37, 37}};
    size_t k;
    memset(&st, 0, sizeof st);
    for (k = 0; k < sizeof steps / sizeof steps[0]; k++) {
      int m = tv_vtx1[steps[k][0]][steps[k][1]];
      uint64_t want = steps[k][0] > st.tx_id ? steps[k][0] : st.tx_id;
      if (m < 0 || st.tx_id != steps[k][1]) {
        fail_msg("jump chain", 0, "bad step table");
        return;
      }
      base_ctx((unsigned)m, &c);
      checks++;
      if (!immu_verify_tx(msg_bytes((unsigned)m), tv_msgs[m].len, &c.e, steps[k][0], &st, &st) ||
          st.tx_id != want || memcmp(st.alh, tv_alh1[want], 32) != 0) {
        fail_msg("jump chain", (unsigned)m, "step failed");
        return;
      }
    }
  }
  printf("chain: transactions 1..%d in the client's order, and jumps%s\n", TV_NTX1, failures == before ? ", ok" : "");
}

/* ---- tampered messages ------------------------------------------------ */

static void message_tampers(void) {
  unsigned m, k;
  ctx c;
  unsigned long before = failures, nflip = 0, nignored = 0, ngeneric = 0;
  for (m = 0; m < TV_NMSGS; m++) {
    const tv_msg *t = &tv_msgs[m];
    size_t n = t->len;
    if (!t->want) continue;
    base_ctx(m, &c);
    reserve(2 * n + 64);
    for (k = 0; k < t->nflip; k++) {
      const tv_flip *f = &tv_flips[t->flip0 + k];
      if ((f->flags & TV_FLIP_DUAL) && t->trusted_id == 0) continue; /* not checked without a trusted state */
      memcpy(buf, msg_bytes(m), n);
      buf[f->off] ^= f->mask; /* offsets are relative to the message */
      expect_run(f->name, m, &c, buf, n, (f->flags & TV_FLIP_IGNORED) != 0);
      if (f->flags & TV_FLIP_IGNORED)
        nignored++;
      else
        nflip++;
    }
    /* truncations */
    {
      size_t cuts[4];
      cuts[0] = n - 1;
      cuts[1] = n / 2;
      cuts[2] = 1;
      cuts[3] = 0;
      for (k = 0; k < 4; k++) {
        memcpy(buf, msg_bytes(m), cuts[k]);
        expect_run("truncated", m, &c, buf, cuts[k], 0);
        ngeneric++;
      }
    }
    /* appended unknown field 99 (varint 1) */
    memcpy(buf, msg_bytes(m), n);
    buf[n] = 0x98;
    buf[n + 1] = 0x06;
    buf[n + 2] = 0x01;
    expect_run("appended unknown field", m, &c, buf, n + 3, 0);
    ngeneric++;
    /* appended copy of each top-level singular field (duplicate) */
    for (k = 0; k < t->ntop; k++) {
      const tv_range *r = &tv_tops[t->top0 + k];
      memcpy(buf, msg_bytes(m), n);
      memcpy(buf + n, msg_bytes(m) + r->start, r->end - r->start);
      expect_run("duplicated top-level field", m, &c, buf, n + (r->end - r->start), 0);
      ngeneric++;
    }
  }
  for (k = 0; k < TV_NSTRUCTS; k++) {
    const tv_struct *s = &tv_structs[k];
    base_ctx(s->msg, &c);
    expect_run(s->name, s->msg, &c, tv_blob + s->off, s->len, 0);
  }
  printf("message tampers: %lu byte flips, %lu flips of ignored fields (must pass), %lu truncation/append, "
         "%u structural%s\n",
         nflip, nignored, ngeneric, (unsigned)TV_NSTRUCTS, failures == before ? ", ok" : "");
}

/* ---- wrong expectations ------------------------------------------------ */

static void bump_value(immu_value *v, uint8_t *scratch) {
  switch (v->type) {
  case IMMU_V_INTEGER: v->i += 1; break;
  case IMMU_V_FLOAT: v->f = v->f == v->f ? v->f + 1.0 : 0.0; break; /* NaN + 1 is the same NaN */
  default:
    if (v->n) {
      memcpy(scratch, v->p, v->n);
      scratch[0] ^= 0x01;
    } else {
      scratch[0] = 'x';
      v->n = 1;
    }
    v->p = scratch;
  }
}

/* 8-byte row encoding of an INTEGER or FLOAT; 0 for other types. */
static int encode8(const immu_value *v, uint8_t out[8]) {
  uint64_t x;
  int k;
  if (v->type == IMMU_V_INTEGER)
    x = (uint64_t)v->i;
  else if (v->type == IMMU_V_FLOAT)
    memcpy(&x, &v->f, 8);
  else
    return 0;
  for (k = 0; k < 8; k++) out[k] = (uint8_t)(x >> (56 - 8 * k));
  return 1;
}

static void expect_tampers(void) {
  unsigned m;
  size_t i;
  ctx c;
  uint8_t scratch[2][1100];
  unsigned long before = failures, count0 = checks;
  for (m = 0; m < TV_NMSGS; m++) {
    const tv_msg *t = &tv_msgs[m];
    const uint8_t *pb = msg_bytes(m);
    size_t n = t->len;
    int signed_set = tv_set_pub[t->set] != NULL;
    if (!t->want) continue;

    if (signed_set) {
      base_ctx(m, &c);
      c.e.db_name = "proofz";
      expect_run("expect.db_name", m, &c, pb, n, 0);
      base_ctx(m, &c);
      c.pub[64] ^= 0x01; /* not on the curve, or another key */
      expect_run("expect.public_key flipped", m, &c, pb, n, 0);
      base_ctx(m, &c);
      c.e.public_key = NULL;
      c.e.public_key_len = 0;
      expect_run("expect.public_key NULL on a signed message", m, &c, pb, n, 0);
    } else {
      base_ctx(m, &c);
      if (tv_set_pub[1]) {
        memcpy(c.pub, tv_set_pub[1], 65);
        c.e.public_key = c.pub;
        c.e.public_key_len = 65;
        expect_run("expect.public_key on an unsigned message", m, &c, pb, n, 0);
      }
    }
    if (t->trusted_id > 0) {
      base_ctx(m, &c);
      c.trusted.alh[7] ^= 0x10;
      expect_run("trusted alh flipped", m, &c, pb, n, 0);
      if (t->set == 1) {
        uint64_t other[2];
        int k;
        other[0] = t->trusted_id - 1;
        other[1] = t->trusted_id + 1;
        for (k = 0; k < 2; k++) {
          if (other[k] == 0 || other[k] > TV_NTX1) continue;
          base_ctx(m, &c);
          c.trusted.tx_id = other[k]; /* a real state, but not the one the proof is for */
          memcpy(c.trusted.alh, tv_alh1[other[k]], 32);
          expect_run("trusted is another real state", m, &c, pb, n, 0);
        }
      }
    }
    if (!t->sql) {
      base_ctx(m, &c);
      c.tx = t->tx + 1;
      expect_run("immu_verify_tx with another tx id", m, &c, pb, n, 0);
      base_ctx(m, &c);
      c.tx = 0;
      expect_run("immu_verify_tx with tx id 0", m, &c, pb, n, 0);
      continue;
    }
    /* SQL expectations */
    base_ctx(m, &c);
    c.e.table_id++;
    expect_run("expect.table_id", m, &c, pb, n, 0);
    base_ctx(m, &c);
    c.e.db_id++;
    expect_run("expect.db_id", m, &c, pb, n, 0);
    base_ctx(m, &c);
    c.e.deleted = !c.e.deleted;
    expect_run("expect.deleted", m, &c, pb, n, 0);
    for (i = 0; i < c.e.pk_count; i++) {
      size_t j;
      base_ctx(m, &c);
      bump_value(&c.pk[i], scratch[0]);
      expect_run("expect.pk only (caller inconsistency)", m, &c, pb, n, 0);
      base_ctx(m, &c);
      bump_value(&c.pk[i], scratch[0]);
      for (j = 0; j < c.e.row_count; j++)
        if (c.row[j].col_id == c.pkc[i].col_id) c.row[j].v = c.pk[i];
      expect_run("expect.pk and row key column", m, &c, pb, n, 0);
      base_ctx(m, &c);
      c.pkc[i].col_id += 10;
      expect_run("expect.pk_cols col_id", m, &c, pb, n, 0);
      if (c.pkc[i].type == IMMU_V_VARCHAR) {
        base_ctx(m, &c);
        c.pkc[i].max_len++;
        expect_run("expect.pk_cols max_len", m, &c, pb, n, 0);
      }
    }
    for (i = 0; i < c.e.row_count; i++) {
      base_ctx(m, &c);
      if (c.row[i].v.type == IMMU_V_NULL) {
        c.row[i].v.type = IMMU_V_INTEGER; /* a column that is absent must be expected absent */
        expect_run("expect.row NULL column given a value", m, &c, pb, n, 0);
        continue;
      }
      bump_value(&c.row[i].v, scratch[1]);
      if (c.row[i].col_id == c.pkc[0].col_id) c.pk[0] = c.row[i].v;
      expect_run("expect.row value", m, &c, pb, n, 0);
      base_ctx(m, &c);
      c.row[i] = c.row[c.e.row_count - 1];
      c.e.row_count--;
      expect_run("expect.row column missing", m, &c, pb, n, 0);
      /* The row encoding carries no types (the caller pins them): another
         type fails unless its encoding is the same bytes, as for FLOAT 0.0
         and INTEGER 0. */
      base_ctx(m, &c);
      {
        uint8_t a[8], b[8];
        int same = encode8(&c.row[i].v, a);
        c.row[i].v.type = c.row[i].v.type == IMMU_V_FLOAT ? IMMU_V_INTEGER : IMMU_V_FLOAT;
        same = same && encode8(&c.row[i].v, b) && memcmp(a, b, 8) == 0;
        expect_run(same ? "expect.row column type, same encoding (must pass)" : "expect.row column type", m, &c,
                   pb, n, same);
      }
      base_ctx(m, &c);
      c.row[i].col_id += 20;
      expect_run("expect.row column id", m, &c, pb, n, 0);
    }
    base_ctx(m, &c);
    c.row[c.e.row_count].col_id = 99;
    c.row[c.e.row_count].v.type = IMMU_V_INTEGER;
    c.e.row_count++;
    expect_run("expect.row extra column", m, &c, pb, n, 0);
    /* a NULL entry for a column that is absent anyway changes nothing */
    base_ctx(m, &c);
    c.row[c.e.row_count].col_id = 98;
    c.row[c.e.row_count].v.type = IMMU_V_NULL;
    c.e.row_count++;
    expect_run("expect.row extra NULL column (must pass)", m, &c, pb, n, 1);
  }
  printf("expectation tampers: %lu runs%s\n", checks - count0, failures == before ? ", ok" : "");
}

/* ---- targeted ----------------------------------------------------------- */

static void targeted(void) {
  unsigned m, newer = 0, equal = 0;
  ctx c;
  immu_state next;
  unsigned long before = failures;
  for (m = 0; m < TV_NMSGS; m++) {
    const tv_msg *t = &tv_msgs[m];
    if (t->trusted_id > t->tx) {
      /* trusted newer than the entry: next is the trusted state */
      newer++;
      checks++;
      if (t->next_id != t->trusted_id || memcmp(t->next_alh, t->trusted_alh, 32) != 0)
        fail_msg("trusted newer than entry", m, "next is not the trusted state");
    }
    if (t->trusted_id == t->tx) {
      equal++;
      checks++;
      if (t->next_id != t->tx || memcmp(t->next_alh, t->trusted_alh, 32) != 0)
        fail_msg("trusted equal to target", m, "next is not the trusted state");
    }
  }
  /* wrong message type for the function */
  for (m = 0; m < TV_NMSGS; m++) {
    const tv_msg *t = &tv_msgs[m];
    base_ctx(m, &c);
    checks++;
    memset(&next, 0, sizeof next);
    if (t->sql ? immu_verify_tx(msg_bytes(m), t->len, &c.e, t->tx, &c.trusted, &next)
               : immu_verify_sql_entry(msg_bytes(m), t->len, &c.e, &c.trusted, &next))
      fail_msg("message given to the wrong function", m, "should fail");
  }
  /* NULL arguments */
  m = 0;
  base_ctx(m, &c);
  checks += 4;
  if (immu_verify_tx(NULL, 0, &c.e, c.tx, &c.trusted, &next) ||
      immu_verify_tx(msg_bytes(m), tv_msgs[m].len, NULL, c.tx, &c.trusted, &next) ||
      immu_verify_tx(msg_bytes(m), tv_msgs[m].len, &c.e, c.tx, NULL, &next) ||
      immu_verify_tx(msg_bytes(m), tv_msgs[m].len, &c.e, c.tx, &c.trusted, NULL))
    fail_msg("NULL arguments", m, "should fail");
  printf("targeted: %u with trusted newer than the entry, %u with trusted equal to target, wrong function, "
         "NULL arguments%s\n",
         newer, equal, failures == before ? ", ok" : "");
}

/* Random byte changes, insertions and cuts (fixed seed). Most fail; any
   that still verifies hit a field the verifier ignores and must return the
   message's own next state. Mainly for running under sanitizers. */
static void random_mutations(void) {
  uint64_t x = 0x9e3779b97f4a7c15u;
  unsigned long k, passed = 0, before = failures;
  ctx c;
  for (k = 0; k < 10000; k++) {
    unsigned m, edits, e;
    size_t n;
    immu_state next;
    int r;
#define RND() (x ^= x << 13, x ^= x >> 7, x ^= x << 17, x)
    m = (unsigned)(RND() % TV_NMSGS);
    if (!tv_msgs[m].want) continue;
    n = tv_msgs[m].len;
    reserve(n + 64);
    memcpy(buf, msg_bytes(m), n);
    edits = 1 + (unsigned)(RND() % 3);
    for (e = 0; e < edits && n > 0; e++) {
      size_t at = (size_t)(RND() % n);
      switch (RND() % 4) {
      case 0: buf[at] ^= (uint8_t)(1u << (RND() % 8)); break;
      case 1: buf[at] = (uint8_t)RND(); break;
      case 2: n = at; break;
      default:
        memmove(buf + at + 1, buf + at, n - at);
        buf[at] = (uint8_t)RND();
        n++;
      }
    }
    base_ctx(m, &c);
    r = run(m, &c, buf, n, &next);
    checks++;
    if (r) {
      passed++;
      if (next.tx_id != tv_msgs[m].next_id || memcmp(next.alh, tv_msgs[m].next_alh, 32) != 0)
        fail_msg("random mutation", m, "verified with a wrong next state");
    }
#undef RND
  }
  printf("random mutations: 10000 runs, %lu still verify (ignored fields), no wrong state%s\n", passed,
         failures == before ? ", ok" : "");
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  positive();
  chain();
  message_tampers();
  expect_tampers();
  targeted();
  random_mutations();
  printf("immudb vectors:");
  {
    unsigned m;
    for (m = 0; m < TV_NMSGS && tv_msgs[m].set == 0; m++) printf(" %s", tv_names0[m]);
  }
  printf("\nsynthetic single-entry cases:");
  {
    unsigned k;
    for (k = 0; k < TV_NSYN_EDGE; k++) printf("%s %s", k ? ";" : "", tv_syn_names[k]);
  }
  printf("\ntest_verify: %lu checks, %lu failures\n", checks, failures);
  free(buf);
  return failures ? 1 : 0;
}
