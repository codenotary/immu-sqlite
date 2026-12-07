/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * The ECDSA P-256 verifier (src/immu_p256.c): white-box tests. This file
 * includes src/immu_verify.c to reach the static field, scalar and point
 * functions and micro-ecc, which serves as the independent reference.
 *
 *   build/test_p256 tests/vectors/ecdsa_p256.tsv [differential-iterations]
 *
 * 1. Go's verdicts (tests/vectors/ecdsa_p256.tsv, crypto/ecdsa.VerifyASN1)
 *    through every path: plain, cached key table, memo (twice), and micro-ecc.
 * 2. The generated comb table of G equals one built at run time from G, and
 *    G equals micro-ecc's generator.
 * 3. Field and scalar arithmetic against micro-ecc's generic modular
 *    arithmetic, on edge values and random values.
 * 4. Point formulas: every exceptional case of the additions.
 * 5. wNAF digits reconstruct the scalar.
 * 6. Differential test against micro-ecc on random keys, digests and
 *    signatures, then on randomly mutated signatures and digests (a fuzz loop
 *    without coverage guidance; no fuzzing engine is available offline).
 * 7. Cache semantics: other keys, invalid keys, failures not memoized.
 * Built twice by the Makefile: 64-bit limbs and -DIMMU_P256_PORTABLE.
 */
#define IMMU_P256_TEST 1
#include "immu_verify.c"

/* G is entry 1 of the generated comb table (checked against micro-ecc below). */
#define p256_g (p256_g_comb[0])

#include <stdio.h>
#include <stdlib.h>

static int checks, failures;

static void check(int ok, const char *what, long line) {
  checks++;
  if (!ok) {
    failures++;
    if (failures < 50) printf("FAIL %s (%ld)\n", what, line);
  }
}

/* splitmix64: reproducible test randomness */
static uint64_t rng_state = 0x1234567890abcdefULL;
static uint64_t rnd(void) {
  uint64_t z = (rng_state += 0x9e3779b97f4a7c15ULL);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
}
static void rnd_bytes(uint8_t *b, size_t n) {
  size_t i;
  for (i = 0; i < n; i++) b[i] = (uint8_t)rnd();
}

static int unhex(const char *h, size_t hl, uint8_t *out, size_t cap, size_t *n) {
  size_t i;
  if (hl % 2 || hl / 2 > cap) return 0;
  for (i = 0; i < hl / 2; i++) {
    unsigned v;
    if (sscanf(h + 2 * i, "%2x", &v) != 1) return 0;
    out[i] = (uint8_t)v;
  }
  *n = hl / 2;
  return 1;
}

/* ---- 1. vectors ---------------------------------------------------------- */

#define MAXKEYS 128
static immu_verify_cache key_cache[MAXKEYS], memo_cache[MAXKEYS];
static int nkeys;

/* Caches for pub (built on first sight); NULL if pub is not a valid key. */
static void caches_for(const uint8_t pub[65], immu_verify_cache **kc, immu_verify_cache **mc) {
  int i;
  *kc = *mc = 0;
  for (i = 0; i < nkeys; i++)
    if (memcmp(key_cache[i].key, pub, 65) == 0) {
      *kc = &key_cache[i];
      *mc = &memo_cache[i];
      return;
    }
  if (nkeys == MAXKEYS) return;
  if (!immu_verify_cache_init(&key_cache[nkeys], pub, IMMU_CACHE_NO_MEMO)) return;
  check(immu_verify_cache_init(&memo_cache[nkeys], pub, 0), "cache init (memo) agrees", nkeys);
  *kc = &key_cache[nkeys];
  *mc = &memo_cache[nkeys];
  nkeys++;
}

static void vector_tests(const char *path) {
  FILE *f = fopen(path, "r");
  char line[4096];
  long ln = 0, n = 0, accepted = 0, lax = 0, uecc_diff = 0, uecc_known = 0, kinds[3] = {0, 0, 0};
  if (!f) {
    printf("FAIL cannot open %s\n", path);
    failures++;
    return;
  }
  while (fgets(line, sizeof line, f)) {
    char *fld[7], *p = line;
    uint8_t pub[65], dig[32], sig[256];
    size_t pl, dl, sl;
    int k, want, want_immudb, got;
    immu_verify_cache *kc, *mc;
    ln++;
    if (line[0] == '#' || line[0] == '\n') continue;
    for (k = 0; k < 7; k++) {
      fld[k] = p;
      p = strchr(p, k < 6 ? '\t' : '\n');
      if (!p && k < 6) break;
      if (p) *p++ = 0;
    }
    if (k < 7 || !unhex(fld[1], strlen(fld[1]), pub, sizeof pub, &pl) ||
        !unhex(fld[2], strlen(fld[2]), dig, sizeof dig, &dl) || !unhex(fld[3], strlen(fld[3]), sig, sizeof sig, &sl) ||
        pl != 65 || dl != 32) {
      check(0, "vector line parses", ln);
      continue;
    }
    want = fld[4][0] == '1';
    want_immudb = fld[5][0] == '1';
    kinds[strcmp(fld[0], "valid") == 0 ? 0 : strcmp(fld[0], "corrupt") == 0 ? 1 : 2]++;
    n++;
    accepted += want;
    if (want != want_immudb) {
      lax++; /* immudb's encoding/asn1 is laxer than strict DER: only those cases */
      check(!want && want_immudb && (strstr(fld[6], "trailing") || strstr(fld[6], "extra")),
            "Go verdicts differ only for lax DER", ln);
    }
    got = immu_ecdsa_verify(pub, dig, sig, sl);
    check(got == want, "plain path = Go (VerifyASN1)", ln);
    if (got != want) printf("  vector %ld: %s: got %d want %d\n", ln, fld[6], got, want);
    caches_for(pub, &kc, &mc);
    check(immu_ecdsa_verify_cached(kc, pub, dig, sig, sl) == want, "key-table path = Go", ln);
    check(immu_ecdsa_verify_cached(mc, pub, dig, sig, sl) == want, "memo path, first call = Go", ln);
    check(immu_ecdsa_verify_cached(mc, pub, dig, sig, sl) == want, "memo path, second call = Go", ln);
    /* micro-ecc as a reference: it rejects valid signatures under the keys
       G and -G (its Shamir step adds G and Q with formulas that fail for
       Q = +-G). Only those may differ, and only as false rejections. */
    if (uecc_ecdsa_verify(pub, dig, sig, sl) != want) {
      int known = want && (strncmp(fld[6], "key G,", 6) == 0 || strncmp(fld[6], "key -G,", 7) == 0);
      if (known) uecc_known++;
      else uecc_diff++;
      if (!known || getenv("P256_SHOW_UECC")) printf("  micro-ecc differs, vector %ld: %s (Go %d)\n", ln, fld[6], want);
    }
  }
  fclose(f);
  check(n > 4000, "vector count", n);
  check(uecc_diff == 0, "micro-ecc agrees with Go except its known +-G rejections", uecc_diff);
  printf("vectors: %ld (valid %ld, corrupt %ld, edge %ld), %ld accepted by Go; %ld keys cached; "
         "%ld lax-DER cases immudb alone accepts, rejected here as by VerifyASN1; micro-ecc wrongly rejects %ld"
         " (keys +-G)\n",
         n, kinds[0], kinds[1], kinds[2], accepted, (long)nkeys, lax, uecc_known);
}

/* ---- 2. table ------------------------------------------------------------ */

static void table_tests(void) {
  static uint64_t raw[255][8];
  uint8_t gb[64], ours[64];
  p256_fe x, y, one;
  int j, same = 1;
  p256_comb_build(raw, &p256_g);
  for (j = 1; j <= 255; j++) {
    p256_affine a;
    p256_comb_load(&a, (const uint64_t(*)[8])raw, (unsigned)j);
    if (memcmp(&a, &p256_g_comb[j - 1], sizeof a) != 0) same = 0;
  }
  check(same, "generated G comb table = table built at run time from its entry 1", 0);
  /* G = micro-ecc's generator */
  immu_uECC_secp256r1(); /* curve object */
  uECC_vli_nativeToBytes(gb, 32, immu_uECC_secp256r1()->G);
  uECC_vli_nativeToBytes(gb + 32, 32, immu_uECC_secp256r1()->G + immu_uECC_secp256r1()->num_words);
  memset(one, 0, sizeof one);
  one[0] = 1;
  fe_mul(x, p256_g.x, one);
  fe_mul(y, p256_g.y, one);
  for (j = 0; j < P256_NL; j++) {
    int b;
    for (b = 0; b < P256_LIMB_BITS / 8; b++) {
      ours[31 - j * (P256_LIMB_BITS / 8) - b] = (uint8_t)(x[j] >> (8 * b));
      ours[63 - j * (P256_LIMB_BITS / 8) - b] = (uint8_t)(y[j] >> (8 * b));
    }
  }
  check(memcmp(gb, ours, 64) == 0, "G = micro-ecc's generator", 0);
}

/* ---- 3. arithmetic --------------------------------------------------------- */

static void to_be(uint8_t out[32], const p256_fe a) {
  int j, b;
  for (j = 0; j < P256_NL; j++)
    for (b = 0; b < P256_LIMB_BITS / 8; b++) out[31 - j * (P256_LIMB_BITS / 8) - b] = (uint8_t)(a[j] >> (8 * b));
}

static void from_mont_p(p256_fe r, const p256_fe a) {
  p256_fe one;
  memset(one, 0, sizeof one);
  one[0] = 1;
  fe_mul(r, a, one);
}

/* Field multiplication, addition, subtraction, inversion and scalar
   multiplication and inversion on a, b (below the modulus), against micro-ecc. */
static void arith_case(const p256_fe a, const p256_fe b, long id) {
  const struct uECC_Curve_t *cv = immu_uECC_secp256r1();
  uECC_word_t ua[8], ub[8], ur[8];
  uint8_t be[32], want[32];
  p256_fe am, bm, r, t;
  int nw = cv->num_words;
  to_be(be, a);
  uECC_vli_bytesToNative(ua, be, 32);
  to_be(be, b);
  uECC_vli_bytesToNative(ub, be, 32);
  if (p256_lt(a, p256_p) && p256_lt(b, p256_p)) {
    fe_to_mont(am, a);
    fe_to_mont(bm, b);
    fe_mul(r, am, bm);
    from_mont_p(t, r);
    to_be(be, t);
    uECC_vli_modMult(ur, ua, ub, cv->p, nw);
    uECC_vli_nativeToBytes(want, 32, ur);
    check(memcmp(be, want, 32) == 0, "fe_mul = micro-ecc", id);
    fe_sqr(r, am);
    from_mont_p(t, r);
    to_be(be, t);
    uECC_vli_modMult(ur, ua, ua, cv->p, nw);
    uECC_vli_nativeToBytes(want, 32, ur);
    check(memcmp(be, want, 32) == 0, "fe_sqr = micro-ecc", id);
    fe_add(r, a, b);
    to_be(be, r);
    uECC_vli_modAdd(ur, ua, ub, cv->p, nw);
    uECC_vli_nativeToBytes(want, 32, ur);
    check(memcmp(be, want, 32) == 0, "fe_add = micro-ecc", id);
    fe_sub(r, a, b);
    to_be(be, r);
    uECC_vli_modSub(ur, ua, ub, cv->p, nw);
    uECC_vli_nativeToBytes(want, 32, ur);
    check(memcmp(be, want, 32) == 0, "fe_sub = micro-ecc", id);
    if (!p256_is_zero(a)) {
      fe_inv(r, am);
      fe_mul(r, r, am);
      check(p256_eq(r, p256_one), "fe_inv(a) * a = 1", id);
    }
  }
  if (p256_lt(a, p256_n) && p256_lt(b, p256_n)) {
    sc_mul(am, a, p256_n_rr); /* a R */
    sc_mul(r, am, b);         /* a b */
    to_be(be, r);
    uECC_vli_modMult(ur, ua, ub, cv->n, nw);
    uECC_vli_nativeToBytes(want, 32, ur);
    check(memcmp(be, want, 32) == 0, "sc_mul = micro-ecc", id);
    if (!p256_is_zero(a)) {
      sc_inv(r, a);
      to_be(be, r);
      uECC_vli_modInv(ur, ua, cv->n, nw);
      uECC_vli_nativeToBytes(want, 32, ur);
      check(memcmp(be, want, 32) == 0, "sc_inv = micro-ecc", id);
    }
  }
}

static void arith_tests(void) {
  /* edge values: 0, 1, 2, m - 1, m - 2, 2^255, 2^256 - m (= R mod m), all
     ones below m, single limbs and limb boundaries, for m = p and m = n */
  p256_fe edge[40], t;
  int ne = 0, i, j;
  const p256_fe *mods[2] = {&p256_p, &p256_n};
  for (i = 0; i < 2; i++) {
    const p256_limb *m = *mods[i];
    memset(edge[ne], 0, sizeof(p256_fe));
    ne++;
    memset(edge[ne], 0, sizeof(p256_fe));
    edge[ne++][0] = 1;
    memset(edge[ne], 0, sizeof(p256_fe));
    edge[ne++][0] = 2;
    memset(t, 0, sizeof t);
    t[0] = 1;
    p256_sub_raw(edge[ne++], m, t);
    t[0] = 2;
    p256_sub_raw(edge[ne++], m, t);
    memset(t, 0, sizeof t);
    p256_sub_raw(edge[ne++], t, m); /* 2^256 - m */
    for (j = 0; j < P256_NL; j++) {
      memset(edge[ne], 0, sizeof(p256_fe));
      edge[ne][j] = ~(p256_limb)0;
      if (!p256_lt(edge[ne], m)) edge[ne][j] >>= 1;
      ne++;
    }
  }
  memset(edge[ne], 0, sizeof(p256_fe));
  edge[ne++][P256_NL - 1] = (p256_limb)1 << (P256_LIMB_BITS - 1); /* 2^255 */
  for (i = 0; i < ne; i++)
    for (j = 0; j < ne; j++) arith_case(edge[i], edge[j], i * 100 + j);
  for (i = 0; i < 20000; i++) {
    p256_fe a, b;
    uint8_t ba[32], bb[32];
    rnd_bytes(ba, 32);
    rnd_bytes(bb, 32);
    if (i % 4 == 1) memset(ba, 0xff, 4 + (int)(rnd() % 20)); /* near the top */
    if (i % 4 == 2) memset(bb + 8, 0, 16);                   /* sparse */
    p256_from_be(a, ba);
    p256_from_be(b, bb);
    if (!p256_lt(a, p256_n)) p256_sub_raw(a, a, p256_n);
    if (!p256_lt(b, p256_n)) p256_sub_raw(b, b, p256_n);
    arith_case(a, b, 1000000 + i);
  }
}

/* ---- 4. points ------------------------------------------------------------- */

static int jac_eq(const p256_jac *a, const p256_jac *b) {
  p256_fe z1, z2, t1, t2;
  if (jac_is_inf(a) || jac_is_inf(b)) return jac_is_inf(a) && jac_is_inf(b);
  fe_sqr(z1, a->z);
  fe_sqr(z2, b->z);
  fe_mul(t1, a->x, z2);
  fe_mul(t2, b->x, z1);
  if (!p256_eq(t1, t2)) return 0;
  fe_mul(z1, z1, a->z);
  fe_mul(z2, z2, b->z);
  fe_mul(t1, a->y, z2);
  fe_mul(t2, b->y, z1);
  return p256_eq(t1, t2);
}

static void point_tests(void) {
  p256_jac g, g2, g3, inf, r, neg, s;
  p256_affine ga = p256_g, nga;
  jac_from_affine(&g, &p256_g);
  jac_set_inf(&inf);
  jac_dbl(&g2, &g);
  jac_add(&r, &g, &g);
  check(jac_eq(&r, &g2), "G + G (Jacobian) = 2G", 0);
  jac_add_affine(&r, &g, &ga);
  check(jac_eq(&r, &g2), "G + G (mixed) = 2G", 0);
  jac_add(&g3, &g2, &g);
  jac_add_affine(&r, &g2, &ga);
  check(jac_eq(&r, &g3), "2G + G mixed = Jacobian", 0);
  check(!jac_is_inf(&g3), "3G is not infinity", 0);
  /* a Jacobian point with Z != 1 against the same point affine */
  jac_add(&s, &g2, &g2); /* 4G, Z != 1 */
  jac_add(&r, &s, &s);
  jac_dbl(&neg, &s);
  check(jac_eq(&r, &neg), "4G + 4G (Z != 1) = 8G", 0);
  neg = g;
  fe_neg(neg.y, neg.y);
  jac_add(&r, &g, &neg);
  check(jac_is_inf(&r), "G + (-G) = infinity (Jacobian)", 0);
  nga = ga;
  fe_neg(nga.y, nga.y);
  jac_add_affine(&r, &g, &nga);
  check(jac_is_inf(&r), "G + (-G) = infinity (mixed)", 0);
  jac_add(&r, &inf, &g);
  check(jac_eq(&r, &g), "O + G = G", 0);
  jac_add(&r, &g, &inf);
  check(jac_eq(&r, &g), "G + O = G", 0);
  jac_add(&r, &inf, &inf);
  check(jac_is_inf(&r), "O + O = O", 0);
  jac_add_affine(&r, &inf, &ga);
  check(jac_eq(&r, &g), "O + G (mixed) = G", 0);
  jac_dbl(&r, &inf);
  check(jac_is_inf(&r), "2 O = O", 0);
  /* aliasing: r = a in both additions */
  r = g2;
  jac_add_affine(&r, &r, &ga);
  check(jac_eq(&r, &g3), "mixed addition in place", 0);
  r = g2;
  jac_add(&r, &r, &g);
  check(jac_eq(&r, &g3), "addition in place", 0);
  r = g;
  jac_add(&r, &g, &r);
  check(jac_eq(&r, &g2), "addition in place (second operand)", 0);
}

/* ---- 5. wNAF ----------------------------------------------------------------- */

static void wnaf_tests(void) {
  int i, k;
  for (i = 0; i < 5000; i++) {
    p256_fe u;
    uint8_t b[32];
    signed char naf[257];
    uint32_t pos[10], neg[10], want[10];
    int len, ok = 1, last = -10;
    rnd_bytes(b, 32);
    if (i == 0) memset(b, 0xff, 32);
    if (i == 1) memset(b, 0, 32);
    if (i == 2) {
      memset(b, 0, 32);
      b[31] = 1;
    }
    p256_from_be(u, b);
    len = p256_wnaf5(naf, u);
    memset(pos, 0, sizeof pos);
    memset(neg, 0, sizeof neg);
    for (k = 0; k < 257; k++) {
      int d = naf[k];
      if (!d) continue;
      if (!(d & 1) || d > 15 || d < -15 || k - last < 5 || k >= len) ok = 0; /* odd, |d| <= 15, spaced */
      last = k;
      { /* add |d| * 2^k into pos or neg (10 x 32-bit words) */
        uint32_t *acc = d > 0 ? pos : neg;
        uint64_t c = (uint64_t)(d > 0 ? d : -d) << (k % 32);
        int w = k / 32;
        while (c && w < 10) {
          c += acc[w];
          acc[w++] = (uint32_t)c;
          c >>= 32;
        }
      }
    }
    for (k = 0; k < 8; k++)
      want[k] = (uint32_t)b[31 - 4 * k] | (uint32_t)b[30 - 4 * k] << 8 | (uint32_t)b[29 - 4 * k] << 16 |
                (uint32_t)b[28 - 4 * k] << 24;
    want[8] = want[9] = 0;
    { /* pos - neg == want */
      int64_t br = 0;
      for (k = 0; k < 10; k++) {
        int64_t v = (int64_t)pos[k] - neg[k] - br;
        br = v < 0;
        if ((uint32_t)v != want[k]) ok = 0;
      }
    }
    check(ok, "wNAF digits reconstruct the scalar", i);
  }
}

/* ---- 6. differential against micro-ecc --------------------------------------- */

static void differential_tests(long iters) {
  uint8_t priv[32], pub[65], other[65], opriv[32], dig[32], sig[IMMU_P256_SIG_MAX], m[IMMU_P256_SIG_MAX + 8];
  long i, agree = 0, valid = 0, mutated_ok = 0;
  immu_verify_cache kc;
  for (i = 0; i < iters; i++) {
    size_t n, ml;
    int a, b, c;
    if (i % 50 == 0) {
      check(immu_ecdsa_make_key(priv, pub) && immu_ecdsa_make_key(opriv, other), "make key", i);
      check(immu_verify_cache_init(&kc, pub, IMMU_CACHE_NO_MEMO), "cache init", i);
    }
    rnd_bytes(dig, 32);
    if (i % 7 == 0) memset(dig, 0xff, 32 - (size_t)(i % 5)); /* digests >= n */
    n = immu_ecdsa_sign(priv, dig, sig);
    a = immu_ecdsa_verify(pub, dig, sig, n);
    b = immu_ecdsa_verify_cached(&kc, pub, dig, sig, n);
    c = uecc_ecdsa_verify(pub, dig, sig, n);
    check(n && a && b && c, "fresh signature verifies on every path", i);
    valid += a;
    check(!immu_ecdsa_verify(other, dig, sig, n), "fresh signature fails under another key", i);
    /* mutations: flip bits, replace bytes, truncate, extend, random r/s */
    memcpy(m, sig, n);
    ml = n;
    switch (rnd() % 6) {
    case 0:
      m[rnd() % ml] ^= (uint8_t)(1u << (rnd() % 8));
      break;
    case 1:
      m[rnd() % ml] = (uint8_t)rnd();
      break;
    case 2:
      ml = rnd() % ml;
      break;
    case 3:
      m[ml++] = (uint8_t)rnd();
      m[1] = (uint8_t)(ml - 2);
      break;
    case 4: /* random 32-byte r and s in valid DER */
      m[0] = 0x30;
      m[1] = 68;
      m[2] = 0x02;
      m[3] = 32;
      rnd_bytes(m + 4, 32);
      m[4] &= 0x7f;
      m[36] = 0x02;
      m[37] = 32;
      rnd_bytes(m + 38, 32);
      m[38] &= 0x7f;
      ml = 70;
      break;
    default:
      dig[rnd() % 32] ^= (uint8_t)(1u << (rnd() % 8));
      break;
    }
    a = immu_ecdsa_verify(pub, dig, m, ml);
    b = immu_ecdsa_verify_cached(&kc, pub, dig, m, ml);
    c = uecc_ecdsa_verify(pub, dig, m, ml);
    check(a == c && b == c, "mutated input: same answer as micro-ecc", i);
    agree += a == c && b == c;
    mutated_ok += a;
  }
  printf("differential vs micro-ecc: %ld iterations, %ld fresh signatures verified, %ld mutated inputs agreed"
         " (%ld of them still valid: the mutation left them unchanged)\n",
         iters, valid, agree, mutated_ok);
}

/* ---- 7. cache semantics ------------------------------------------------------- */

static void cache_tests(void) {
  static immu_verify_cache c;
  uint8_t priv[32], pub[65], opriv[32], other[65], dig[32], sig[IMMU_P256_SIG_MAX], osig[IMMU_P256_SIG_MAX], bad[65];
  size_t n, on;
  int i;
  immu_ecdsa_make_key(priv, pub);
  immu_ecdsa_make_key(opriv, other);
  rnd_bytes(dig, 32);
  n = immu_ecdsa_sign(priv, dig, sig);
  on = immu_ecdsa_sign(opriv, dig, osig);
  check(immu_verify_cache_init(&c, pub, 0) == 1 && c.ready, "cache init", 0);
  check(immu_ecdsa_verify_cached(&c, pub, dig, sig, n) == 1 && c.memo_hits == 0, "first verify: no memo hit", 0);
  check(immu_ecdsa_verify_cached(&c, pub, dig, sig, n) == 1 && c.memo_hits == 1, "second verify: memo hit", 0);
  /* another key through the same cache: plain path, no memo */
  check(immu_ecdsa_verify_cached(&c, other, dig, osig, on) == 1 && c.memo_hits == 1, "other key: plain path", 0);
  check(immu_ecdsa_verify_cached(&c, other, dig, sig, n) == 0, "other key: memo not consulted", 0);
  /* failures are not memoized and never hit */
  sig[n - 1] ^= 1;
  check(immu_ecdsa_verify_cached(&c, pub, dig, sig, n) == 0, "bad signature rejected", 0);
  check(immu_ecdsa_verify_cached(&c, pub, dig, sig, n) == 0 && c.memo_hits == 1, "bad signature rejected again", 0);
  sig[n - 1] ^= 1;
  dig[0] ^= 1;
  check(immu_ecdsa_verify_cached(&c, pub, dig, sig, n) == 0, "memo needs the same digest", 0);
  dig[0] ^= 1;
  check(immu_ecdsa_verify_cached(&c, pub, dig, sig, n - 1) == 0, "memo needs the same length", 0);
  /* more than IMMU_CACHE_MEMO entries: oldest evicted, answers unchanged */
  for (i = 0; i < 3 * IMMU_CACHE_MEMO; i++) {
    uint8_t d2[32], s2[IMMU_P256_SIG_MAX];
    size_t n2;
    rnd_bytes(d2, 32);
    n2 = immu_ecdsa_sign(priv, d2, s2);
    check(immu_ecdsa_verify_cached(&c, pub, d2, s2, n2) == 1, "memo eviction: still verifies", i);
  }
  check(c.memo_used == IMMU_CACHE_MEMO, "memo holds IMMU_CACHE_MEMO entries", 0);
  check(immu_ecdsa_verify_cached(&c, pub, dig, sig, n) == 1, "evicted entry verifies again", 0);
  /* invalid key: init fails, the cache is unused */
  memcpy(bad, pub, 65);
  bad[64] ^= 1;
  check(immu_verify_cache_init(&c, bad, 0) == 0 && !c.ready, "invalid key: init fails", 0);
  check(immu_ecdsa_verify_cached(&c, pub, dig, sig, n) == 1, "unready cache: plain path", 0);
  check(immu_ecdsa_verify_cached(&c, bad, dig, sig, n) == 0, "unready cache: invalid key rejected", 0);
  check(immu_verify_cache_init(0, pub, 0) == 0, "NULL cache: init fails", 0);
  check(immu_ecdsa_verify_cached(0, pub, dig, sig, n) == 1, "NULL cache: plain path", 0);
  check(strstr(immu_ecdsa_impl(), "immu-p256") != 0, "implementation name", 0);
}

int main(int argc, char **argv) {
  long iters = argc > 2 ? atol(argv[2]) : 3000;
  if (argc < 2) {
    fprintf(stderr, "usage: test_p256 tests/vectors/ecdsa_p256.tsv [differential-iterations]\n");
    return 2;
  }
  vector_tests(argv[1]);
  table_tests();
  arith_tests();
  point_tests();
  wnaf_tests();
  differential_tests(iters);
  cache_tests();
  printf("test_p256 (%s): %d checks, %d failures\n", immu_ecdsa_impl(), checks, failures);
  return failures ? 1 : 0;
}
