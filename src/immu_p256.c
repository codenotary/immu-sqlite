/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * ECDSA P-256 signature verification (FIPS 186-5, SHA-256 digests), written
 * for immu-sqlite. Included by immu_verify.c, so the verifier stays one
 * compilation unit (the amalgamation inlines it). Verification handles only
 * public data (key, digest, signature), so nothing here is constant time.
 * Signing stays with micro-ecc (test signer only; the extension signs through
 * a host callback).
 *
 * Field: Montgomery arithmetic mod p with R = 2^256. 64-bit limbs with
 * unsigned __int128 products where the compiler has them; otherwise, or with
 * -DIMMU_P256_PORTABLE, 32-bit limbs with uint64_t products (plain C99). The
 * Montgomery value of a number is the same integer in both builds, so one
 * generated table (immu_p256_table.h, tools/gen_p256_table.py) serves both.
 *
 * Points: Jacobian coordinates (x = X/Z^2, y = Y/Z^3), Z = 0 is the point at
 * infinity. Doubling uses a = -3; additions handle every exceptional case
 * (an input at infinity, equal points, opposite points).
 *
 * u1*G + u2*Q, the cost of a verification:
 *  - G: 8-tooth comb with spacing 32: 255 static affine points, at most 32
 *    mixed additions sharing the last 32 doublings;
 *  - Q, plain key: width-5 wNAF over 8 odd multiples computed per call:
 *    255 doublings and about 43 additions;
 *  - Q, cached key (immu_verify_cache): Q's own comb, so the whole product
 *    takes 31 doublings and at most 64 mixed additions.
 * The final test needs no field inversion: x(R) mod n = r holds iff
 * X = r*Z^2, or X = (r+n)*Z^2 when r + n < p.
 *
 * Acceptance is Go's crypto/ecdsa (immudb verifies with ecdsa.Verify): 1 <= r,
 * s < n (high s accepted), the digest taken as a 256-bit integer mod n, the
 * key a point on the curve with coordinates below p, the result not the
 * point at infinity. tests/vectors/ecdsa_p256.tsv pins it against Go.
 */

#if defined(__SIZEOF_INT128__) && !defined(IMMU_P256_PORTABLE)
#define P256_LIMB_BITS 64
#define P256_NL 4
typedef uint64_t p256_limb;
__extension__ typedef unsigned __int128 p256_dlimb;
#define P256_C4(a, b, c, d) {(a), (b), (c), (d)}
#else
#define P256_LIMB_BITS 32
#define P256_NL 8
typedef uint32_t p256_limb;
typedef uint64_t p256_dlimb;
#define P256_C4(a, b, c, d)                                                                                       \
  {(uint32_t)(a), (uint32_t)((a) >> 32), (uint32_t)(b), (uint32_t)((b) >> 32), (uint32_t)(c),                    \
   (uint32_t)((c) >> 32), (uint32_t)(d), (uint32_t)((d) >> 32)}
#endif

typedef p256_limb p256_fe[P256_NL];

/* The field operations are small and called from a few hot loops; inlining
   them lets the compiler overlap independent multiplications. */
#if defined(__GNUC__) || defined(__clang__)
#define P256_INLINE static inline __attribute__((always_inline))
#else
#define P256_INLINE static
#endif
typedef struct {
  p256_fe x, y;
} p256_affine;
typedef struct {
  p256_fe x, y, z;
} p256_jac;

#include "immu_p256_table.h"

#if P256_LIMB_BITS == 64
#define P256_N0INV ((p256_limb)P256_N0INV64)
#else
#define P256_N0INV ((p256_limb)(P256_N0INV64 & 0xffffffffu))
#endif

/* ---- multi-precision helpers (little-endian limbs) ---------------------- */

static void p256_copy(p256_fe r, const p256_fe a) { memcpy(r, a, sizeof(p256_fe)); }

static int p256_is_zero(const p256_fe a) {
  p256_limb x = 0;
  int i;
  for (i = 0; i < P256_NL; i++) x |= a[i];
  return x == 0;
}

static int p256_eq(const p256_fe a, const p256_fe b) { return memcmp(a, b, sizeof(p256_fe)) == 0; }

/* Add and subtract with carry on limbs. Clang's carry builtins compile to
   one adcs/sbcs (adc/sbb) chain; the portable forms are the fallback. */
#if defined(__has_builtin)
#if __has_builtin(__builtin_addcll) && __has_builtin(__builtin_subcll) && P256_LIMB_BITS == 64
#define P256_CARRY_BUILTINS 1
#endif
#endif

P256_INLINE p256_limb p256_addc(p256_limb a, p256_limb b, p256_limb cin, p256_limb *cout) {
#ifdef P256_CARRY_BUILTINS
  unsigned long long c, s = __builtin_addcll(a, b, cin, &c);
  *cout = (p256_limb)c;
  return (p256_limb)s;
#else
  p256_dlimb s = (p256_dlimb)a + b + cin;
  *cout = (p256_limb)(s >> P256_LIMB_BITS);
  return (p256_limb)s;
#endif
}

P256_INLINE p256_limb p256_subb(p256_limb a, p256_limb b, p256_limb bin, p256_limb *bout) {
#ifdef P256_CARRY_BUILTINS
  unsigned long long c, s = __builtin_subcll(a, b, bin, &c);
  *bout = (p256_limb)c;
  return (p256_limb)s;
#else
  p256_dlimb s = (p256_dlimb)a - b - bin;
  *bout = (p256_limb)(s >> P256_LIMB_BITS) & 1;
  return (p256_limb)s;
#endif
}

/* r = a - b mod 2^256; returns the borrow. */
P256_INLINE p256_limb p256_sub_raw(p256_fe r, const p256_fe a, const p256_fe b) {
  p256_limb borrow = 0;
  int i;
  for (i = 0; i < P256_NL; i++) r[i] = p256_subb(a[i], b[i], borrow, &borrow);
  return borrow;
}

/* r = a + b mod 2^256; returns the carry. */
P256_INLINE p256_limb p256_add_raw(p256_fe r, const p256_fe a, const p256_fe b) {
  p256_limb carry = 0;
  int i;
  for (i = 0; i < P256_NL; i++) r[i] = p256_addc(a[i], b[i], carry, &carry);
  return carry;
}

/* a < b as unsigned 256-bit integers. */
static int p256_lt(const p256_fe a, const p256_fe b) {
  int i;
  for (i = P256_NL - 1; i >= 0; i--)
    if (a[i] != b[i]) return a[i] < b[i];
  return 0;
}

static void p256_from_be(p256_fe r, const uint8_t b[32]) {
  int i, j;
  for (i = 0; i < P256_NL; i++) {
    p256_limb v = 0;
    for (j = 0; j < P256_LIMB_BITS / 8; j++) v |= (p256_limb)b[31 - i * (P256_LIMB_BITS / 8) - j] << (8 * j);
    r[i] = v;
  }
}

static int p256_bit(const p256_fe a, int i) { return (int)((a[i / P256_LIMB_BITS] >> (i % P256_LIMB_BITS)) & 1); }

/* ---- Montgomery arithmetic, shared by the field (mod p) and scalars (mod n) */

#if P256_LIMB_BITS != 64
/* r = a*b/R mod m for a, b < m. minv = -m^-1 mod 2^limb. Result < m.
   Generic (operand scanning), for the 32-bit build; the 64-bit build has
   unrolled versions below. */
static void p256_mont_mul(p256_fe r, const p256_fe a, const p256_fe b, const p256_fe m, p256_limb minv) {
  p256_limb t[2 * P256_NL], hi = 0, d[P256_NL];
  int i, j;
  memset(t, 0, sizeof t);
  for (i = 0; i < P256_NL; i++) {
    p256_dlimb c = 0;
    for (j = 0; j < P256_NL; j++) {
      c += (p256_dlimb)a[i] * b[j] + t[i + j];
      t[i + j] = (p256_limb)c;
      c >>= P256_LIMB_BITS;
    }
    t[i + P256_NL] = (p256_limb)c;
  }
  for (i = 0; i < P256_NL; i++) {
    p256_limb q = t[i] * minv;
    p256_dlimb c = 0;
    for (j = 0; j < P256_NL; j++) {
      c += (p256_dlimb)q * m[j] + t[i + j];
      t[i + j] = (p256_limb)c;
      c >>= P256_LIMB_BITS;
    }
    c += (p256_dlimb)t[i + P256_NL] + hi;
    t[i + P256_NL] = (p256_limb)c;
    hi = (p256_limb)(c >> P256_LIMB_BITS);
  }
  /* t[NL..] + hi*2^256 < 2m: subtract m once if it is >= m */
  if (p256_sub_raw(d, t + P256_NL, m) == 0 || hi) memcpy(r, d, sizeof d);
  else memcpy(r, t + P256_NL, sizeof d);
}
#endif

#if P256_LIMB_BITS == 64
/* t = a*b, 512 bits. Per row the four products first, then their low and
   high halves in two carry chains. */
#define P256_MULLH(lo, hi, x, y)                                                                                 \
  do {                                                                                                          \
    p256_dlimb m__ = (p256_dlimb)(x) * (y);                                                                     \
    lo = (uint64_t)m__;                                                                                         \
    hi = (uint64_t)(m__ >> 64);                                                                                 \
  } while (0)

P256_INLINE void p256_mul_wide(uint64_t t[8], const p256_fe a, const p256_fe b) {
  uint64_t l0, l1, l2, l3, h0, h1, h2, h3, c, c2;
  int i;
  P256_MULLH(l0, h0, a[0], b[0]);
  P256_MULLH(l1, h1, a[0], b[1]);
  P256_MULLH(l2, h2, a[0], b[2]);
  P256_MULLH(l3, h3, a[0], b[3]);
  t[0] = l0;
  t[1] = p256_addc(l1, h0, 0, &c);
  t[2] = p256_addc(l2, h1, c, &c);
  t[3] = p256_addc(l3, h2, c, &c);
  t[4] = h3 + c;
  for (i = 1; i < 4; i++) {
    P256_MULLH(l0, h0, a[i], b[0]);
    P256_MULLH(l1, h1, a[i], b[1]);
    P256_MULLH(l2, h2, a[i], b[2]);
    P256_MULLH(l3, h3, a[i], b[3]);
    t[i] = p256_addc(t[i], l0, 0, &c);
    t[i + 1] = p256_addc(t[i + 1], l1, c, &c);
    t[i + 2] = p256_addc(t[i + 2], l2, c, &c);
    t[i + 3] = p256_addc(t[i + 3], l3, c, &c);
    t[i + 4] = c;
    t[i + 1] = p256_addc(t[i + 1], h0, 0, &c2);
    t[i + 2] = p256_addc(t[i + 2], h1, c2, &c2);
    t[i + 3] = p256_addc(t[i + 3], h2, c2, &c2);
    t[i + 4] = p256_addc(t[i + 4], h3, c2, &c2);
  }
}

/* t = a^2, 512 bits: cross products once, doubled, plus the squares. */
P256_INLINE void p256_sqr_wide(uint64_t t[8], const p256_fe a) {
  uint64_t l01, h01, l02, h02, l03, h03, l12, h12, l13, h13, l23, h23, c, c2;
  uint64_t t1, t2, t3, t4, t5, t6, t7, s0l, s0h, s1l, s1h, s2l, s2h, s3l, s3h;
  P256_MULLH(l01, h01, a[0], a[1]);
  P256_MULLH(l02, h02, a[0], a[2]);
  P256_MULLH(l03, h03, a[0], a[3]);
  P256_MULLH(l12, h12, a[1], a[2]);
  P256_MULLH(l13, h13, a[1], a[3]);
  P256_MULLH(l23, h23, a[2], a[3]);
  /* cross = a0a1 2^64 + a0a2 2^128 + (a0a3 + a1a2) 2^192 + a1a3 2^256 + a2a3 2^320 */
  t1 = l01;
  t2 = p256_addc(h01, l02, 0, &c);
  t3 = p256_addc(h02, l03, c, &c);
  t4 = p256_addc(h03, l13, c, &c);
  t5 = p256_addc(h13, l23, c, &c);
  t6 = h23 + c;
  t3 = p256_addc(t3, l12, 0, &c2);
  t4 = p256_addc(t4, h12, c2, &c2);
  t5 = p256_addc(t5, 0, c2, &c2);
  t6 += c2;
  /* doubled */
  t7 = t6 >> 63;
  t6 = (t6 << 1) | (t5 >> 63);
  t5 = (t5 << 1) | (t4 >> 63);
  t4 = (t4 << 1) | (t3 >> 63);
  t3 = (t3 << 1) | (t2 >> 63);
  t2 = (t2 << 1) | (t1 >> 63);
  t1 <<= 1;
  /* plus the squares */
  P256_MULLH(s0l, s0h, a[0], a[0]);
  P256_MULLH(s1l, s1h, a[1], a[1]);
  P256_MULLH(s2l, s2h, a[2], a[2]);
  P256_MULLH(s3l, s3h, a[3], a[3]);
  t[0] = s0l;
  t[1] = p256_addc(t1, s0h, 0, &c);
  t[2] = p256_addc(t2, s1l, c, &c);
  t[3] = p256_addc(t3, s1h, c, &c);
  t[4] = p256_addc(t4, s2l, c, &c);
  t[5] = p256_addc(t5, s2h, c, &c);
  t[6] = p256_addc(t6, s3l, c, &c);
  t[7] = t7 + s3h + c;
}

P256_INLINE void p256_final_sub64(p256_fe r, const uint64_t x[4], uint64_t hi, const p256_fe m) {
  uint64_t d[4], mask, borrow = 0;
  int i;
  for (i = 0; i < 4; i++) d[i] = p256_subb(x[i], m[i], borrow, &borrow);
  /* keep d unless the subtraction borrowed and there was no carry out */
  mask = (uint64_t)0 - (borrow & (hi ^ 1));
  for (i = 0; i < 4; i++) r[i] = (x[i] & mask) | (d[i] & ~mask);
}

/* r = t/R mod p for t < p*2^256. p = 2^256 - 2^224 + 2^192 + 2^96 - 1 and
   -p^-1 = 1 mod 2^64, so step i takes q = t[i], and adding q*p clears limb
   i with one multiplication: q*p0 + t[i] = q*2^64, which with q*p1*2^64
   gives q*2^96 = (q << 32, q >> 32) at limbs i+1, i+2, then q*p3 at i+3. */
#define P256_RED_STEP(q, a1, a2, a3, a4)                                                                         \
  do {                                                                                                          \
    uint64_t ml_, mh_, c_, c2_;                                                                                 \
    P256_MULLH(ml_, mh_, (q), UINT64_C(0xffffffff00000001));                                                    \
    a1 = p256_addc(a1, (q) << 32, 0, &c_);                                                                      \
    a2 = p256_addc(a2, (q) >> 32, c_, &c_);                                                                     \
    a3 = p256_addc(a3, ml_, c_, &c_);                                                                           \
    a4 = p256_addc(a4, mh_, c_, &c_);                                                                           \
    a4 = p256_addc(a4, hi, 0, &c2_);                                                                            \
    hi = c_ + c2_;                                                                                              \
  } while (0)

P256_INLINE void p256_fe_reduce(p256_fe r, const uint64_t t[8]) {
  uint64_t t0 = t[0], t1 = t[1], t2 = t[2], t3 = t[3], t4 = t[4], t5 = t[5], t6 = t[6], t7 = t[7], hi = 0, x[4];
  P256_RED_STEP(t0, t1, t2, t3, t4);
  P256_RED_STEP(t1, t2, t3, t4, t5);
  P256_RED_STEP(t2, t3, t4, t5, t6);
  P256_RED_STEP(t3, t4, t5, t6, t7);
  x[0] = t4;
  x[1] = t5;
  x[2] = t6;
  x[3] = t7;
  p256_final_sub64(r, x, hi, p256_p);
}

/* r = t/R mod n, generic Montgomery reduction (n has no special form). */
static void p256_sc_reduce(p256_fe r, uint64_t t[8]) {
  uint64_t hi = 0;
  int i, j;
  for (i = 0; i < 4; i++) {
    uint64_t q = t[i] * P256_N0INV64;
    p256_dlimb c = 0;
    for (j = 0; j < 4; j++) {
      c += (p256_dlimb)q * p256_n[j] + t[i + j];
      t[i + j] = (uint64_t)c;
      c >>= 64;
    }
    c += (p256_dlimb)t[i + 4] + hi;
    t[i + 4] = (uint64_t)c;
    hi = (uint64_t)(c >> 64);
  }
  p256_final_sub64(r, t + 4, hi, p256_n);
}

P256_INLINE void fe_mul(p256_fe r, const p256_fe a, const p256_fe b) {
  uint64_t t[8];
  p256_mul_wide(t, a, b);
  p256_fe_reduce(r, t);
}
P256_INLINE void fe_sqr(p256_fe r, const p256_fe a) {
  uint64_t t[8];
  p256_sqr_wide(t, a);
  p256_fe_reduce(r, t);
}
static void sc_mul(p256_fe r, const p256_fe a, const p256_fe b) {
  uint64_t t[8];
  p256_mul_wide(t, a, b);
  p256_sc_reduce(r, t);
}
#else
static void fe_mul(p256_fe r, const p256_fe a, const p256_fe b) { p256_mont_mul(r, a, b, p256_p, 1); }
static void fe_sqr(p256_fe r, const p256_fe a) { p256_mont_mul(r, a, a, p256_p, 1); }
static void sc_mul(p256_fe r, const p256_fe a, const p256_fe b) { p256_mont_mul(r, a, b, p256_n, P256_N0INV); }
#endif

typedef void (*p256_mulfn)(p256_fe, const p256_fe, const p256_fe);

/* r = a^e for a big-endian exponent (Montgomery form in and out), 4-bit
   fixed window. one = R mod m. Public exponents only. */
static void p256_mont_pow(p256_fe r, const p256_fe a, const uint8_t e[32], p256_mulfn mul, const p256_fe one) {
  p256_fe tab[16], acc;
  int i, k, started = 0;
  p256_copy(tab[0], one);
  p256_copy(tab[1], a);
  for (i = 2; i < 16; i++) mul(tab[i], tab[i - 1], a);
  p256_copy(acc, one);
  for (i = 0; i < 64; i++) {
    int nib = (e[i / 2] >> (i % 2 ? 0 : 4)) & 15;
    if (started)
      for (k = 0; k < 4; k++) mul(acc, acc, acc);
    if (nib) {
      if (started) mul(acc, acc, tab[nib]);
      else p256_copy(acc, tab[nib]);
      started = 1;
    }
  }
  p256_copy(r, acc);
}

/* ---- field mod p ---------------------------------------------------------- */

P256_INLINE void fe_add(p256_fe r, const p256_fe a, const p256_fe b) {
  p256_fe t, d;
  p256_limb c = p256_add_raw(t, a, b), borrow = p256_sub_raw(d, t, p256_p);
  p256_limb mask = (p256_limb)0 - (borrow & (c ^ 1)); /* all ones: keep t */
  int i;
  for (i = 0; i < P256_NL; i++) r[i] = (t[i] & mask) | (d[i] & ~mask);
}

P256_INLINE void fe_sub(p256_fe r, const p256_fe a, const p256_fe b) {
  p256_fe t, pm;
  p256_limb mask = (p256_limb)0 - p256_sub_raw(t, a, b); /* all ones: add p back */
  int i;
  for (i = 0; i < P256_NL; i++) pm[i] = p256_p[i] & mask;
  p256_add_raw(r, t, pm);
}

static void fe_neg(p256_fe r, const p256_fe a) {
  p256_fe z;
  memset(z, 0, sizeof z);
  fe_sub(r, z, a);
}

static void fe_to_mont(p256_fe r, const p256_fe a) { fe_mul(r, a, p256_rr); }

/* fe_mul may be always_inline, which GCC refuses to call through a pointer;
   p256_mont_pow gets this out-of-line wrapper instead. */
static void fe_mul_call(p256_fe r, const p256_fe a, const p256_fe b) { fe_mul(r, a, b); }

static void fe_inv(p256_fe r, const p256_fe a) { p256_mont_pow(r, a, p256_p_minus_2, fe_mul_call, p256_one); }

/* ---- points ------------------------------------------------------------- */

static void jac_set_inf(p256_jac *r) { memset(r, 0, sizeof *r); }
static int jac_is_inf(const p256_jac *a) { return p256_is_zero(a->z); }

static void jac_from_affine(p256_jac *r, const p256_affine *a) {
  p256_copy(r->x, a->x);
  p256_copy(r->y, a->y);
  p256_copy(r->z, p256_one);
}

/* r = 2a (dbl-2001-b, a = -3). Infinity stays infinity (Z3 = 0). r may be a. */
static void jac_dbl(p256_jac *r, const p256_jac *a) {
  p256_fe delta, gamma, beta, alpha, t1, t2;
  fe_sqr(delta, a->z);
  fe_sqr(gamma, a->y);
  fe_mul(beta, a->x, gamma);
  fe_sub(t1, a->x, delta);
  fe_add(t2, a->x, delta);
  fe_mul(alpha, t1, t2);
  fe_add(t1, alpha, alpha);
  fe_add(alpha, alpha, t1); /* alpha = 3(X-delta)(X+delta) */
  fe_add(t1, a->y, a->z);
  fe_sqr(t1, t1);
  fe_sub(t1, t1, gamma);
  fe_sub(r->z, t1, delta); /* Z3 = (Y+Z)^2 - gamma - delta */
  fe_add(beta, beta, beta);
  fe_add(beta, beta, beta); /* 4 beta */
  fe_sqr(t1, alpha);
  fe_add(t2, beta, beta);
  fe_sub(r->x, t1, t2); /* X3 = alpha^2 - 8 beta */
  fe_sub(t1, beta, r->x);
  fe_mul(t1, alpha, t1);
  fe_sqr(gamma, gamma);
  fe_add(gamma, gamma, gamma);
  fe_add(gamma, gamma, gamma);
  fe_add(gamma, gamma, gamma); /* 8 gamma^2 */
  fe_sub(r->y, t1, gamma);
}

/* r = a + b, b affine (madd-2007-bl), all cases. r may be a. */
static void jac_add_affine(p256_jac *r, const p256_jac *a, const p256_affine *b) {
  p256_fe z1z1, u2, s2, h, hh, i, j, rr, v, t;
  if (jac_is_inf(a)) {
    jac_from_affine(r, b);
    return;
  }
  fe_sqr(z1z1, a->z);
  fe_mul(u2, b->x, z1z1);
  fe_mul(s2, b->y, a->z);
  fe_mul(s2, s2, z1z1);
  fe_sub(h, u2, a->x);
  fe_sub(rr, s2, a->y);
  if (p256_is_zero(h)) {
    if (p256_is_zero(rr)) jac_dbl(r, a); /* a == b */
    else jac_set_inf(r);                 /* a == -b */
    return;
  }
  fe_add(rr, rr, rr);
  fe_sqr(hh, h);
  fe_add(i, hh, hh);
  fe_add(i, i, i);
  fe_mul(j, h, i);
  fe_mul(v, a->x, i);
  fe_add(t, a->z, h);
  fe_sqr(t, t);
  fe_sub(t, t, z1z1);
  fe_sub(r->z, t, hh); /* Z3 = (Z1+H)^2 - Z1Z1 - HH */
  fe_mul(t, a->y, j);  /* before X3: r may alias a */
  fe_add(t, t, t);     /* 2 Y1 J */
  fe_sqr(i, rr);
  fe_sub(i, i, j);
  fe_sub(i, i, v);
  fe_sub(r->x, i, v); /* X3 = r^2 - J - 2V */
  fe_sub(v, v, r->x);
  fe_mul(v, rr, v);
  fe_sub(r->y, v, t);
}

/* r = a + b, both Jacobian (add-2007-bl), all cases. r may alias a or b. */
static void jac_add(p256_jac *r, const p256_jac *a, const p256_jac *b) {
  p256_fe z1z1, z2z2, u1, u2, s1, s2, h, i, j, rr, v, t;
  if (jac_is_inf(a)) {
    *r = *b;
    return;
  }
  if (jac_is_inf(b)) {
    *r = *a;
    return;
  }
  fe_sqr(z1z1, a->z);
  fe_sqr(z2z2, b->z);
  fe_mul(u1, a->x, z2z2);
  fe_mul(u2, b->x, z1z1);
  fe_mul(s1, a->y, b->z);
  fe_mul(s1, s1, z2z2);
  fe_mul(s2, b->y, a->z);
  fe_mul(s2, s2, z1z1);
  fe_sub(h, u2, u1);
  fe_sub(rr, s2, s1);
  if (p256_is_zero(h)) {
    if (p256_is_zero(rr)) jac_dbl(r, a);
    else jac_set_inf(r);
    return;
  }
  fe_add(rr, rr, rr);
  fe_add(i, h, h);
  fe_sqr(i, i);
  fe_mul(j, h, i);
  fe_mul(v, u1, i);
  fe_add(t, a->z, b->z);
  fe_sqr(t, t);
  fe_sub(t, t, z1z1);
  fe_sub(t, t, z2z2);
  fe_mul(r->z, t, h);
  fe_mul(s1, s1, j);
  fe_add(s1, s1, s1); /* 2 S1 J */
  fe_sqr(t, rr);
  fe_sub(t, t, j);
  fe_sub(t, t, v);
  fe_sub(r->x, t, v);
  fe_sub(v, v, r->x);
  fe_mul(v, rr, v);
  fe_sub(r->y, v, s1);
}

/* Affine coordinates of n Jacobian points, none at infinity, with one field
   inversion (Montgomery's trick). scratch holds n field elements. */
static void jac_to_affine_batch(p256_affine *out, const p256_jac *in, int n, p256_fe *scratch) {
  p256_fe inv, zi, zi2, t;
  int i;
  p256_copy(scratch[0], in[0].z);
  for (i = 1; i < n; i++) fe_mul(scratch[i], scratch[i - 1], in[i].z);
  fe_inv(inv, scratch[n - 1]);
  for (i = n - 1; i >= 0; i--) {
    if (i) {
      fe_mul(zi, inv, scratch[i - 1]);
      fe_mul(inv, inv, in[i].z);
    } else {
      p256_copy(zi, inv);
    }
    fe_sqr(zi2, zi);
    fe_mul(out[i].x, in[i].x, zi2);
    fe_mul(t, zi2, zi);
    fe_mul(out[i].y, in[i].y, t);
  }
}

/* Parse and validate an uncompressed public key: 0x04 || X || Y, X and Y
   below p, on the curve y^2 = x^3 - 3x + b. 1 and q in Montgomery form. */
static int p256_load_key(p256_affine *q, const uint8_t pub[IMMU_P256_PUBKEY_SIZE]) {
  p256_fe x, y, l, rhs, t;
  if (pub[0] != 0x04) return 0;
  p256_from_be(x, pub + 1);
  p256_from_be(y, pub + 33);
  if (!p256_lt(x, p256_p) || !p256_lt(y, p256_p)) return 0;
  fe_to_mont(q->x, x);
  fe_to_mont(q->y, y);
  fe_sqr(l, q->y);
  fe_sqr(rhs, q->x);
  fe_mul(rhs, rhs, q->x);
  fe_add(t, q->x, q->x);
  fe_add(t, t, q->x);
  fe_sub(rhs, rhs, t);
  fe_add(rhs, rhs, p256_b);
  return p256_eq(l, rhs);
}

/* Comb index of column i (0..31): bit k is bit i + 32k of the scalar. */
static unsigned p256_comb_index(const p256_fe u, int i) {
  unsigned idx = 0;
  int k;
  for (k = 0; k < 8; k++) idx |= (unsigned)p256_bit(u, i + 32 * k) << k;
  return idx;
}

/* Width-5 NAF of a scalar below 2^256: naf[i] in {0, ±1, ±3, ..., ±15},
   sum naf[i] 2^i = u. Returns the number of digits (at most 257). */
static int p256_wnaf5(signed char naf[257], const p256_fe u) {
  int bit = 0, carry = 0, len = 0;
  memset(naf, 0, 257);
  while (bit < 256) {
    unsigned word;
    int now, k;
    if (p256_bit(u, bit) == carry) {
      bit++;
      continue;
    }
    now = 256 - bit < 5 ? 256 - bit : 5;
    word = 0;
    for (k = 0; k < now; k++) word |= (unsigned)p256_bit(u, bit + k) << k;
    word += (unsigned)carry;
    carry = (int)((word >> 4) & 1);
    naf[bit] = (signed char)((int)word - (carry << 5));
    len = bit + 1;
    bit += now;
  }
  if (carry) {
    naf[256] = 1;
    len = 257;
  }
  return len;
}

/* Reads entry j (1..255) of a comb table held as raw words (the cache keeps
   it in a uint64_t array whatever the limb size). */
static void p256_comb_load(p256_affine *a, const uint64_t (*raw)[8], unsigned j) {
  memcpy(a, raw[j - 1], sizeof *a);
}


/* Q's comb table (entry j = sum over set bits k of j of 2^(32k) Q, j = 1..255)
   into raw. The entries with top bit k depend only on entries below 2^k, so
   each chunk of up to 32 of them is built with mixed additions and then
   normalized with one inversion: 13 inversions in all, about 5 KB of stack.
   No entry is the point at infinity: its multiplier is below 2^225 < n. */
static void p256_comb_build(uint64_t (*raw)[8], const p256_affine *q) {
  p256_jac tj[8], chunk[32];
  p256_affine teeth[8], out[32], a;
  p256_fe scratch[32];
  int k, j0, i;
  jac_from_affine(&tj[0], q);
  for (k = 1; k < 8; k++) {
    tj[k] = tj[k - 1];
    for (i = 0; i < 32; i++) jac_dbl(&tj[k], &tj[k]);
  }
  jac_to_affine_batch(teeth, tj, 8, scratch);
  for (k = 0; k < 8; k++) {
    int lo = 1 << k, hi = 2 << k;
    for (j0 = lo; j0 < hi; j0 += 32) {
      int n = hi - j0 < 32 ? hi - j0 : 32;
      for (i = 0; i < n; i++) {
        int rest = j0 + i - lo;
        jac_from_affine(&chunk[i], &teeth[k]);
        if (rest) {
          p256_comb_load(&a, (const uint64_t(*)[8])raw, (unsigned)rest);
          jac_add_affine(&chunk[i], &chunk[i], &a);
        }
      }
      jac_to_affine_batch(out, chunk, n, scratch);
      for (i = 0; i < n; i++) memcpy(raw[j0 + i - 1], &out[i], sizeof out[i]);
    }
  }
}

/* a >>= 1, shifting top_bit in at bit 255. */
static void p256_shr1(p256_fe a, p256_limb top_bit) {
  int i;
  for (i = 0; i < P256_NL - 1; i++) a[i] = (a[i] >> 1) | (a[i + 1] << (P256_LIMB_BITS - 1));
  a[P256_NL - 1] = (a[P256_NL - 1] >> 1) | (top_bit << (P256_LIMB_BITS - 1));
}

static int p256_is_one(const p256_fe a) {
  p256_limb x = a[0] ^ 1;
  int i;
  for (i = 1; i < P256_NL; i++) x |= a[i];
  return x == 0;
}

/* x/2 mod n for x < n. */
static void sc_half(p256_fe x) {
  p256_limb c = 0;
  if (x[0] & 1) c = p256_add_raw(x, x, p256_n);
  p256_shr1(x, c);
}

/* x = x - y mod n for x, y < n. */
static void sc_sub(p256_fe x, const p256_fe y) {
  if (p256_sub_raw(x, x, y)) p256_add_raw(x, x, p256_n);
}

/* r = a^-1 mod n for 0 < a < n (plain form), binary extended Euclid
   (variable time: public data). Invariants: x1*a = u, x2*a = v mod n. */
static void sc_inv(p256_fe r, const p256_fe a) {
  p256_fe u, v, x1, x2;
  p256_copy(u, a);
  p256_copy(v, p256_n);
  memset(x1, 0, sizeof x1);
  memset(x2, 0, sizeof x2);
  x1[0] = 1;
  while (!p256_is_one(u) && !p256_is_one(v)) {
    while (!(u[0] & 1)) {
      p256_shr1(u, 0);
      sc_half(x1);
    }
    while (!(v[0] & 1)) {
      p256_shr1(v, 0);
      sc_half(x2);
    }
    if (!p256_lt(u, v)) {
      p256_sub_raw(u, u, v);
      sc_sub(x1, x2);
    } else {
      p256_sub_raw(v, v, u);
      sc_sub(x2, x1);
    }
  }
  p256_copy(r, p256_is_one(u) ? x1 : x2);
}

/* The ECDSA check for a validated key q: 1 if (r, s) (32-byte big-endian
   each) signs digest. qcomb: Q's comb table, or NULL for the wNAF path. */
static int p256_verify_rs(const p256_affine *q, const uint64_t (*qcomb)[8], const uint8_t digest[32],
                          const uint8_t r_be[32], const uint8_t s_be[32]) {
  p256_fe r, s, e, w, u1, u2, t, z2;
  p256_jac acc;
  p256_affine a;
  int i;

  p256_from_be(r, r_be);
  p256_from_be(s, s_be);
  if (p256_is_zero(r) || p256_is_zero(s) || !p256_lt(r, p256_n) || !p256_lt(s, p256_n)) return 0;
  p256_from_be(e, digest); /* 256-bit digest: no truncation, one reduction */
  if (!p256_lt(e, p256_n)) p256_sub_raw(e, e, p256_n);

  /* w = s^-1, then in Montgomery form, so that u1 = e*w and u2 = r*w come
     out plain (below n) */
  sc_inv(t, s);
  sc_mul(w, t, p256_n_rr);
  sc_mul(u1, e, w);
  sc_mul(u2, r, w);

  jac_set_inf(&acc);
  if (qcomb) {
    for (i = 31; i >= 0; i--) {
      unsigned ig = p256_comb_index(u1, i), iq = p256_comb_index(u2, i);
      if (!jac_is_inf(&acc)) jac_dbl(&acc, &acc);
      if (ig) jac_add_affine(&acc, &acc, &p256_g_comb[ig - 1]);
      if (iq) {
        p256_comb_load(&a, qcomb, iq);
        jac_add_affine(&acc, &acc, &a);
      }
    }
  } else {
    p256_jac qt[8], two, neg;
    signed char naf[257];
    int len = p256_wnaf5(naf, u2);
    jac_from_affine(&qt[0], q);
    jac_dbl(&two, &qt[0]);
    for (i = 1; i < 8; i++) jac_add(&qt[i], &qt[i - 1], &two); /* qt[i] = (2i+1) Q */
    for (i = len > 32 ? len - 1 : 31; i >= 0; i--) {
      if (!jac_is_inf(&acc)) jac_dbl(&acc, &acc);
      if (naf[i] > 0) {
        jac_add(&acc, &acc, &qt[naf[i] / 2]);
      } else if (naf[i] < 0) {
        neg = qt[-naf[i] / 2];
        fe_neg(neg.y, neg.y);
        jac_add(&acc, &acc, &neg);
      }
      if (i < 32) {
        unsigned ig = p256_comb_index(u1, i);
        if (ig) jac_add_affine(&acc, &acc, &p256_g_comb[ig - 1]);
      }
    }
  }
  if (jac_is_inf(&acc)) return 0;

  /* x = X/Z^2 in [0, p); accept iff x mod n = r */
  fe_sqr(z2, acc.z);
  fe_to_mont(t, r);
  fe_mul(t, t, z2);
  if (p256_eq(t, acc.x)) return 1;
  if (p256_lt(r, p256_p_minus_n)) { /* x = r + n is possible */
    p256_add_raw(t, r, p256_n);
    fe_to_mont(t, t);
    fe_mul(t, t, z2);
    if (p256_eq(t, acc.x)) return 1;
  }
  return 0;
}
