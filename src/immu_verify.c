/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * immu-sqlite verifier and ledger primitives. See immu_verify.h.
 * Written from the immudb formats as pinned by tests/vectors; no immudb code.
 */
#include "immu_verify.h"

#include <string.h>

/* SHA-256 uses the ARMv8 SHA-256 instructions on 64-bit ARM. Where the
   compiler targets them (__ARM_FEATURE_SHA2: Apple M-series, builds with
   -march=armv8-a+crypto) they are always used. On Linux arm64 without that
   flag (Debian's default GCC, plan-change 59) the instructions are compiled
   in through a target attribute and used if the CPU reports them
   (getauxval(AT_HWCAP) & HWCAP_SHA2), else the portable C. Everything else,
   and builds with -DIMMU_PORTABLE_SHA256, use the portable C. Both are
   tested against the same known answers and vectors. */
#if defined(__aarch64__) && !defined(IMMU_PORTABLE_SHA256)
#if defined(__ARM_FEATURE_SHA2)
#define IMMU_SHA256_ARM 1
#define IMMU_SHA256_TARGET
#elif defined(__linux__) && defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 8
#define IMMU_SHA256_ARM 1
#define IMMU_SHA256_RUNTIME 1
#define IMMU_SHA256_TARGET __attribute__((target("+crypto")))
#elif defined(__linux__) && defined(__clang__) && __clang_major__ >= 16
#define IMMU_SHA256_ARM 1
#define IMMU_SHA256_RUNTIME 1
#define IMMU_SHA256_TARGET __attribute__((target("sha2")))
#endif
#endif
#ifdef IMMU_SHA256_ARM
#include <arm_neon.h>
#endif
#ifdef IMMU_SHA256_RUNTIME
#include <sys/auxv.h>
#ifndef HWCAP_SHA2
#define HWCAP_SHA2 (1UL << 6)
#endif
#endif

/* ---- helpers ------------------------------------------------------------ */

static void put_u16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)v;
}

static void put_u32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static void put_u64(uint8_t *p, uint64_t v) {
  put_u32(p, (uint32_t)(v >> 32));
  put_u32(p + 4, (uint32_t)v);
}

/* ---- SHA-256 ------------------------------------------------------------ */

static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
    0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
    0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
    0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
    0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
    0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
    0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
    0xc67178f2};

#define ROR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

#if !defined(IMMU_SHA256_ARM) || defined(IMMU_SHA256_RUNTIME)
static void sha256_block_c(uint32_t h[8], const uint8_t *p) {
  uint32_t w[64], a, b, c, d, e, f, g, hh, t1, t2;
  int i;
  for (i = 0; i < 16; i++)
    w[i] = ((uint32_t)p[4 * i] << 24) | ((uint32_t)p[4 * i + 1] << 16) |
           ((uint32_t)p[4 * i + 2] << 8) | (uint32_t)p[4 * i + 3];
  for (i = 16; i < 64; i++) {
    uint32_t s0 = ROR32(w[i - 15], 7) ^ ROR32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = ROR32(w[i - 2], 17) ^ ROR32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  a = h[0]; b = h[1]; c = h[2]; d = h[3];
  e = h[4]; f = h[5]; g = h[6]; hh = h[7];
  for (i = 0; i < 64; i++) {
    t1 = hh + (ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
    t2 = (ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
    hh = g; g = f; f = e; e = d + t1;
    d = c; c = b; b = a; a = t1 + t2;
  }
  h[0] += a; h[1] += b; h[2] += c; h[3] += d;
  h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}
#endif

#ifdef IMMU_SHA256_ARM
/* 16 groups of 4 rounds. m[] holds the next 16 schedule words; after group
   i uses m[i % 4], it is replaced by the words for group i + 4. */
IMMU_SHA256_TARGET static void sha256_block_arm(uint32_t h[8], const uint8_t *p) {
  uint32x4_t s0 = vld1q_u32(&h[0]), s1 = vld1q_u32(&h[4]); /* abcd, efgh */
  uint32x4_t save0 = s0, save1 = s1, m[4];
  int i;
  for (i = 0; i < 4; i++) m[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(p + 16 * i)));
  for (i = 0; i < 16; i++) {
    uint32x4_t wk = vaddq_u32(m[i & 3], vld1q_u32(&K256[4 * i]));
    uint32x4_t prev = s0;
    s0 = vsha256hq_u32(s0, s1, wk);
    s1 = vsha256h2q_u32(s1, prev, wk);
    if (i < 12)
      m[i & 3] = vsha256su1q_u32(vsha256su0q_u32(m[i & 3], m[(i + 1) & 3]), m[(i + 2) & 3], m[(i + 3) & 3]);
  }
  vst1q_u32(&h[0], vaddq_u32(s0, save0));
  vst1q_u32(&h[4], vaddq_u32(s1, save1));
}
/* Two independent blocks interleaved: one block alone is bound by the
   latency of the SHA-256 instructions, two keep the unit busy. */
IMMU_SHA256_TARGET static void sha256_block2_arm(uint32_t ha[8], const uint8_t *pa, uint32_t hb[8], const uint8_t *pb) {
  uint32x4_t a0 = vld1q_u32(&ha[0]), a1 = vld1q_u32(&ha[4]), b0 = vld1q_u32(&hb[0]), b1 = vld1q_u32(&hb[4]);
  uint32x4_t sa0 = a0, sa1 = a1, sb0 = b0, sb1 = b1, ma[4], mb[4];
  int i;
  for (i = 0; i < 4; i++) {
    ma[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(pa + 16 * i)));
    mb[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(pb + 16 * i)));
  }
  for (i = 0; i < 16; i++) {
    uint32x4_t k = vld1q_u32(&K256[4 * i]);
    uint32x4_t wa = vaddq_u32(ma[i & 3], k), wb = vaddq_u32(mb[i & 3], k);
    uint32x4_t prev_a = a0, prev_b = b0;
    a0 = vsha256hq_u32(a0, a1, wa);
    b0 = vsha256hq_u32(b0, b1, wb);
    a1 = vsha256h2q_u32(a1, prev_a, wa);
    b1 = vsha256h2q_u32(b1, prev_b, wb);
    if (i < 12) {
      ma[i & 3] = vsha256su1q_u32(vsha256su0q_u32(ma[i & 3], ma[(i + 1) & 3]), ma[(i + 2) & 3], ma[(i + 3) & 3]);
      mb[i & 3] = vsha256su1q_u32(vsha256su0q_u32(mb[i & 3], mb[(i + 1) & 3]), mb[(i + 2) & 3], mb[(i + 3) & 3]);
    }
  }
  vst1q_u32(&ha[0], vaddq_u32(a0, sa0));
  vst1q_u32(&ha[4], vaddq_u32(a1, sa1));
  vst1q_u32(&hb[0], vaddq_u32(b0, sb0));
  vst1q_u32(&hb[4], vaddq_u32(b1, sb1));
}
#endif

#ifdef IMMU_SHA256_RUNTIME
/* 1 if the CPU has the SHA-256 instructions. Asked once; a race between
   threads stores the same value. */
static volatile int sha256_hw_state = -1;
static int sha256_hw(void) {
  int v = sha256_hw_state;
  if (v < 0) sha256_hw_state = v = (getauxval(AT_HWCAP) & HWCAP_SHA2) != 0;
  return v;
}
static void sha256_block(uint32_t h[8], const uint8_t *p) {
  if (sha256_hw()) sha256_block_arm(h, p);
  else sha256_block_c(h, p);
}
static void sha256_block2(uint32_t ha[8], const uint8_t *pa, uint32_t hb[8], const uint8_t *pb) {
  if (sha256_hw()) {
    sha256_block2_arm(ha, pa, hb, pb);
  } else {
    sha256_block_c(ha, pa);
    sha256_block_c(hb, pb);
  }
}
#elif defined(IMMU_SHA256_ARM)
#define sha256_hw() 1
#define sha256_block sha256_block_arm
#define sha256_block2 sha256_block2_arm
#else
#define sha256_hw() 0
#define sha256_block sha256_block_c
static void sha256_block2(uint32_t ha[8], const uint8_t *pa, uint32_t hb[8], const uint8_t *pb) {
  sha256_block_c(ha, pa);
  sha256_block_c(hb, pb);
}
#endif

static const uint32_t sha256_iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                      0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};

const char *immu_sha256_impl(void) { return sha256_hw() ? "armv8-sha2" : "portable"; }

void immu_sha256_init(immu_sha256_ctx *c) {
  memcpy(c->h, sha256_iv, sizeof sha256_iv);
  c->total = 0;
  c->buf_len = 0;
}

void immu_sha256_update(immu_sha256_ctx *c, const void *data, size_t n) {
  const uint8_t *p = data;
  c->total += n;
  if (c->buf_len) {
    size_t take = 64 - c->buf_len;
    if (take > n) take = n;
    memcpy(c->buf + c->buf_len, p, take);
    c->buf_len += take;
    p += take;
    n -= take;
    if (c->buf_len < 64) return;
    sha256_block(c->h, c->buf);
    c->buf_len = 0;
  }
  while (n >= 64) {
    sha256_block(c->h, p);
    p += 64;
    n -= 64;
  }
  if (n) {
    memcpy(c->buf, p, n);
    c->buf_len = n;
  }
}

void immu_sha256_final(immu_sha256_ctx *c, uint8_t out[IMMU_HASH_SIZE]) {
  uint64_t bits = c->total * 8;
  int i;
  c->buf[c->buf_len++] = 0x80;
  if (c->buf_len > 56) {
    memset(c->buf + c->buf_len, 0, 64 - c->buf_len);
    sha256_block(c->h, c->buf);
    c->buf_len = 0;
  }
  memset(c->buf + c->buf_len, 0, 56 - c->buf_len);
  put_u64(c->buf + 56, bits);
  sha256_block(c->h, c->buf);
  for (i = 0; i < 8; i++) put_u32(out + 4 * i, c->h[i]);
  memset(c, 0, sizeof *c);
}

/* Short messages (at most SHA_SMALL_MAX bytes: one or two blocks) are hashed
   from a padded copy, without the streaming context: hash trees, entry
   digests and headers are all short. */
#define SHA_SMALL_MAX 119

/* Pads a message of n <= SHA_SMALL_MAX bytes already in b[0..n); returns
   the number of blocks (1 or 2). */
static int sha256_pad_small(uint8_t b[128], size_t n) {
  size_t end = n <= 55 ? 64 : 128;
  b[n] = 0x80;
  memset(b + n + 1, 0, end - 8 - n - 1);
  put_u64(b + end - 8, (uint64_t)n * 8);
  return (int)(end / 64);
}

static void sha256_out(const uint32_t h[8], uint8_t out[IMMU_HASH_SIZE]) {
  int i;
  for (i = 0; i < 8; i++) put_u32(out + 4 * i, h[i]);
}

/* Hashes of two padded short messages, interleaved where both have a block. */
static void sha256_padded2(const uint8_t *a, int na, const uint8_t *b, int nb, uint8_t oa[IMMU_HASH_SIZE],
                           uint8_t ob[IMMU_HASH_SIZE]) {
  uint32_t ha[8], hb[8];
  memcpy(ha, sha256_iv, sizeof ha);
  memcpy(hb, sha256_iv, sizeof hb);
  sha256_block2(ha, a, hb, b);
  if (na == 2 && nb == 2) sha256_block2(ha, a + 64, hb, b + 64);
  else if (na == 2) sha256_block(ha, a + 64);
  else if (nb == 2) sha256_block(hb, b + 64);
  sha256_out(ha, oa);
  sha256_out(hb, ob);
}

static void sha256_small(const void *data, size_t n, uint8_t out[IMMU_HASH_SIZE]) {
  uint8_t b[128];
  uint32_t h[8];
  int nb;
  if (n) memcpy(b, data, n);
  nb = sha256_pad_small(b, n);
  memcpy(h, sha256_iv, sizeof h);
  sha256_block(h, b);
  if (nb == 2) sha256_block(h, b + 64);
  sha256_out(h, out);
}

void immu_sha256(const void *data, size_t n, uint8_t out[IMMU_HASH_SIZE]) {
  immu_sha256_ctx c;
  if (n <= SHA_SMALL_MAX) {
    sha256_small(data, n, out);
    return;
  }
  immu_sha256_init(&c);
  immu_sha256_update(&c, data, n);
  immu_sha256_final(&c, out);
}

/* ---- ECDSA P-256 (micro-ecc v1.2, BSD-2-Clause, src/vendor/micro-ecc) -------
   Included as part of this file so the verifier stays one compilation unit.
   Configuration: secp256r1 only, portable C. Its public symbols get an immu_
   prefix so a host that links micro-ecc itself does not clash. */

#define uECC_PLATFORM 0 /* uECC_arch_other: no assembly */
#define uECC_SUPPORTS_secp160r1 0
#define uECC_SUPPORTS_secp192r1 0
#define uECC_SUPPORTS_secp224r1 0
#define uECC_SUPPORTS_secp256r1 1
#define uECC_SUPPORTS_secp256k1 0
#define uECC_SUPPORT_COMPRESSED_POINT 0
#define uECC_compress immu_uECC_compress
#define uECC_compute_public_key immu_uECC_compute_public_key
#define uECC_curve_private_key_size immu_uECC_curve_private_key_size
#define uECC_curve_public_key_size immu_uECC_curve_public_key_size
#define uECC_decompress immu_uECC_decompress
#define uECC_get_rng immu_uECC_get_rng
#define uECC_make_key immu_uECC_make_key
#define uECC_secp256r1 immu_uECC_secp256r1
#define uECC_set_rng immu_uECC_set_rng
#define uECC_shared_secret immu_uECC_shared_secret
#define uECC_sign immu_uECC_sign
#define uECC_sign_deterministic immu_uECC_sign_deterministic
#define uECC_sign_with_k immu_uECC_sign_with_k
#define uECC_valid_public_key immu_uECC_valid_public_key
#define uECC_verify immu_uECC_verify

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-variable"
#endif
#include "vendor/micro-ecc/uECC.c"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

void immu_state_digest(const char *db, size_t db_len, uint64_t tx_id, const uint8_t alh[IMMU_HASH_SIZE],
                       uint8_t out[IMMU_HASH_SIZE]) {
  immu_sha256_ctx c;
  uint8_t n[8];
  immu_sha256_init(&c);
  put_u32(n, (uint32_t)db_len);
  immu_sha256_update(&c, n, 4);
  if (db_len) immu_sha256_update(&c, db, db_len);
  put_u64(n, tx_id);
  immu_sha256_update(&c, n, 8);
  immu_sha256_update(&c, alh, IMMU_HASH_SIZE);
  immu_sha256_final(&c, out);
}

/* One DER INTEGER: positive, minimally encoded, at most 32 value bytes after
   an optional 0x00 sign byte; written to a 32-byte big-endian field.
   Returns the bytes consumed (tag and length included) or 0. */
static size_t der_int(const uint8_t *p, size_t n, uint8_t out[32]) {
  size_t len, total;
  if (n < 3 || p[0] != 0x02) return 0;
  len = p[1];
  total = len + 2;
  if (len < 1 || len > 33 || total > n) return 0;
  p += 2;
  if (p[0] & 0x80) return 0;                               /* negative */
  if (len > 1 && p[0] == 0x00 && !(p[1] & 0x80)) return 0; /* not minimal */
  if (len == 33) { /* only a sign byte may precede 32 value bytes */
    if (p[0] != 0x00) return 0;
    p++;
    len--;
  }
  memset(out, 0, 32);
  memcpy(out + 32 - len, p, len);
  return total;
}

/* Strict DER SEQUENCE { r INTEGER, s INTEGER } into rs (r || s, 32 bytes
   each, big-endian). 1 or 0. */
static int der_sig(const uint8_t *sig, size_t sig_len, uint8_t rs[64]) {
  size_t a, b;
  if (!sig || sig_len < 8 || sig_len > IMMU_P256_SIG_MAX) return 0;
  if (sig[0] != 0x30 || (size_t)sig[1] != sig_len - 2) return 0; /* SEQUENCE, exact length */
  a = der_int(sig + 2, sig_len - 2, rs);
  if (!a) return 0;
  b = der_int(sig + 2 + a, sig_len - 2 - a, rs + 32);
  return b && 2 + a + b == sig_len; /* no trailing bytes */
}

#ifdef IMMU_P256_TEST
/* micro-ecc's verification, kept as an independent cross-check for the tests
   (tests/test_p256.c includes this file). Same DER and key rules as
   immu_ecdsa_verify. */
static int uecc_ecdsa_verify(const uint8_t pub[IMMU_P256_PUBKEY_SIZE], const uint8_t digest[IMMU_HASH_SIZE],
                             const uint8_t *sig, size_t sig_len) {
  uint8_t rs[64];
  if (!pub || pub[0] != 0x04 || !der_sig(sig, sig_len, rs)) return 0;
  if (!immu_uECC_valid_public_key(pub + 1, immu_uECC_secp256r1())) return 0;
  return immu_uECC_verify(pub + 1, digest, IMMU_HASH_SIZE, rs, immu_uECC_secp256r1()) == 1;
}
#endif

#include "immu_p256.c"

const char *immu_ecdsa_impl(void) {
  return P256_LIMB_BITS == 64 ? "immu-p256, 64-bit limbs" : "immu-p256, 32-bit limbs";
}

int immu_verify_cache_init(immu_verify_cache *c, const uint8_t pub[IMMU_P256_PUBKEY_SIZE], unsigned flags) {
  p256_affine q;
  if (!c) return 0;
  memset(c, 0, sizeof *c);
  if (!pub || !p256_load_key(&q, pub)) return 0;
  memcpy(c->key, pub, IMMU_P256_PUBKEY_SIZE);
  c->flags = flags;
  p256_comb_build(c->comb, &q);
  c->ready = 1;
  return 1;
}

int immu_ecdsa_verify_cached(immu_verify_cache *c, const uint8_t pub[IMMU_P256_PUBKEY_SIZE],
                             const uint8_t digest[IMMU_HASH_SIZE], const uint8_t *sig, size_t sig_len) {
  uint8_t rs[64];
  p256_affine q;
  unsigned i;
  int ok;
  if (!pub || !digest || !der_sig(sig, sig_len, rs)) return 0;
  if (c && (!c->ready || memcmp(c->key, pub, IMMU_P256_PUBKEY_SIZE) != 0)) c = 0;
  if (c && !(c->flags & IMMU_CACHE_NO_MEMO))
    for (i = 0; i < c->memo_used; i++)
      if (c->memo[i].sig_len == sig_len && memcmp(c->memo[i].digest, digest, IMMU_HASH_SIZE) == 0 &&
          memcmp(c->memo[i].sig, sig, sig_len) == 0) {
        c->memo_hits++;
        return 1;
      }
  if (c) {
    memcpy(&q, c->comb[0], sizeof q); /* entry 1 is Q itself, validated at init */
    ok = p256_verify_rs(&q, (const uint64_t(*)[8])c->comb, digest, rs, rs + 32);
  } else {
    ok = p256_load_key(&q, pub) && p256_verify_rs(&q, 0, digest, rs, rs + 32);
  }
  if (ok && c && !(c->flags & IMMU_CACHE_NO_MEMO)) {
    i = c->memo_next;
    c->memo_next = (i + 1) % IMMU_CACHE_MEMO;
    if (c->memo_used < IMMU_CACHE_MEMO) c->memo_used++;
    memcpy(c->memo[i].digest, digest, IMMU_HASH_SIZE);
    memcpy(c->memo[i].sig, sig, sig_len);
    c->memo[i].sig_len = sig_len;
  }
  return ok;
}

int immu_ecdsa_verify(const uint8_t pub[IMMU_P256_PUBKEY_SIZE], const uint8_t digest[IMMU_HASH_SIZE],
                      const uint8_t *sig, size_t sig_len) {
  return immu_ecdsa_verify_cached(0, pub, digest, sig, sig_len);
}

/* IMMU_OMIT_KEYGEN leaves out key generation and signing, the only code
   that reaches micro-ecc's operating-system random source (/dev/urandom).
   For builds without an operating system, such as WebAssembly; the host
   signs with its own ECDSA and immu_attach_signature. */
#ifndef IMMU_OMIT_KEYGEN
/* DER INTEGER from a 32-byte big-endian value. */
static size_t der_put_int(uint8_t *out, const uint8_t v[32]) {
  size_t i = 0, len;
  while (i < 31 && v[i] == 0) i++;
  len = 32 - i;
  out[0] = 0x02;
  if (v[i] & 0x80) {
    out[1] = (uint8_t)(len + 1);
    out[2] = 0x00;
    memcpy(out + 3, v + i, len);
    return len + 3;
  }
  out[1] = (uint8_t)len;
  memcpy(out + 2, v + i, len);
  return len + 2;
}

int immu_ecdsa_make_key(uint8_t priv[32], uint8_t pub[IMMU_P256_PUBKEY_SIZE]) {
  pub[0] = 0x04;
  return immu_uECC_make_key(pub + 1, priv, immu_uECC_secp256r1()) == 1;
}

size_t immu_ecdsa_sign(const uint8_t priv[32], const uint8_t digest[IMMU_HASH_SIZE],
                       uint8_t sig[IMMU_P256_SIG_MAX]) {
  uint8_t rs[64], tmp[IMMU_P256_SIG_MAX];
  size_t n;
  if (immu_uECC_sign(priv, digest, IMMU_HASH_SIZE, rs, immu_uECC_secp256r1()) != 1) return 0;
  n = der_put_int(tmp, rs);
  n += der_put_int(tmp + n, rs + 32);
  sig[0] = 0x30;
  sig[1] = (uint8_t)n;
  memcpy(sig + 2, tmp, n);
  return n + 2;
}
#endif /* IMMU_OMIT_KEYGEN */

/* ---- entries and trees --------------------------------------------------- */

/* Entry digest message mdLen(2) || md || keyLen(2) || key || hvalue written
   to b; its length, or 0 if it does not fit a short message. */
static size_t entry_msg(uint8_t b[128], const uint8_t *md, size_t md_len, const uint8_t *key, size_t key_len,
                        const uint8_t hvalue[IMMU_HASH_SIZE]) {
  size_t n = 4 + md_len + key_len + IMMU_HASH_SIZE;
  if (n > SHA_SMALL_MAX) return 0;
  put_u16(b, (uint16_t)md_len);
  if (md_len) memcpy(b + 2, md, md_len);
  put_u16(b + 2 + md_len, (uint16_t)key_len);
  if (key_len) memcpy(b + 4 + md_len, key, key_len);
  memcpy(b + 4 + md_len + key_len, hvalue, IMMU_HASH_SIZE);
  return n;
}

int immu_entry_digest(const uint8_t *md, size_t md_len, const uint8_t *key, size_t key_len,
                      const uint8_t hvalue[IMMU_HASH_SIZE], uint8_t out[IMMU_HASH_SIZE]) {
  immu_sha256_ctx c;
  uint8_t len[2], b[128];
  size_t n;
  if (md_len > 0xffff || key_len > 0xffff) return 0;
  if ((n = entry_msg(b, md, md_len, key, key_len, hvalue)) != 0) {
    sha256_small(b, n, out);
    return 1;
  }
  immu_sha256_init(&c);
  put_u16(len, (uint16_t)md_len);
  immu_sha256_update(&c, len, 2);
  if (md_len) immu_sha256_update(&c, md, md_len);
  put_u16(len, (uint16_t)key_len);
  immu_sha256_update(&c, len, 2);
  if (key_len) immu_sha256_update(&c, key, key_len);
  immu_sha256_update(&c, hvalue, IMMU_HASH_SIZE);
  immu_sha256_final(&c, out);
  return 1;
}

static void leaf_hash(const uint8_t item[IMMU_HASH_SIZE], uint8_t out[IMMU_HASH_SIZE]) {
  uint8_t b[1 + IMMU_HASH_SIZE];
  b[0] = 0x00;
  memcpy(b + 1, item, IMMU_HASH_SIZE);
  sha256_small(b, sizeof b, out);
}

static void node_hash(const uint8_t l[IMMU_HASH_SIZE], const uint8_t r[IMMU_HASH_SIZE],
                      uint8_t out[IMMU_HASH_SIZE]) {
  uint8_t b[1 + 2 * IMMU_HASH_SIZE];
  b[0] = 0x01;
  memcpy(b + 1, l, IMMU_HASH_SIZE);
  memcpy(b + 1 + IMMU_HASH_SIZE, r, IMMU_HASH_SIZE);
  sha256_small(b, sizeof b, out);
}

/* Leaf hashes of items[0..n) into out (may be items), two at a time. */
static void leaf_hashes(const uint8_t (*items)[IMMU_HASH_SIZE], size_t n, uint8_t (*out)[IMMU_HASH_SIZE]) {
  uint8_t a[128], b[128];
  size_t i;
  for (i = 0; i + 1 < n; i += 2) {
    a[0] = b[0] = 0x00;
    memcpy(a + 1, items[i], IMMU_HASH_SIZE);
    memcpy(b + 1, items[i + 1], IMMU_HASH_SIZE);
    sha256_pad_small(a, 1 + IMMU_HASH_SIZE);
    sha256_pad_small(b, 1 + IMMU_HASH_SIZE);
    sha256_padded2(a, 1, b, 1, out[i], out[i + 1]);
  }
  if (i < n) leaf_hash(items[i], out[i]);
}

/* One level up, in place: h[i/2] = node(h[i], h[i+1]); an unpaired last
   node moves up unchanged (the RFC 6962 shape). Two nodes at a time. */
static void node_level(uint8_t (*h)[IMMU_HASH_SIZE], size_t width) {
  uint8_t a[128], b[128];
  size_t i = 0;
  for (; i + 3 < width; i += 4) {
    a[0] = b[0] = 0x01;
    memcpy(a + 1, h[i], 2 * IMMU_HASH_SIZE);
    memcpy(b + 1, h[i + 2], 2 * IMMU_HASH_SIZE);
    sha256_pad_small(a, 1 + 2 * IMMU_HASH_SIZE);
    sha256_pad_small(b, 1 + 2 * IMMU_HASH_SIZE);
    sha256_padded2(a, 2, b, 2, h[i / 2], h[i / 2 + 1]);
  }
  if (i + 1 < width) {
    node_hash(h[i], h[i + 1], h[i / 2]);
    i += 2;
  }
  if (i < width) memmove(h[i / 2], h[i], IMMU_HASH_SIZE);
}

int immu_tree_root(const uint8_t (*items)[IMMU_HASH_SIZE], size_t n,
                   uint8_t (*scratch)[IMMU_HASH_SIZE], uint8_t out[IMMU_HASH_SIZE]) {
  size_t width;
  if (n == 0) return 0;
  leaf_hashes(items, n, scratch);
  for (width = n; width > 1; width = (width + 1) / 2) node_level(scratch, width);
  memcpy(out, scratch[0], IMMU_HASH_SIZE);
  return 1;
}

int immu_tree_root_path(const uint8_t (*items)[IMMU_HASH_SIZE], size_t n, size_t m,
                        uint8_t (*scratch)[IMMU_HASH_SIZE], uint8_t root[IMMU_HASH_SIZE],
                        uint8_t (*path)[IMMU_HASH_SIZE], size_t *path_len) {
  size_t width, idx = m, k = 0;
  if (n == 0) return 0;
  leaf_hashes(items, n, scratch);
  for (width = n; width > 1; width = (width + 1) / 2) {
    if (m < n && (idx ^ 1) < width) memcpy(path[k++], scratch[idx ^ 1], IMMU_HASH_SIZE);
    node_level(scratch, width);
    idx >>= 1;
  }
  memcpy(root, scratch[0], IMMU_HASH_SIZE);
  if (path_len) *path_len = k;
  return 1;
}

void immu_tree_acc_init(immu_tree_acc *t) { memset(t, 0, sizeof *t); }

/* Appends a complete subtree of 2^level leaves with root h; t->size must be
   a multiple of 2^level. */
static void tree_acc_push(immu_tree_acc *t, int level, const uint8_t h[IMMU_HASH_SIZE]) {
  uint8_t carry[IMMU_HASH_SIZE];
  uint64_t add = (uint64_t)1 << level;
  memcpy(carry, h, IMMU_HASH_SIZE);
  while (t->size & ((uint64_t)1 << level)) {
    node_hash(t->frontier[level], carry, carry);
    level++;
  }
  memcpy(t->frontier[level], carry, IMMU_HASH_SIZE);
  t->size += add;
}

void immu_tree_acc_append(immu_tree_acc *t, const uint8_t item[IMMU_HASH_SIZE]) {
  uint8_t leaf[IMMU_HASH_SIZE];
  leaf_hash(item, leaf);
  tree_acc_push(t, 0, leaf);
}

void immu_tree_acc_root(const immu_tree_acc *t, uint8_t out[IMMU_HASH_SIZE]) {
  uint8_t acc[IMMU_HASH_SIZE];
  int level, have = 0;
  if (t->size == 0) {
    memset(out, 0, IMMU_HASH_SIZE);
    return;
  }
  /* Complete subtrees, smallest (rightmost) first; each larger one is a left
     sibling of everything to its right. */
  for (level = 0; level < 64; level++) {
    if (!(t->size & ((uint64_t)1 << level))) continue;
    if (!have) {
      memcpy(acc, t->frontier[level], IMMU_HASH_SIZE);
      have = 1;
    } else {
      node_hash(t->frontier[level], acc, acc);
    }
  }
  memcpy(out, acc, IMMU_HASH_SIZE);
}

/* ---- transaction header ------------------------------------------------- */

void immu_genesis_prev_alh(uint8_t out[IMMU_HASH_SIZE]) { immu_sha256("", 0, out); }

static int header_ok(const immu_tx_header *h) {
  return h->version == 1 && h->md_len <= 0xffff && (h->md_len == 0 || h->md);
}

/* ts(8) version(2) mdLen(2) md nentries(4) Eh BlTxID(8) BlRoot */
static size_t inner_bytes(const immu_tx_header *h, uint8_t *p) {
  uint8_t *s = p;
  put_u64(p, (uint64_t)h->ts); p += 8;
  put_u16(p, h->version); p += 2;
  put_u16(p, (uint16_t)h->md_len); p += 2;
  if (h->md_len) { memcpy(p, h->md, h->md_len); p += h->md_len; }
  put_u32(p, h->nentries); p += 4;
  memcpy(p, h->eh, IMMU_HASH_SIZE); p += IMMU_HASH_SIZE;
  put_u64(p, h->bl_tx_id); p += 8;
  memcpy(p, h->bl_root, IMMU_HASH_SIZE); p += IMMU_HASH_SIZE;
  return (size_t)(p - s);
}

#define INNER_FIXED (8 + 2 + 2 + 4 + IMMU_HASH_SIZE + 8 + IMMU_HASH_SIZE)

size_t immu_tx_header_bytes(const immu_tx_header *h, uint8_t *out, size_t cap) {
  size_t need;
  if (!header_ok(h)) return 0;
  need = 8 + IMMU_HASH_SIZE + INNER_FIXED + h->md_len;
  if (out && cap >= need) {
    put_u64(out, h->id);
    memcpy(out + 8, h->prev_alh, IMMU_HASH_SIZE);
    inner_bytes(h, out + 8 + IMMU_HASH_SIZE);
  }
  return need;
}

int immu_tx_inner_hash(const immu_tx_header *h, uint8_t out[IMMU_HASH_SIZE]) {
  immu_sha256_ctx c;
  uint8_t fixed[12];
  if (!header_ok(h)) return 0;
  /* Same bytes as inner_bytes(), streamed so md needs no buffer. */
  immu_sha256_init(&c);
  put_u64(fixed, (uint64_t)h->ts);
  put_u16(fixed + 8, h->version);
  put_u16(fixed + 10, (uint16_t)h->md_len);
  immu_sha256_update(&c, fixed, 12);
  if (h->md_len) immu_sha256_update(&c, h->md, h->md_len);
  put_u32(fixed, h->nentries);
  immu_sha256_update(&c, fixed, 4);
  immu_sha256_update(&c, h->eh, IMMU_HASH_SIZE);
  put_u64(fixed, h->bl_tx_id);
  immu_sha256_update(&c, fixed, 8);
  immu_sha256_update(&c, h->bl_root, IMMU_HASH_SIZE);
  immu_sha256_final(&c, out);
  return 1;
}

int immu_tx_alh(const immu_tx_header *h, uint8_t out[IMMU_HASH_SIZE]) {
  uint8_t b[8 + 2 * IMMU_HASH_SIZE];
  if (!immu_tx_inner_hash(h, b + 8 + IMMU_HASH_SIZE)) return 0;
  put_u64(b, h->id);
  memcpy(b + 8, h->prev_alh, IMMU_HASH_SIZE);
  immu_sha256(b, sizeof b, out);
  return 1;
}

/* ---- current-value index primitives (decisions phase3-4 §5, §6) -------- */

void immu_index_leaf_value(uint64_t tx_id, const uint8_t hvalue[IMMU_HASH_SIZE], int deleted,
                           uint8_t out[IMMU_HASH_SIZE]) {
  uint8_t b[8 + IMMU_HASH_SIZE + 1];
  put_u64(b, tx_id);
  memcpy(b + 8, hvalue, IMMU_HASH_SIZE);
  b[8 + IMMU_HASH_SIZE] = (uint8_t)(deleted ? 1 : 0);
  immu_sha256(b, sizeof b, out);
}

void immu_index_leaf_hash(const uint8_t key_hash[IMMU_HASH_SIZE], const uint8_t leaf_value[IMMU_HASH_SIZE],
                          uint8_t out[IMMU_HASH_SIZE]) {
  uint8_t b[1 + 2 * IMMU_HASH_SIZE];
  b[0] = 0x02;
  memcpy(b + 1, key_hash, IMMU_HASH_SIZE);
  memcpy(b + 1 + IMMU_HASH_SIZE, leaf_value, IMMU_HASH_SIZE);
  immu_sha256(b, sizeof b, out);
}

void immu_index_node_hash(const uint8_t left[IMMU_HASH_SIZE], const uint8_t right[IMMU_HASH_SIZE],
                          uint8_t out[IMMU_HASH_SIZE]) {
  uint8_t b[1 + 2 * IMMU_HASH_SIZE];
  b[0] = 0x03;
  memcpy(b + 1, left, IMMU_HASH_SIZE);
  memcpy(b + 1 + IMMU_HASH_SIZE, right, IMMU_HASH_SIZE);
  immu_sha256(b, sizeof b, out);
}

static const char IDX_KEY[] = "immu.idx";

void immu_index_md(const uint8_t root[IMMU_HASH_SIZE], uint8_t out[IMMU_INDEX_MD_LEN]) {
  static const char hx[] = "0123456789abcdef";
  int i;
  out[0] = 0x01; /* TxMetadata attribute: extra */
  out[1] = 0x00;
  out[2] = IMMU_INDEX_EXTRA_LEN;
  out[3] = 8 - 1;  /* len(key) - 1 */
  out[4] = 66 - 1; /* len(value) - 1 */
  memcpy(out + 5, IDX_KEY, 8);
  out[13] = '0';
  out[14] = '1';
  for (i = 0; i < IMMU_HASH_SIZE; i++) {
    out[15 + 2 * i] = (uint8_t)hx[root[i] >> 4];
    out[16 + 2 * i] = (uint8_t)hx[root[i] & 15];
  }
}

static int lhex(uint8_t c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1; /* uppercase is rejected: the form is canonical */
}

int immu_index_root_from_md(const uint8_t *md, size_t md_len, uint8_t root[IMMU_HASH_SIZE]) {
  int i, hi, lo;
  if (md_len == 0) return 0;
  if (!md || md_len != IMMU_INDEX_MD_LEN) return -1;
  if (md[0] != 0x01 || md[1] != 0x00 || md[2] != IMMU_INDEX_EXTRA_LEN) return -1;
  if (md[3] != 7 || md[4] != 65 || memcmp(md + 5, IDX_KEY, 8) != 0) return -1;
  if (md[13] != '0' || md[14] != '1') return -1; /* tag 01: sparse Merkle tree v1 */
  for (i = 0; i < IMMU_HASH_SIZE; i++) {
    hi = lhex(md[15 + 2 * i]);
    lo = lhex(md[16 + 2 * i]);
    if (hi < 0 || lo < 0) return -1;
    root[i] = (uint8_t)(hi << 4 | lo);
  }
  return 1;
}

/* ======================================================================== */
/* Verifier contract. Written from immudb's algorithms (store.VerifyDualProof,
   ahtree and htree verification, client VerifiedTxByID / VerifyRow) and the
   schema.proto field numbers; no immudb code. */

static const char *verify_err = "ok";

const char *immu_verify_last_error(void) { return verify_err; }

#define FAIL(msg)          \
  do {                     \
    verify_err = (msg);    \
    return 0;              \
  } while (0)

static uint32_t get_u32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int eq32(const uint8_t *a, const uint8_t *b) { return memcmp(a, b, IMMU_HASH_SIZE) == 0; }

/* ---- protobuf reader ---------------------------------------------------- */

typedef struct {
  const uint8_t *p;
  size_t n;
} pb_span;

typedef struct {
  const uint8_t *p, *end;
} pb_reader;

typedef struct {
  uint32_t num;
  unsigned wt;
  uint64_t v; /* wire type 0 */
  pb_span b;  /* wire type 2 */
} pb_field;

/* Minimal varint of at most 10 bytes that fits in 64 bits. */
static int pbr_varint(const uint8_t **pp, const uint8_t *end, uint64_t *out) {
  const uint8_t *p = *pp;
  uint64_t v = 0;
  unsigned shift = 0;
  for (;;) {
    uint8_t b;
    if (p == end) return 0;
    b = *p++;
    if (shift == 63 && b > 1) return 0; /* overflow or an 11th byte */
    v |= (uint64_t)(b & 0x7f) << shift;
    if (!(b & 0x80)) {
      if (b == 0 && shift > 0) return 0; /* overlong */
      break;
    }
    shift += 7;
  }
  *pp = p;
  *out = v;
  return 1;
}

static void pb_open(pb_reader *r, pb_span s) {
  r->p = s.p;
  r->end = s.p + s.n;
}

/* 1: a field; 0: end of message; -1: malformed. Only wire types 0 and 2 occur
   in the messages read here; others are rejected. */
static int pb_next(pb_reader *r, pb_field *f) {
  uint64_t key, len;
  if (r->p == r->end) return 0;
  if (!pbr_varint(&r->p, r->end, &key)) return -1;
  if ((key >> 3) == 0 || (key >> 3) > 0x1fffffff) return -1;
  f->num = (uint32_t)(key >> 3);
  f->wt = (unsigned)(key & 7);
  if (f->wt == 0) {
    if (!pbr_varint(&r->p, r->end, &f->v)) return -1;
  } else if (f->wt == 2) {
    if (!pbr_varint(&r->p, r->end, &len)) return -1;
    if (len > (uint64_t)(r->end - r->p)) return -1;
    f->b.p = r->p;
    f->b.n = (size_t)len;
    r->p += len;
  } else {
    return -1;
  }
  return 1;
}

/* Wire type and duplicate check for one field (singular: field number < 32). */
static int pb_want(const pb_field *f, unsigned wt, int singular, uint32_t *seen) {
  if (f->wt != wt) FAIL("protobuf: wrong wire type");
  if (singular) {
    if (*seen & ((uint32_t)1 << f->num)) FAIL("protobuf: duplicate singular field");
    *seen |= (uint32_t)1 << f->num;
  }
  return 1;
}

#define PB_END_CHECK(rc) \
  do {                   \
    if ((rc) < 0) FAIL("protobuf: malformed or truncated message"); \
  } while (0)

static int pb_u32(uint64_t v, uint32_t *out) {
  if (v > 0xffffffffu) FAIL("protobuf: uint32 out of range");
  *out = (uint32_t)v;
  return 1;
}

/* int32 that must not be negative (counts, positions, versions). */
static int pb_nonneg_i32(uint64_t v, uint32_t *out) {
  if (v > 0x7fffffffu) FAIL("protobuf: negative or out-of-range int32");
  *out = (uint32_t)v;
  return 1;
}

static int64_t pb_i64(uint64_t v) {
  if (v <= (uint64_t)INT64_MAX) return (int64_t)v;
  return -(int64_t)(~v) - 1;
}

static int pb_bool(uint64_t v, int *out) {
  if (v > 1) FAIL("protobuf: bool out of range");
  *out = (int)v;
  return 1;
}

static int utf8_ok(const uint8_t *p, size_t n) {
  size_t i = 0;
  while (i < n) {
    uint8_t c = p[i];
    uint32_t cp;
    size_t k, len;
    if (c < 0x80) { i++; continue; }
    if (c >= 0xc2 && c <= 0xdf) { len = 2; cp = c & 0x1f; }
    else if (c >= 0xe0 && c <= 0xef) { len = 3; cp = c & 0x0f; }
    else if (c >= 0xf0 && c <= 0xf4) { len = 4; cp = c & 0x07; }
    else return 0;
    if (n - i < len) return 0;
    for (k = 1; k < len; k++) {
      if ((p[i + k] & 0xc0) != 0x80) return 0;
      cp = (cp << 6) | (p[i + k] & 0x3f);
    }
    if ((len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10ffff)) ||
        (cp >= 0xd800 && cp <= 0xdfff))
      return 0;
    i += len;
  }
  return 1;
}

/* A repeated length-delimited field, read again from its message on use. */
typedef struct {
  pb_span msg;
  uint32_t num;
  size_t count;
} pb_list;

typedef struct {
  pb_reader r;
  uint32_t num;
} pb_iter;

static void list_init(pb_list *l, pb_span msg, uint32_t num) {
  l->msg = msg;
  l->num = num;
  l->count = 0;
}

static void iter_init(pb_iter *it, const pb_list *l) {
  pb_open(&it->r, l->msg);
  it->num = l->num;
}

/* Next element; the message was validated when the list was built. */
static int iter_next(pb_iter *it, pb_span *out) {
  pb_field f;
  while (pb_next(&it->r, &f) == 1)
    if (f.num == it->num && f.wt == 2) {
      *out = f.b;
      return 1;
    }
  return 0;
}

/* One element of a repeated digest field. */
static int add_digest(pb_list *l, const pb_field *f) {
  if (f->wt != 2) FAIL("protobuf: wrong wire type");
  if (f->b.n != IMMU_HASH_SIZE) FAIL("protobuf: digest is not 32 bytes");
  l->count++;
  return 1;
}

/* ---- decoded messages --------------------------------------------------- */

#define TXMD_MAX (1 + 8 + 1 + 2 + 256)               /* truncatedTxID + extra */
#define TXHDR_MAX (8 + 32 + 8 + 2 + 2 + TXMD_MAX + 4 + 32 + 8 + 32)
#define KVMD_MAX (1 + 1 + 8 + 1)                      /* deleted, expiresAt, nonIndexable */

typedef struct {
  int present;
  immu_tx_header h; /* h.md points into md: never copy this struct */
  uint8_t md[TXMD_MAX];
  int has_root;     /* md carries an index root (immu.idx) */
  uint8_t root[IMMU_HASH_SIZE];
  uint8_t alh[IMMU_HASH_SIZE];
  uint8_t bytes[TXHDR_MAX]; /* TxHeader.Bytes() */
  size_t bytes_len;
} vhdr;

typedef struct {
  pb_span key;
  const uint8_t *hvalue;
  uint32_t vlen;
  uint8_t md[KVMD_MAX];
  size_t md_len;
  pb_span value;
} ventry;

typedef struct {
  int present;
  uint32_t leaf, width;
  pb_list terms;
} vincl;

typedef struct {
  int present;
  vhdr src, tgt;
  pb_list incl, cons, last;
  uint8_t bl_alh[IMMU_HASH_SIZE]; /* zero when absent */
  int has_lp;
  uint64_t lp_src, lp_tgt;
  pb_list lp_terms;
  int has_lap;
  pb_list lap_terms, lap_incl; /* lap_incl: InclusionProof messages */
} vdual;

typedef struct {
  int has_tx;
  vhdr txh;
  pb_list entries;
  vdual dp;
  int has_sig;
  pb_span sig_pub, sig_der;
} vvtx;

typedef struct {
  int has_entry, has_vtx;
  uint64_t tx;
  pb_span key, value;
  int deleted;
  vvtx vtx;
  vincl incl;
  uint32_t db_id, table_id, max_col_id;
  pb_span self;
} vsql;

static int decode_txmd(pb_span s, vhdr *o) {
  pb_reader r;
  pb_field f;
  int rc;
  uint32_t seen = 0;
  uint64_t trunc = 0;
  pb_span extra = {NULL, 0};
  size_t n = 0;
  pb_open(&r, s);
  while ((rc = pb_next(&r, &f)) == 1) {
    switch (f.num) {
    case 1: if (!pb_want(&f, 0, 1, &seen)) return 0; trunc = f.v; break;
    case 2: if (!pb_want(&f, 2, 1, &seen)) return 0; extra = f.b; break;
    default: FAIL("protobuf: unknown field in TxMetadata");
    }
  }
  PB_END_CHECK(rc);
  if (extra.n > 256) FAIL("TxMetadata: extra longer than 256 bytes");
  /* Only the index root may appear (decisions phase3-4 §5): no truncation
     attribute, and an extra that is exactly one immu.idx entry. */
  if (trunc > 0) FAIL("TxMetadata: truncatedTxID is not supported");
  if (extra.n > 0) {
    o->md[n++] = 0x01;
    put_u16(o->md + n, (uint16_t)extra.n);
    n += 2;
    memcpy(o->md + n, extra.p, extra.n);
    n += extra.n;
  }
  o->h.md_len = n;
  if (n) {
    int r = immu_index_root_from_md(o->md, n, o->root);
    if (r != 1) FAIL("TxMetadata: extra is not exactly one immu.idx entry with a tagged lowercase-hex root");
    o->has_root = 1;
  }
  return 1;
}

static int decode_header(pb_span s, vhdr *o) {
  pb_reader r;
  pb_field f;
  int rc;
  uint32_t seen = 0, u;
  memset(o, 0, sizeof *o);
  o->present = 1;
  pb_open(&r, s);
  while ((rc = pb_next(&r, &f)) == 1) {
    switch (f.num) {
    case 1: if (!pb_want(&f, 0, 1, &seen)) return 0; o->h.id = f.v; break;
    case 2:
      if (!pb_want(&f, 2, 1, &seen)) return 0;
      if (f.b.n != IMMU_HASH_SIZE) FAIL("TxHeader: prevAlh is not 32 bytes");
      memcpy(o->h.prev_alh, f.b.p, IMMU_HASH_SIZE);
      break;
    case 3: if (!pb_want(&f, 0, 1, &seen)) return 0; o->h.ts = pb_i64(f.v); break;
    case 4:
      if (!pb_want(&f, 0, 1, &seen) || !pb_nonneg_i32(f.v, &u)) return 0;
      o->h.nentries = u;
      break;
    case 5:
      if (!pb_want(&f, 2, 1, &seen)) return 0;
      if (f.b.n != IMMU_HASH_SIZE) FAIL("TxHeader: eH is not 32 bytes");
      memcpy(o->h.eh, f.b.p, IMMU_HASH_SIZE);
      break;
    case 6: if (!pb_want(&f, 0, 1, &seen)) return 0; o->h.bl_tx_id = f.v; break;
    case 7:
      if (!pb_want(&f, 2, 1, &seen)) return 0;
      if (f.b.n != IMMU_HASH_SIZE) FAIL("TxHeader: blRoot is not 32 bytes");
      memcpy(o->h.bl_root, f.b.p, IMMU_HASH_SIZE);
      break;
    case 8:
      if (!pb_want(&f, 0, 1, &seen) || !pb_nonneg_i32(f.v, &u)) return 0;
      if (u != 1) FAIL("TxHeader: unsupported header version (only 1)");
      o->h.version = 1;
      break;
    case 9:
      if (!pb_want(&f, 2, 1, &seen) || !decode_txmd(f.b, o)) return 0;
      break;
    default: FAIL("protobuf: unknown field in TxHeader");
    }
  }
  PB_END_CHECK(rc);
  if (!(seen & (1u << 2)) || !(seen & (1u << 5)) || !(seen & (1u << 7)))
    FAIL("TxHeader: prevAlh, eH or blRoot missing");
  if (o->h.version != 1) FAIL("TxHeader: unsupported header version (only 1)");
  o->h.md = o->h.md_len ? o->md : NULL;
  o->bytes_len = immu_tx_header_bytes(&o->h, o->bytes, sizeof o->bytes);
  if (!o->bytes_len || o->bytes_len > sizeof o->bytes || !immu_tx_alh(&o->h, o->alh))
    FAIL("TxHeader: unsupported header");
  return 1;
}

static int decode_kvmd(pb_span s, uint8_t md[KVMD_MAX], size_t *md_len, int *deleted, int *other) {
  pb_reader r, er;
  pb_field f, ef;
  int rc, del = 0, nonidx = 0, has_exp = 0;
  uint32_t seen = 0, eseen = 0;
  int64_t exp = 0;
  size_t n = 0;
  pb_open(&r, s);
  while ((rc = pb_next(&r, &f)) == 1) {
    switch (f.num) {
    case 1: if (!pb_want(&f, 0, 1, &seen) || !pb_bool(f.v, &del)) return 0; break;
    case 2:
      if (!pb_want(&f, 2, 1, &seen)) return 0;
      has_exp = 1;
      pb_open(&er, f.b);
      while ((rc = pb_next(&er, &ef)) == 1) {
        if (ef.num != 1) FAIL("protobuf: unknown field in Expiration");
        if (!pb_want(&ef, 0, 1, &eseen)) return 0;
        exp = pb_i64(ef.v);
      }
      PB_END_CHECK(rc);
      break;
    case 3: if (!pb_want(&f, 0, 1, &seen) || !pb_bool(f.v, &nonidx)) return 0; break;
    default: FAIL("protobuf: unknown field in KVMetadata");
    }
  }
  PB_END_CHECK(rc);
  /* KVMetadata.Bytes(): attributes in code order 0 deleted, 1 expiresAt, 2 nonIndexable */
  if (del) md[n++] = 0x00;
  if (has_exp) {
    md[n++] = 0x01;
    put_u64(md + n, (uint64_t)exp);
    n += 8;
  }
  if (nonidx) md[n++] = 0x02;
  *md_len = n;
  if (deleted) *deleted = del;
  if (other) *other = has_exp || nonidx;
  return 1;
}

static int decode_entry(pb_span s, ventry *o) {
  pb_reader r;
  pb_field f;
  int rc;
  uint32_t seen = 0;
  memset(o, 0, sizeof *o);
  pb_open(&r, s);
  while ((rc = pb_next(&r, &f)) == 1) {
    switch (f.num) {
    case 1: if (!pb_want(&f, 2, 1, &seen)) return 0; o->key = f.b; break;
    case 2:
      if (!pb_want(&f, 2, 1, &seen)) return 0;
      if (f.b.n != IMMU_HASH_SIZE) FAIL("TxEntry: hValue is not 32 bytes");
      o->hvalue = f.b.p;
      break;
    case 3: if (!pb_want(&f, 0, 1, &seen) || !pb_nonneg_i32(f.v, &o->vlen)) return 0; break;
    case 4:
      if (!pb_want(&f, 2, 1, &seen) || !decode_kvmd(f.b, o->md, &o->md_len, NULL, NULL)) return 0;
      break;
    case 5: if (!pb_want(&f, 2, 1, &seen)) return 0; o->value = f.b; break;
    default: FAIL("protobuf: unknown field in TxEntry");
    }
  }
  PB_END_CHECK(rc);
  if (!o->hvalue) FAIL("TxEntry: hValue missing");
  if (o->key.n == 0 || o->key.n > 0xffff) FAIL("TxEntry: key empty or too long");
  return 1;
}

static int decode_tx(pb_span s, vvtx *o) {
  pb_reader r;
  pb_field f;
  int rc;
  uint32_t seen = 0;
  ventry e;
  o->has_tx = 1;
  list_init(&o->entries, s, 2);
  pb_open(&r, s);
  while ((rc = pb_next(&r, &f)) == 1) {
    switch (f.num) {
    case 1: if (!pb_want(&f, 2, 1, &seen) || !decode_header(f.b, &o->txh)) return 0; break;
    case 2:
      if (!pb_want(&f, 2, 0, &seen) || !decode_entry(f.b, &e)) return 0;
      o->entries.count++;
      break;
    case 3: case 4: FAIL("Tx: kvEntries/zEntries are not supported");
    default: FAIL("protobuf: unknown field in Tx");
    }
  }
  PB_END_CHECK(rc);
  return 1;
}

static int decode_incl(pb_span s, vincl *o) {
  pb_reader r;
  pb_field f;
  int rc;
  uint32_t seen = 0;
  memset(o, 0, sizeof *o);
  o->present = 1;
  list_init(&o->terms, s, 3);
  pb_open(&r, s);
  while ((rc = pb_next(&r, &f)) == 1) {
    switch (f.num) {
    case 1: if (!pb_want(&f, 0, 1, &seen) || !pb_nonneg_i32(f.v, &o->leaf)) return 0; break;
    case 2: if (!pb_want(&f, 0, 1, &seen) || !pb_nonneg_i32(f.v, &o->width)) return 0; break;
    case 3: if (!add_digest(&o->terms, &f)) return 0; break;
    default: FAIL("protobuf: unknown field in InclusionProof");
    }
  }
  PB_END_CHECK(rc);
  return 1;
}

static int decode_dual(pb_span s, vdual *o) {
  pb_reader r, sr;
  pb_field f, sf;
  int rc;
  uint32_t seen = 0, sseen;
  vincl tmp;
  memset(o, 0, sizeof *o);
  o->present = 1;
  list_init(&o->incl, s, 3);
  list_init(&o->cons, s, 4);
  list_init(&o->last, s, 6);
  pb_open(&r, s);
  while ((rc = pb_next(&r, &f)) == 1) {
    switch (f.num) {
    case 1: if (!pb_want(&f, 2, 1, &seen) || !decode_header(f.b, &o->src)) return 0; break;
    case 2: if (!pb_want(&f, 2, 1, &seen) || !decode_header(f.b, &o->tgt)) return 0; break;
    case 3: if (!add_digest(&o->incl, &f)) return 0; break;
    case 4: if (!add_digest(&o->cons, &f)) return 0; break;
    case 5:
      if (!pb_want(&f, 2, 1, &seen)) return 0;
      if (f.b.n != IMMU_HASH_SIZE) FAIL("DualProof: targetBlTxAlh is not 32 bytes");
      memcpy(o->bl_alh, f.b.p, IMMU_HASH_SIZE);
      break;
    case 6: if (!add_digest(&o->last, &f)) return 0; break;
    case 7:
      if (!pb_want(&f, 2, 1, &seen)) return 0;
      o->has_lp = 1;
      list_init(&o->lp_terms, f.b, 3);
      sseen = 0;
      pb_open(&sr, f.b);
      while ((rc = pb_next(&sr, &sf)) == 1) {
        switch (sf.num) {
        case 1: if (!pb_want(&sf, 0, 1, &sseen)) return 0; o->lp_src = sf.v; break;
        case 2: if (!pb_want(&sf, 0, 1, &sseen)) return 0; o->lp_tgt = sf.v; break;
        case 3: if (!add_digest(&o->lp_terms, &sf)) return 0; break;
        default: FAIL("protobuf: unknown field in LinearProof");
        }
      }
      PB_END_CHECK(rc);
      break;
    case 8:
      if (!pb_want(&f, 2, 1, &seen)) return 0;
      o->has_lap = 1;
      list_init(&o->lap_terms, f.b, 1);
      list_init(&o->lap_incl, f.b, 2);
      pb_open(&sr, f.b);
      while ((rc = pb_next(&sr, &sf)) == 1) {
        switch (sf.num) {
        case 1: if (!add_digest(&o->lap_terms, &sf)) return 0; break;
        case 2:
          if (sf.wt != 2) FAIL("protobuf: wrong wire type");
          if (!decode_incl(sf.b, &tmp)) return 0;
          o->lap_incl.count++;
          break;
        default: FAIL("protobuf: unknown field in LinearAdvanceProof");
        }
      }
      PB_END_CHECK(rc);
      break;
    default: FAIL("protobuf: unknown field in DualProof");
    }
  }
  PB_END_CHECK(rc);
  return 1;
}

static int decode_vtx(pb_span s, vvtx *o) {
  pb_reader r, sr;
  pb_field f, sf;
  int rc;
  uint32_t seen = 0, sseen = 0;
  memset(o, 0, sizeof *o);
  pb_open(&r, s);
  while ((rc = pb_next(&r, &f)) == 1) {
    switch (f.num) {
    case 1: if (!pb_want(&f, 2, 1, &seen) || !decode_tx(f.b, o)) return 0; break;
    case 2: if (!pb_want(&f, 2, 1, &seen) || !decode_dual(f.b, &o->dp)) return 0; break;
    case 3:
      if (!pb_want(&f, 2, 1, &seen)) return 0;
      o->has_sig = 1;
      pb_open(&sr, f.b);
      while ((rc = pb_next(&sr, &sf)) == 1) {
        switch (sf.num) {
        case 1: if (!pb_want(&sf, 2, 1, &sseen)) return 0; o->sig_pub = sf.b; break;
        case 2: if (!pb_want(&sf, 2, 1, &sseen)) return 0; o->sig_der = sf.b; break;
        default: FAIL("protobuf: unknown field in Signature");
        }
      }
      PB_END_CHECK(rc);
      break;
    default: FAIL("protobuf: unknown field in VerifiableTx");
    }
  }
  PB_END_CHECK(rc);
  return 1;
}

/* map<K, V> entry: key = 1, value = 2. kt/vt: 'u' uint32, 'i' int32,
   's' string. Returns the key in *ku or *ks. */
static int decode_map_entry(pb_span s, char kt, char vt, uint32_t *ku, pb_span *ks) {
  pb_reader r;
  pb_field f;
  int rc;
  uint32_t seen = 0, u;
  *ku = 0;
  ks->p = NULL;
  ks->n = 0;
  pb_open(&r, s);
  while ((rc = pb_next(&r, &f)) == 1) {
    char t;
    if (f.num != 1 && f.num != 2) FAIL("protobuf: unknown field in map entry");
    t = f.num == 1 ? kt : vt;
    if (t == 's') {
      if (!pb_want(&f, 2, 1, &seen)) return 0;
      if (!utf8_ok(f.b.p, f.b.n)) FAIL("protobuf: invalid UTF-8 in string");
      if (f.num == 1) *ks = f.b;
    } else {
      if (!pb_want(&f, 0, 1, &seen)) return 0;
      if (t == 'u') {
        if (!pb_u32(f.v, &u)) return 0;
      } else if (f.v > 0x7fffffffu && f.v < 0xffffffff80000000u) {
        FAIL("protobuf: int32 out of range");
      }
      if (f.num == 1) *ku = (uint32_t)f.v;
    }
  }
  PB_END_CHECK(rc);
  return 1;
}

/* Checks every entry of map field num and that no key repeats. */
static int check_map(pb_span msg, uint32_t num, char kt, char vt) {
  pb_reader r, r2;
  pb_field f, f2;
  int rc;
  size_t i = 0, j;
  pb_open(&r, msg);
  while ((rc = pb_next(&r, &f)) == 1) {
    uint32_t ku, ku2;
    pb_span ks, ks2;
    if (f.num != num) continue;
    if (f.wt != 2) FAIL("protobuf: wrong wire type");
    if (!decode_map_entry(f.b, kt, vt, &ku, &ks)) return 0;
    if (i >= 4096) FAIL("protobuf: map has too many entries"); /* the duplicate check below is quadratic */
    pb_open(&r2, msg);
    for (j = 0; j < i && pb_next(&r2, &f2) == 1;) {
      if (f2.num != num) continue;
      j++;
      decode_map_entry(f2.b, kt, vt, &ku2, &ks2);
      if (kt == 's' ? (ks.n == ks2.n && (ks.n == 0 || memcmp(ks.p, ks2.p, ks.n) == 0)) : ku == ku2)
        FAIL("protobuf: duplicate map key");
    }
    i++;
  }
  PB_END_CHECK(rc);
  return 1;
}

/* PKIDs (field 16, repeated uint32): packed or not, possibly in several
   pieces. Calls back for each id in order; cb NULL only validates. */
typedef struct {
  pb_reader top, packed;
  int in_packed;
} pkid_iter;

static int pkid_next(pkid_iter *it, uint32_t *id) {
  pb_field f;
  uint64_t v;
  for (;;) {
    if (it->in_packed) {
      if (it->packed.p < it->packed.end) {
        if (!pbr_varint(&it->packed.p, it->packed.end, &v)) return -1;
        if (v > 0xffffffffu) return -1;
        *id = (uint32_t)v;
        return 1;
      }
      it->in_packed = 0;
    }
    if (pb_next(&it->top, &f) != 1) return 0;
    if (f.num != 16) continue;
    if (f.wt == 0) {
      if (f.v > 0xffffffffu) return -1;
      *id = (uint32_t)f.v;
      return 1;
    }
    pb_open(&it->packed, f.b);
    it->in_packed = 1;
  }
}

static int decode_sql(pb_span s, vsql *o) {
  pb_reader r, sr;
  pb_field f, sf;
  int rc, other = 0;
  uint32_t seen = 0, sseen = 0, id;
  uint8_t md[KVMD_MAX];
  size_t md_len;
  pkid_iter pi;
  memset(o, 0, sizeof *o);
  o->self = s;
  pb_open(&r, s);
  while ((rc = pb_next(&r, &f)) == 1) {
    switch (f.num) {
    case 1:
      if (!pb_want(&f, 2, 1, &seen)) return 0;
      o->has_entry = 1;
      pb_open(&sr, f.b);
      while ((rc = pb_next(&sr, &sf)) == 1) {
        switch (sf.num) {
        case 1: if (!pb_want(&sf, 0, 1, &sseen)) return 0; o->tx = sf.v; break;
        case 2: if (!pb_want(&sf, 2, 1, &sseen)) return 0; o->key = sf.b; break;
        case 3: if (!pb_want(&sf, 2, 1, &sseen)) return 0; o->value = sf.b; break;
        case 4:
          if (!pb_want(&sf, 2, 1, &sseen) || !decode_kvmd(sf.b, md, &md_len, &o->deleted, &other)) return 0;
          if (other) FAIL("SQLEntry: expiration and nonIndexable metadata are not supported");
          break;
        default: FAIL("protobuf: unknown field in SQLEntry");
        }
      }
      PB_END_CHECK(rc);
      break;
    case 2:
      if (!pb_want(&f, 2, 1, &seen) || !decode_vtx(f.b, &o->vtx)) return 0;
      o->has_vtx = 1;
      break;
    case 3: if (!pb_want(&f, 2, 1, &seen) || !decode_incl(f.b, &o->incl)) return 0; break;
    case 4: if (!pb_want(&f, 0, 1, &seen) || !pb_u32(f.v, &o->db_id)) return 0; break;
    case 5: if (!pb_want(&f, 0, 1, &seen) || !pb_u32(f.v, &o->table_id)) return 0; break;
    case 8: case 9: case 10: case 11:
      if (f.wt != 2) FAIL("protobuf: wrong wire type");
      break; /* checked below */
    case 12: if (!pb_want(&f, 0, 1, &seen) || !pb_u32(f.v, &o->max_col_id)) return 0; break;
    case 16:
      if (f.wt != 0 && f.wt != 2) FAIL("protobuf: wrong wire type");
      break; /* checked below */
    default: FAIL("protobuf: unknown field in VerifiableSQLEntry");
    }
  }
  PB_END_CHECK(rc);
  if (!check_map(s, 8, 'u', 's') || !check_map(s, 9, 's', 'u') || !check_map(s, 10, 'u', 's') ||
      !check_map(s, 11, 'u', 'i'))
    return 0;
  memset(&pi, 0, sizeof pi);
  pb_open(&pi.top, s);
  while ((rc = pkid_next(&pi, &id)) == 1) {}
  if (rc < 0) FAIL("protobuf: malformed PKIDs");
  return 1;
}

/* ---- proofs ------------------------------------------------------------- */

/* Number of terms in an RFC 6962 audit path for leaf index fn (0-based) of a
   tree whose last leaf index is sn. immudb's proofs have exactly this many
   (its evaluation order differs but consumes the same terms). */
static size_t rfc_path_len(uint64_t fn, uint64_t sn) {
  size_t k = 0;
  while (sn) {
    if ((fn & 1) || fn == sn)
      while (!(fn & 1) && fn) {
        fn >>= 1;
        sn >>= 1;
      }
    k++;
    fn >>= 1;
    sn >>= 1;
  }
  return k;
}

/* ahtree.VerifyInclusion: leaf i (1-based) in the tree of size j. */
static int ah_inclusion(const pb_list *terms, uint64_t i, uint64_t j, const uint8_t leaf[IMMU_HASH_SIZE],
                        const uint8_t root[IMMU_HASH_SIZE]) {
  uint64_t i1, j1;
  uint8_t calc[IMMU_HASH_SIZE];
  pb_iter it;
  pb_span t = {0, 0}; /* set before use; initialised so GCC 13 with glibc fortify can see it */
  if (i == 0 || i > j) return 0;
  if (terms->count != rfc_path_len(i - 1, j - 1)) return 0;
  i1 = i - 1;
  j1 = j - 1;
  memcpy(calc, leaf, IMMU_HASH_SIZE);
  iter_init(&it, terms);
  while (iter_next(&it, &t)) {
    if (i1 % 2 == 0 && i1 != j1)
      node_hash(calc, t.p, calc);
    else
      node_hash(t.p, calc, calc);
    i1 >>= 1;
    j1 >>= 1;
  }
  return eq32(calc, root);
}

/* ahtree.VerifyConsistency between tree sizes i and j. For i < j immudb's
   proof is RFC 6962's with its first term always present; checked with the
   RFC algorithm, including its length checks. For i == j only the roots
   matter; accepted are an empty proof and immudb's own form, the root's two
   children [right, left] (ahtree.consistencyProof). */
static int ah_consistency(const pb_list *terms, uint64_t i, uint64_t j, const uint8_t iroot[IMMU_HASH_SIZE],
                          const uint8_t jroot[IMMU_HASH_SIZE]) {
  uint64_t fn, sn;
  uint8_t ci[IMMU_HASH_SIZE], cj[IMMU_HASH_SIZE];
  pb_iter it;
  pb_span t = {0, 0}; /* set before use; initialised so GCC 13 with glibc fortify can see it */
  if (i == 0 || i > j) return 0;
  if (i == j) {
    if (!eq32(iroot, jroot)) return 0;
    if (terms->count == 0) return 1;
    if (terms->count != 2 || j < 2) return 0;
    iter_init(&it, terms);
    if (!iter_next(&it, &t)) return 0; /* the count was checked; fail closed anyway */
    memcpy(ci, t.p, IMMU_HASH_SIZE);
    if (!iter_next(&it, &t)) return 0; /* the count was checked; fail closed anyway */
    node_hash(t.p, ci, ci);
    return eq32(ci, iroot);
  }
  if (terms->count == 0) return 0;
  fn = i - 1;
  sn = j - 1;
  while (fn & 1) {
    fn >>= 1;
    sn >>= 1;
  }
  iter_init(&it, terms);
  if (!iter_next(&it, &t)) return 0; /* the count was checked; fail closed anyway */
  memcpy(ci, t.p, IMMU_HASH_SIZE);
  memcpy(cj, t.p, IMMU_HASH_SIZE);
  while (iter_next(&it, &t)) {
    if (sn == 0) return 0; /* too many terms */
    if ((fn & 1) || fn == sn) {
      node_hash(t.p, ci, ci);
      node_hash(t.p, cj, cj);
      while (!(fn & 1) && fn) {
        fn >>= 1;
        sn >>= 1;
      }
    } else {
      node_hash(cj, t.p, cj);
    }
    fn >>= 1;
    sn >>= 1;
  }
  return sn == 0 && eq32(ci, iroot) && eq32(cj, jroot);
}

/* ahtree.VerifyLastInclusion: the last leaf of the tree of size i. */
static int ah_last_inclusion(const pb_list *terms, uint64_t i, const uint8_t leaf[IMMU_HASH_SIZE],
                             const uint8_t root[IMMU_HASH_SIZE]) {
  uint8_t calc[IMMU_HASH_SIZE];
  pb_iter it;
  pb_span t = {0, 0}; /* set before use; initialised so GCC 13 with glibc fortify can see it */
  if (i == 0 || terms->count != rfc_path_len(i - 1, i - 1)) return 0;
  memcpy(calc, leaf, IMMU_HASH_SIZE);
  iter_init(&it, terms);
  while (iter_next(&it, &t)) node_hash(t.p, calc, calc);
  return eq32(calc, root);
}

/* htree.VerifyInclusion (Eh tree): entry digest at leaf of width leaves. */
static int eh_inclusion(const vincl *p, const uint8_t digest[IMMU_HASH_SIZE], const uint8_t root[IMMU_HASH_SIZE]) {
  uint64_t i, r;
  uint8_t calc[IMMU_HASH_SIZE];
  pb_iter it;
  pb_span t = {0, 0}; /* set before use; initialised so GCC 13 with glibc fortify can see it */
  if (p->width == 0 || p->leaf >= p->width) return 0;
  if (p->terms.count != rfc_path_len(p->leaf, p->width - 1)) return 0;
  leaf_hash(digest, calc);
  i = p->leaf;
  r = p->width - 1;
  iter_init(&it, &p->terms);
  while (iter_next(&it, &t)) {
    if (i % 2 == 0 && i != r)
      node_hash(calc, t.p, calc);
    else
      node_hash(t.p, calc, calc);
    i /= 2;
    r /= 2;
  }
  return i == r && eq32(calc, root);
}

/* sha256(txID(8) || alh || innerHash) */
static void advance_alh(uint8_t alh[IMMU_HASH_SIZE], uint64_t tx_id, const uint8_t term[IMMU_HASH_SIZE]) {
  uint8_t b[8 + 2 * IMMU_HASH_SIZE];
  put_u64(b, tx_id);
  memcpy(b + 8, alh, IMMU_HASH_SIZE);
  memcpy(b + 8 + IMMU_HASH_SIZE, term, IMMU_HASH_SIZE);
  immu_sha256(b, sizeof b, alh);
}

/* store.VerifyLinearProof */
static int linear_proof(const vdual *dp, uint64_t src, uint64_t tgt, const uint8_t src_alh[IMMU_HASH_SIZE],
                        const uint8_t tgt_alh[IMMU_HASH_SIZE]) {
  uint8_t calc[IMMU_HASH_SIZE];
  pb_iter it;
  pb_span t = {0, 0}; /* set before use; initialised so GCC 13 with glibc fortify can see it */
  uint64_t k;
  if (!dp->has_lp || dp->lp_src != src || dp->lp_tgt != tgt) return 0;
  if (src == 0 || src > tgt || dp->lp_terms.count == 0) return 0;
  if ((uint64_t)dp->lp_terms.count != tgt - src + 1) return 0;
  iter_init(&it, &dp->lp_terms);
  if (!iter_next(&it, &t)) return 0; /* the count was checked; fail closed anyway */
  if (!eq32(t.p, src_alh)) return 0;
  memcpy(calc, t.p, IMMU_HASH_SIZE);
  for (k = 1; iter_next(&it, &t); k++) advance_alh(calc, src + k, t.p);
  return eq32(calc, tgt_alh);
}

/* store.VerifyLinearAdvanceProof. Stricter than immudb in one way: a proof
   that is present but not needed is rejected. */
static int linear_advance(const vdual *dp, uint64_t start, uint64_t end, const uint8_t end_alh[IMMU_HASH_SIZE],
                          const uint8_t root[IMMU_HASH_SIZE], uint64_t tree_size) {
  uint8_t calc[IMMU_HASH_SIZE], leaf[IMMU_HASH_SIZE];
  pb_iter ti, ii;
  pb_span t = {0, 0}, ip = {0, 0}; /* as above */
  vincl incl;
  uint64_t tx;
  if (end < start) return 0;
  if (end <= start + 1) return !dp->has_lap;
  if (!dp->has_lap || (uint64_t)dp->lap_terms.count != end - start ||
      (uint64_t)dp->lap_incl.count != end - start - 1)
    return 0;
  iter_init(&ti, &dp->lap_terms);
  iter_init(&ii, &dp->lap_incl);
  if (!iter_next(&ti, &t)) return 0; /* the count was checked; fail closed anyway */
  memcpy(calc, t.p, IMMU_HASH_SIZE);
  for (tx = start + 1; tx < end; tx++) {
    if (!iter_next(&ii, &ip) || !decode_incl(ip, &incl)) return 0;
    leaf_hash(calc, leaf);
    if (!ah_inclusion(&incl.terms, tx, tree_size, leaf, root)) return 0;
    if (!iter_next(&ti, &t)) return 0;
    advance_alh(calc, tx + 1, t.p);
  }
  return eq32(calc, end_alh);
}

/* store.VerifyDualProof, plus: proof lists immudb would ignore must be empty. */
static int verify_dual(const vdual *dp, uint64_t sid, uint64_t tid, const uint8_t salh[IMMU_HASH_SIZE],
                       const uint8_t talh[IMMU_HASH_SIZE]) {
  const immu_tx_header *s = &dp->src.h, *t = &dp->tgt.h;
  uint8_t leaf[IMMU_HASH_SIZE];
  if (!dp->present || !dp->src.present || !dp->tgt.present) FAIL("dual proof: missing or without headers");
  if (s->id != sid || t->id != tid) FAIL("dual proof: header ids are not the trusted and target ids");
  if (s->id == 0 || s->id > t->id) FAIL("dual proof: source after target");
  if (!eq32(dp->src.alh, salh)) FAIL("dual proof: source header does not match the source state");
  if (!eq32(dp->tgt.alh, talh)) FAIL("dual proof: target header does not match the target state");
  if (sid < t->bl_tx_id) {
    leaf_hash(salh, leaf);
    if (!ah_inclusion(&dp->incl, sid, t->bl_tx_id, leaf, t->bl_root)) FAIL("dual proof: inclusion proof fails");
  } else if (dp->incl.count) {
    FAIL("dual proof: unexpected inclusion proof");
  }
  if (s->bl_tx_id > 0) {
    if (!ah_consistency(&dp->cons, s->bl_tx_id, t->bl_tx_id, s->bl_root, t->bl_root))
      FAIL("dual proof: consistency proof fails");
  } else if (dp->cons.count) {
    FAIL("dual proof: unexpected consistency proof");
  }
  if (t->bl_tx_id > 0) {
    leaf_hash(dp->bl_alh, leaf);
    if (!ah_last_inclusion(&dp->last, t->bl_tx_id, leaf, t->bl_root))
      FAIL("dual proof: last inclusion proof fails");
  } else if (dp->last.count) {
    FAIL("dual proof: unexpected last inclusion proof");
  }
  if (sid < t->bl_tx_id) {
    if (!linear_proof(dp, t->bl_tx_id, tid, dp->bl_alh, talh)) FAIL("dual proof: linear proof fails");
    if (!linear_advance(dp, s->bl_tx_id, sid, salh, t->bl_root, t->bl_tx_id))
      FAIL("dual proof: linear advance proof fails");
  } else {
    if (!linear_proof(dp, sid, tid, salh, talh)) FAIL("dual proof: linear proof fails");
    if (!linear_advance(dp, s->bl_tx_id, t->bl_tx_id, dp->bl_alh, t->bl_root, t->bl_tx_id))
      FAIL("dual proof: linear advance proof fails");
  }
  return 1;
}

/* ---- contract ----------------------------------------------------------- */

static int check_expect_keys(const immu_expect *e) {
  if (!e || !e->db_name) FAIL("expect: db_name missing");
  if (e->public_key) {
    if (e->public_key_len != IMMU_P256_PUBKEY_SIZE || e->public_key[0] != 0x04)
      FAIL("expect: public key is not a 65-byte uncompressed P-256 point");
  } else if (e->public_key_len) {
    FAIL("expect: public_key_len without public_key");
  }
  return 1;
}

static int check_sig(const vvtx *v, const immu_expect *e, uint64_t id, const uint8_t alh[IMMU_HASH_SIZE]) {
  uint8_t d[IMMU_HASH_SIZE];
  if (!e->public_key) {
    if (v->has_sig) FAIL("signature present but no public key given (unsigned deployment)");
    return 1;
  }
  if (!v->has_sig) FAIL("signature missing");
  if (v->sig_pub.n != IMMU_P256_PUBKEY_SIZE || memcmp(v->sig_pub.p, e->public_key, IMMU_P256_PUBKEY_SIZE) != 0)
    FAIL("signature.publicKey is not the expected key");
  immu_state_digest(e->db_name, strlen(e->db_name), id, alh, d);
  if (!immu_ecdsa_verify_cached(e->cache, e->public_key, d, v->sig_der.p, v->sig_der.n)) FAIL("signature does not verify");
  return 1;
}

/* Steps 2 and 3. Chooses source and target as the client does; returns the
   target state and the dual proof's header for transaction tx_id. */
static int link_states(const vvtx *v, const immu_expect *e, uint64_t tx_id, const immu_state *trusted,
                       uint64_t *tid, uint8_t talh[IMMU_HASH_SIZE], const vhdr **txhdr) {
  const vdual *dp = &v->dp;
  uint64_t sid;
  uint8_t salh[IMMU_HASH_SIZE];
  if (!v->has_tx || !v->txh.present) FAIL("verifiableTx.tx.header missing");
  if (!dp->present || !dp->tgt.present) FAIL("dual proof or its target header missing");
  if (tx_id == 0) FAIL("transaction id 0");
  if (trusted->tx_id <= tx_id) {
    sid = trusted->tx_id;
    memcpy(salh, trusted->alh, IMMU_HASH_SIZE);
    *tid = tx_id;
    memcpy(talh, dp->tgt.alh, IMMU_HASH_SIZE);
    *txhdr = &dp->tgt;
  } else {
    if (!dp->src.present) FAIL("dual proof source header missing");
    sid = tx_id;
    memcpy(salh, dp->src.alh, IMMU_HASH_SIZE);
    *tid = trusted->tx_id;
    memcpy(talh, trusted->alh, IMMU_HASH_SIZE);
    *txhdr = &dp->src;
  }
  if (!check_sig(v, e, *tid, talh)) return 0;
  if (trusted->tx_id > 0 && !verify_dual(dp, sid, *tid, salh, talh)) return 0;
  return 1;
}

/* Step 5, transaction part: the dual proof's header is tx.header, and the
   entries rebuild Eh. If want_leaf is not NULL, the entry at *want_leaf must
   have that key, value hash and metadata. */
/* Entry digests in chunks of 64: digests and leaf hashes two at a time, and
   a full chunk enters the tree as one complete subtree. */
#define TXB_CHUNK 64

typedef struct {
  immu_tree_acc acc;
  uint8_t dig[TXB_CHUNK][IMMU_HASH_SIZE];
  size_t n;
  uint8_t msg[128]; /* one entry message waiting for a partner */
  size_t msg_len, msg_slot;
  int pending;
} txb_state;

static void txb_flush(txb_state *b) {
  size_t w;
  if (b->pending) {
    sha256_small(b->msg, b->msg_len, b->dig[b->msg_slot]);
    b->pending = 0;
  }
  leaf_hashes((const uint8_t(*)[IMMU_HASH_SIZE])b->dig, b->n, b->dig);
  if (b->n == TXB_CHUNK && b->acc.size % TXB_CHUNK == 0) {
    for (w = TXB_CHUNK; w > 1; w /= 2) node_level(b->dig, w);
    tree_acc_push(&b->acc, 6, b->dig[0]); /* 2^6 = TXB_CHUNK leaves */
  } else {
    for (w = 0; w < b->n; w++) tree_acc_push(&b->acc, 0, b->dig[w]);
  }
  b->n = 0;
}

/* Adds one entry; 0 if its key or metadata is too long. */
static int txb_add(txb_state *b, const ventry *e) {
  uint8_t m[128];
  size_t len;
  if (e->md_len > 0xffff || e->key.n > 0xffff) return 0;
  len = entry_msg(m, e->md_len ? e->md : NULL, e->md_len, e->key.p, e->key.n, e->hvalue);
  if (!len) {
    immu_entry_digest(e->md_len ? e->md : NULL, e->md_len, e->key.p, e->key.n, e->hvalue, b->dig[b->n]);
  } else if (!b->pending) {
    memcpy(b->msg, m, len);
    b->msg_len = len;
    b->msg_slot = b->n;
    b->pending = 1;
  } else {
    int na = sha256_pad_small(b->msg, b->msg_len), nb = sha256_pad_small(m, len);
    sha256_padded2(b->msg, na, m, nb, b->dig[b->msg_slot], b->dig[b->n]);
    b->pending = 0;
  }
  if (++b->n == TXB_CHUNK) txb_flush(b);
  return 1;
}

static int tx_body(const vvtx *v, const vhdr *dph, uint64_t tx_id, const uint32_t *want_leaf,
                   const uint8_t *key, size_t key_len, const uint8_t hvalue[IMMU_HASH_SIZE], const uint8_t *md,
                   size_t md_len) {
  txb_state b;
  pb_iter it;
  pb_span s;
  ventry e;
  uint8_t d[IMMU_HASH_SIZE], h[IMMU_HASH_SIZE];
  uint32_t i;
  int found = 0;
  if (dph->h.id != tx_id || v->txh.h.id != tx_id) FAIL("transaction id differs from the expected one");
  if (dph->bytes_len != v->txh.bytes_len || memcmp(dph->bytes, v->txh.bytes, dph->bytes_len) != 0)
    FAIL("tx.header differs from the header the dual proof covers");
  if (v->entries.count == 0 || v->entries.count != v->txh.h.nentries)
    FAIL("tx: entry count differs from header nentries");
  immu_tree_acc_init(&b.acc);
  b.n = 0;
  b.pending = 0;
  iter_init(&it, &v->entries);
  for (i = 0; iter_next(&it, &s); i++) {
    if (!decode_entry(s, &e)) return 0;
    if (e.value.n > 0) {
      if (e.vlen != e.value.n) FAIL("tx entry: vLen differs from value length");
      immu_sha256(e.value.p, e.value.n, h);
      if (!eq32(h, e.hvalue)) FAIL("tx entry: sha256(value) differs from hValue");
    } else if (e.vlen == 0) {
      immu_sha256("", 0, h);
      if (!eq32(h, e.hvalue)) FAIL("tx entry: empty value with wrong hValue");
    }
    if (!txb_add(&b, &e)) FAIL("tx entry: key or metadata too long");
    if (want_leaf && i == *want_leaf) {
      if (e.key.n != key_len || memcmp(e.key.p, key, key_len) != 0 || !eq32(e.hvalue, hvalue) ||
          e.md_len != md_len || (md_len && memcmp(e.md, md, md_len) != 0))
        FAIL("tx entry at the proof's leaf is not the expected entry");
      found = 1;
    }
  }
  if (b.n) txb_flush(&b);
  immu_tree_acc_root(&b.acc, d);
  if (!eq32(d, v->txh.h.eh)) FAIL("tx entries do not rebuild the header's eH");
  if (want_leaf && !found) FAIL("inclusion proof leaf outside the transaction");
  return 1;
}

int immu_verify_tx(const uint8_t *pb, size_t n, const immu_expect *expect, uint64_t tx_id,
                   const immu_state *trusted, immu_state *next) {
  vvtx v;
  pb_span s;
  const vhdr *txh;
  uint64_t tid;
  uint8_t talh[IMMU_HASH_SIZE];
  if (!pb || !trusted || !next) FAIL("invalid arguments");
  if (!check_expect_keys(expect)) return 0;
  s.p = pb;
  s.n = n;
  if (!decode_vtx(s, &v)) return 0;                                         /* 1 */
  if (!link_states(&v, expect, tx_id, trusted, &tid, talh, &txh)) return 0; /* 2, 3 */
  if (!tx_body(&v, txh, tx_id, NULL, NULL, 0, NULL, NULL, 0)) return 0;     /* 5 */
  next->tx_id = tid;                                                        /* 7 */
  memcpy(next->alh, talh, IMMU_HASH_SIZE);
  verify_err = "ok";
  return 1;
}

#define IMMU_MAX_KEY_LEN 1024 /* immudb's default key limit */

static int value_ok(const immu_value *v) {
  if (v->type == IMMU_V_VARCHAR || v->type == IMMU_V_BLOB) return v->p || v->n == 0;
  return v->type == IMMU_V_INTEGER || v->type == IMMU_V_FLOAT || v->type == IMMU_V_NULL;
}

static int same_ivalue(const immu_value *a, const immu_value *b) {
  uint64_t x, y;
  if (a->type != b->type) return 0;
  switch (a->type) {
  case IMMU_V_INTEGER: return a->i == b->i;
  case IMMU_V_FLOAT:
    memcpy(&x, &a->f, 8);
    memcpy(&y, &b->f, 8);
    return x == y;
  case IMMU_V_VARCHAR:
  case IMMU_V_BLOB: return a->n == b->n && (a->n == 0 || memcmp(a->p, b->p, a->n) == 0);
  default: return 1;
  }
}

/* Caller's expectations are well formed; builds the R. key. */
/* need_row: the key values must also be in the expected row (row proofs);
   claims carry no row. */
static int build_row_key(const immu_expect *e, int need_row, uint8_t *key, size_t *key_len) {
  size_t i, j, n = 0;
  if (!e->pk_cols || !e->pk || e->pk_count == 0) FAIL("expect: primary key missing");
  if (e->row_count && !e->row) FAIL("expect: row missing");
  if (e->deleted != 0 && e->deleted != 1) FAIL("expect: deleted must be 0 or 1");
  for (i = 0; i < e->row_count; i++) {
    if (!value_ok(&e->row[i].v)) FAIL("expect: invalid row value");
    for (j = 0; j < i; j++)
      if (e->row[j].col_id == e->row[i].col_id) FAIL("expect: column listed twice");
  }
  key[n++] = 0x02;
  key[n++] = 'R';
  key[n++] = '.';
  put_u32(key + n, e->db_id);
  put_u32(key + n + 4, e->table_id);
  put_u32(key + n + 8, 0); /* primary index */
  n += 12;
  for (i = 0; i < e->pk_count; i++) {
    const immu_key_column *c = &e->pk_cols[i];
    const immu_value *v = &e->pk[i];
    int in_row = 0;
    if (v->type != c->type) FAIL("expect: key value type differs from key column type");
    for (j = 0; j < e->row_count; j++)
      if (e->row[j].col_id == c->col_id) in_row = same_ivalue(&e->row[j].v, v);
    if (need_row && !in_row) FAIL("expect: key value missing from the expected row");
    for (j = 0; j < i; j++)
      if (e->pk_cols[j].col_id == c->col_id) FAIL("expect: key column listed twice");
    if (c->type == IMMU_V_INTEGER) {
      if (n + 9 > IMMU_MAX_KEY_LEN) FAIL("expect: key too long");
      key[n++] = 0x80;
      put_u64(key + n, (uint64_t)v->i ^ ((uint64_t)1 << 63));
      n += 8;
    } else if (c->type == IMMU_V_VARCHAR) {
      if (c->max_len == 0 || c->max_len > IMMU_MAX_KEY_LEN) FAIL("expect: VARCHAR key needs max_len 1..1024");
      if (!value_ok(v) || v->n > c->max_len) FAIL("expect: VARCHAR key longer than max_len");
      if (n + 1 + c->max_len + 4 > IMMU_MAX_KEY_LEN) FAIL("expect: key too long");
      key[n++] = 0x80;
      if (v->n) memcpy(key + n, v->p, v->n);
      memset(key + n + v->n, 0, c->max_len - v->n);
      n += c->max_len;
      put_u32(key + n, (uint32_t)v->n);
      n += 4;
    } else {
      FAIL("expect: key columns must be INTEGER or VARCHAR");
    }
  }
  *key_len = n;
  return 1;
}

/* Step 6: count(4) { colID(4) len(4) bytes }*, exactly the non-NULL expected
   columns, each once, nothing after. */
static int row_matches(pb_span val, const immu_expect *e) {
  size_t off = 4, i, j, want = 0;
  uint32_t count, k;
  for (i = 0; i < e->row_count; i++) want += e->row[i].v.type != IMMU_V_NULL;
  if (val.n < 4) FAIL("row value: truncated");
  count = get_u32(val.p);
  if (count != want) FAIL("row value: column count differs from the expected row");
  for (k = 0; k < count; k++) {
    uint32_t id, len;
    const uint8_t *p;
    const immu_value *x = NULL;
    uint8_t b[8];
    size_t prev;
    if (val.n - off < 8) FAIL("row value: truncated");
    id = get_u32(val.p + off);
    len = get_u32(val.p + off + 4);
    off += 8;
    if (val.n - off < len) FAIL("row value: truncated");
    p = val.p + off;
    /* each column once */
    for (prev = 4, j = 0; j < k; j++) {
      if (get_u32(val.p + prev) == id) FAIL("row value: column repeated");
      prev += 8 + get_u32(val.p + prev + 4);
    }
    for (j = 0; j < e->row_count; j++)
      if (e->row[j].col_id == id && e->row[j].v.type != IMMU_V_NULL) x = &e->row[j].v;
    if (!x) FAIL("row value: column not in the expected row");
    switch (x->type) {
    case IMMU_V_INTEGER:
      put_u64(b, (uint64_t)x->i);
      if (len != 8 || memcmp(p, b, 8) != 0) FAIL("row value: INTEGER differs");
      break;
    case IMMU_V_FLOAT: {
      uint64_t bits;
      memcpy(&bits, &x->f, 8);
      put_u64(b, bits);
      if (len != 8 || memcmp(p, b, 8) != 0) FAIL("row value: FLOAT differs");
      break;
    }
    default:
      if (len != x->n || (len && memcmp(p, x->p, len) != 0)) FAIL("row value: VARCHAR or BLOB differs");
    }
    off += len;
  }
  if (off != val.n) FAIL("row value: trailing bytes");
  return 1;
}

/* The VerifiableSQLEntry contract. check_row 0 skips step 6 (latest: an
   expected deletion whose value the caller does not state). Reports the
   entry's tx, value hash and deleted flag. */
static int verify_sql_core(const uint8_t *pb, size_t n, const immu_expect *expect, int check_row,
                           const immu_state *trusted, immu_state *next, uint64_t *etx, uint8_t ehv[IMMU_HASH_SIZE],
                           int *edel);

int immu_verify_sql_entry(const uint8_t *pb, size_t n, const immu_expect *expect, const immu_state *trusted,
                          immu_state *next) {
  uint64_t etx;
  uint8_t hv[IMMU_HASH_SIZE];
  int del;
  return verify_sql_core(pb, n, expect, 1, trusted, next, &etx, hv, &del);
}

static int verify_sql_core(const uint8_t *pb, size_t n, const immu_expect *expect, int check_row,
                           const immu_state *trusted, immu_state *next, uint64_t *etx, uint8_t ehv[IMMU_HASH_SIZE],
                           int *edel) {
  vsql q;
  pb_span s;
  const vhdr *txh;
  uint64_t tid;
  uint8_t talh[IMMU_HASH_SIZE], key[IMMU_MAX_KEY_LEN], hv[IMMU_HASH_SIZE], d[IMMU_HASH_SIZE], md[1];
  size_t key_len, md_len, i;
  pkid_iter pi;
  uint32_t id;
  int rc;
  if (!pb || !trusted || !next) FAIL("invalid arguments");
  if (!check_expect_keys(expect)) return 0;
  s.p = pb;
  s.n = n;
  /* 1 */
  if (!decode_sql(s, &q)) return 0;
  if (!q.has_entry || !q.has_vtx || !q.incl.present) FAIL("sqlEntry, verifiableTx or inclusionProof missing");
  if (q.db_id != expect->db_id || q.table_id != expect->table_id)
    FAIL("message names another database or table id than expected");
  memset(&pi, 0, sizeof pi);
  pb_open(&pi.top, q.self);
  for (i = 0; (rc = pkid_next(&pi, &id)) == 1; i++)
    if (i >= expect->pk_count || !expect->pk_cols || id != expect->pk_cols[i].col_id)
      FAIL("message PKIDs differ from the expected key columns");
  if (i != expect->pk_count) FAIL("message PKIDs differ from the expected key columns");
  if (q.deleted != (expect->deleted != 0)) FAIL("sqlEntry deleted flag differs from the expected one");
  /* 2, 3 */
  if (!link_states(&q.vtx, expect, q.tx, trusted, &tid, talh, &txh)) return 0;
  /* 4 */
  if (!build_row_key(expect, check_row, key, &key_len)) return 0;
  /* 5 */
  md_len = 0;
  if (expect->deleted) md[md_len++] = 0x00;
  immu_sha256(q.value.p, q.value.n, hv);
  immu_entry_digest(md_len ? md : NULL, md_len, key, key_len, hv, d);
  if (!eh_inclusion(&q.incl, d, txh->h.eh)) FAIL("entry is not included in the transaction's eH");
  if (!tx_body(&q.vtx, txh, q.tx, &q.incl.leaf, key, key_len, hv, md, md_len)) return 0;
  /* 6 */
  if (check_row && !row_matches(q.value, expect)) return 0;
  /* 7 */
  next->tx_id = tid;
  memcpy(next->alh, talh, IMMU_HASH_SIZE);
  *etx = q.tx;
  memcpy(ehv, hv, IMMU_HASH_SIZE);
  *edel = q.deleted;
  verify_err = "ok";
  return 1;
}

/* ---- signed latest claims (immu-sqlite's own message) ------------------- */

void immu_claim_digest(const char *db, size_t db_len, const uint8_t *key, size_t key_len, uint64_t tx, int deleted,
                       uint64_t state_tx, const uint8_t state_alh[IMMU_HASH_SIZE], uint8_t out[IMMU_HASH_SIZE]) {
  static const char tag[] = "immu-sqlite/latest-claim/v1";
  immu_sha256_ctx c;
  uint8_t n[8];
  immu_sha256_init(&c);
  immu_sha256_update(&c, tag, sizeof tag - 1);
  put_u32(n, (uint32_t)db_len);
  immu_sha256_update(&c, n, 4);
  if (db_len) immu_sha256_update(&c, db, db_len);
  put_u32(n, (uint32_t)key_len);
  immu_sha256_update(&c, n, 4);
  if (key_len) immu_sha256_update(&c, key, key_len);
  put_u64(n, tx);
  immu_sha256_update(&c, n, 8);
  n[0] = (uint8_t)(deleted ? 1 : 0);
  immu_sha256_update(&c, n, 1);
  put_u64(n, state_tx);
  immu_sha256_update(&c, n, 8);
  immu_sha256_update(&c, state_alh, IMMU_HASH_SIZE);
  immu_sha256_final(&c, out);
}

int immu_verify_latest_claim(const uint8_t *pb, size_t n, const immu_expect *e, const immu_state *trusted,
                             uint64_t *latest_tx, int *deleted, immu_state *state) {
  pb_reader r, sr;
  pb_field f, sf;
  pb_span db = {0, 0}, key = {0, 0}, alh = {0, 0}, sig_pub = {0, 0}, sig_der = {0, 0}, span;
  uint64_t tx = 0, del = 0, stx = 0;
  uint32_t seen = 0, sseen = 0, last = 0;
  uint8_t want[1100], d[IMMU_HASH_SIZE];
  size_t want_len = 0;
  int rc, has_sig = 0;

  verify_err = "ok";
  if (!pb || !e || !trusted || !latest_tx || !deleted || !state) FAIL("NULL argument");
  if (!e->db_name) FAIL("expect: db_name missing");
  if (!e->public_key || e->public_key_len != IMMU_P256_PUBKEY_SIZE) FAIL("claims need the signer's public key");
  span.p = pb;
  span.n = n;
  pb_open(&r, span);
  while ((rc = pb_next(&r, &f)) == 1) {
    if (f.num <= last) FAIL("claim: fields out of order or repeated");
    last = f.num;
    switch (f.num) {
    case 1: if (!pb_want(&f, 2, 1, &seen)) return 0; db = f.b; break;
    case 2: if (!pb_want(&f, 2, 1, &seen)) return 0; key = f.b; break;
    case 3: if (!pb_want(&f, 0, 1, &seen)) return 0; tx = f.v; break;
    case 4: if (!pb_want(&f, 0, 1, &seen)) return 0; del = f.v; break;
    case 5: if (!pb_want(&f, 0, 1, &seen)) return 0; stx = f.v; break;
    case 6: if (!pb_want(&f, 2, 1, &seen)) return 0; alh = f.b; break;
    case 7:
      if (!pb_want(&f, 2, 1, &seen)) return 0;
      has_sig = 1;
      pb_open(&sr, f.b);
      while ((rc = pb_next(&sr, &sf)) == 1) {
        switch (sf.num) {
        case 1: if (!pb_want(&sf, 2, 1, &sseen)) return 0; sig_pub = sf.b; break;
        case 2: if (!pb_want(&sf, 2, 1, &sseen)) return 0; sig_der = sf.b; break;
        default: FAIL("protobuf: unknown field in Signature");
        }
      }
      PB_END_CHECK(rc);
      break;
    default: FAIL("protobuf: unknown field in latest claim");
    }
  }
  PB_END_CHECK(rc);
  if (!has_sig) FAIL("claim: signature missing");
  if (del > 1) FAIL("claim: deleted must be 0 or 1");
  if (alh.n != IMMU_HASH_SIZE || stx == 0) FAIL("claim: state missing");
  if (tx > stx) FAIL("claim: latest tx after its own state");
  if (db.n != strlen(e->db_name) || (db.n && memcmp(db.p, e->db_name, db.n) != 0)) FAIL("claim: wrong database");
  if (!build_row_key(e, 0, want, &want_len)) return 0;
  if (key.n != want_len || memcmp(key.p, want, want_len) != 0) FAIL("claim: key is not the expected row's key");
  if (sig_pub.n != IMMU_P256_PUBKEY_SIZE || memcmp(sig_pub.p, e->public_key, IMMU_P256_PUBKEY_SIZE) != 0)
    FAIL("claim: signed by another key");
  immu_claim_digest(e->db_name, db.n, key.p, key.n, tx, (int)del, stx, alh.p, d);
  if (!immu_ecdsa_verify_cached(e->cache, e->public_key, d, sig_der.p, sig_der.n)) FAIL("claim: signature does not verify");
  if (stx < trusted->tx_id) FAIL("claim: state older than the trusted state");
  if (stx == trusted->tx_id && trusted->tx_id && !eq32(alh.p, trusted->alh))
    FAIL("claim: same tx as the trusted state with a different Alh (fork)");
  *latest_tx = tx;
  *deleted = (int)del;
  state->tx_id = stx;
  memcpy(state->alh, alh.p, IMMU_HASH_SIZE);
  return 1;
}

/* ---- current-value index proofs and the latest value (decisions §6, §7) -- */

int immu_verify_index_proof(const uint8_t *pb, size_t n, const uint8_t key_hash[IMMU_HASH_SIZE],
                            const uint8_t root[IMMU_HASH_SIZE], immu_index_result *out) {
  pb_reader r;
  pb_field f;
  pb_span span, hv = {NULL, 0}, okey = {NULL, 0}, oval = {NULL, 0}, t;
  pb_list sib;
  pb_iter it;
  uint32_t seen = 0, last = 0;
  uint64_t kind = 0, ltx = 0;
  int rc, del = 0;
  size_t d, i;
  uint8_t h[IMMU_HASH_SIZE], lv[IMMU_HASH_SIZE];
  uint8_t sibs[256][IMMU_HASH_SIZE];
  if (!pb || !key_hash || !root) FAIL("invalid arguments");
  span.p = pb;
  span.n = n;
  list_init(&sib, span, 2);
  pb_open(&r, span);
  /* Decode: canonical only (fields in number order, siblings consecutive,
     no explicit defaults), kind known, fields of the kind only. */
  while ((rc = pb_next(&r, &f)) == 1) {
    if (f.num < last || (f.num == last && f.num != 2)) FAIL("index proof decode: fields out of order or repeated");
    last = f.num;
    switch (f.num) {
    case 1: if (!pb_want(&f, 0, 1, &seen)) return 0; kind = f.v; break;
    case 2:
      if (!add_digest(&sib, &f)) return 0;
      if (sib.count > 256) FAIL("index proof decode: more than 256 siblings");
      break;
    case 3: if (!pb_want(&f, 0, 1, &seen)) return 0; ltx = f.v; break;
    case 4: if (!pb_want(&f, 2, 1, &seen)) return 0; hv = f.b; break;
    case 5: if (!pb_want(&f, 0, 1, &seen) || !pb_bool(f.v, &del)) return 0; break;
    case 6: if (!pb_want(&f, 2, 1, &seen)) return 0; okey = f.b; break;
    case 7: if (!pb_want(&f, 2, 1, &seen)) return 0; oval = f.b; break;
    default: FAIL("protobuf: unknown field in ImmuIndexProof");
    }
  }
  PB_END_CHECK(rc);
  if (((seen >> 3) & 1 && ltx == 0) || ((seen >> 5) & 1 && !del) || ((seen >> 1) & 1 && kind == 0))
    FAIL("index proof decode: explicit default value (must be omitted)");
  d = sib.count;
  if (kind == IMMU_INDEX_MEMBER) {
    if (seen & ((1u << 6) | (1u << 7))) FAIL("index proof decode: MEMBER with other-leaf fields");
    if (ltx == 0 || hv.n != IMMU_HASH_SIZE) FAIL("index proof decode: MEMBER needs leaf_tx and a 32-byte leaf_hvalue");
  } else if (kind == IMMU_INDEX_ABSENT_EMPTY) {
    if (seen & ((1u << 3) | (1u << 4) | (1u << 5) | (1u << 6) | (1u << 7)))
      FAIL("index proof decode: ABSENT_EMPTY with leaf fields");
  } else if (kind == IMMU_INDEX_ABSENT_OTHER_LEAF) {
    if (seen & ((1u << 3) | (1u << 4) | (1u << 5))) FAIL("index proof decode: ABSENT_OTHER_LEAF with member fields");
    if (okey.n != IMMU_HASH_SIZE || oval.n != IMMU_HASH_SIZE)
      FAIL("index proof decode: other leaf needs a 32-byte key hash and value");
  } else {
    FAIL("index proof decode: kind missing or unknown");
  }
  /* Verify */
  if (kind == IMMU_INDEX_MEMBER) {
    immu_index_leaf_value(ltx, hv.p, del, lv);
    immu_index_leaf_hash(key_hash, lv, h);
  } else if (kind == IMMU_INDEX_ABSENT_EMPTY) {
    memset(h, 0, sizeof h);
  } else {
    if (eq32(okey.p, key_hash)) FAIL("index proof: the other leaf is the key itself");
    for (i = 0; i < d; i++)
      if (((okey.p[i / 8] ^ key_hash[i / 8]) >> (7 - i % 8)) & 1)
        FAIL("index proof: other leaf is not on the key's path");
    immu_index_leaf_hash(okey.p, oval.p, h);
  }
  iter_init(&it, &sib);
  for (i = 0; i < d && iter_next(&it, &t); i++) memcpy(sibs[i], t.p, IMMU_HASH_SIZE);
  for (i = d; i-- > 0;) {
    if ((key_hash[i / 8] >> (7 - i % 8)) & 1) immu_index_node_hash(sibs[i], h, h);
    else immu_index_node_hash(h, sibs[i], h);
  }
  if (!eq32(h, root)) FAIL("index proof does not lead to the root");
  if (out) {
    memset(out, 0, sizeof *out);
    out->kind = (int)kind;
    out->depth = (unsigned)d;
    if (kind == IMMU_INDEX_MEMBER) {
      out->leaf_tx = ltx;
      memcpy(out->leaf_hvalue, hv.p, IMMU_HASH_SIZE);
      out->leaf_deleted = del;
    }
  }
  verify_err = "ok";
  return 1;
}

int immu_verify_latest(const uint8_t *msg, size_t n, const immu_expect *expect, unsigned flags,
                       const immu_state *trusted, immu_state *next, immu_latest_result *out) {
  pb_reader r, sr, gr;
  pb_field f, sf, gf;
  pb_span span, st = {NULL, 0}, sth = {NULL, 0}, cons = {NULL, 0}, ent = {NULL, 0}, idx = {NULL, 0}, clm = {NULL, 0};
  pb_span sdb = {NULL, 0}, salh = {NULL, 0}, spub = {NULL, 0}, ssig = {NULL, 0};
  uint32_t seen = 0, sseen = 0, gseen = 0, last = 0;
  uint64_t stx = 0, etx = 0;
  int rc, has_sig = 0, edel = 0, has_entry, expect_absent;
  vhdr hdr;
  vdual dp;
  immu_state S, tmp;
  uint8_t ehv[IMMU_HASH_SIZE], key[IMMU_MAX_KEY_LEN], kh[IMMU_HASH_SIZE], d[IMMU_HASH_SIZE];
  size_t key_len;
  immu_latest_status status;
  immu_latest_strength strength;

  if (!msg || !trusted || !next || !out) FAIL("invalid arguments");
  if (!check_expect_keys(expect)) return 0;
  if (flags & ~IMMU_REQUIRE_PROOF) FAIL("unknown flags");
  /* 1: strict decode, fields in number order, each once */
  span.p = msg;
  span.n = n;
  pb_open(&r, span);
  while ((rc = pb_next(&r, &f)) == 1) {
    if (f.num <= last) FAIL("latest: fields out of order or repeated");
    last = f.num;
    if (f.num < 1 || f.num > 6) FAIL("protobuf: unknown field in ImmuVerifiableLatest");
    if (!pb_want(&f, 2, 1, &seen)) return 0;
    switch (f.num) {
    case 1: st = f.b; break;
    case 2: sth = f.b; break;
    case 3: cons = f.b; break;
    case 4: ent = f.b; break;
    case 5: idx = f.b; break;
    default: clm = f.b; break;
    }
  }
  PB_END_CHECK(rc);
  if (!(seen & (1u << 1)) || !(seen & (1u << 2))) FAIL("latest: state or state_header missing");
  pb_open(&sr, st);
  while ((rc = pb_next(&sr, &sf)) == 1) {
    switch (sf.num) {
    case 1:
      if (!pb_want(&sf, 2, 1, &sseen)) return 0;
      if (!utf8_ok(sf.b.p, sf.b.n)) FAIL("protobuf: invalid UTF-8");
      sdb = sf.b;
      break;
    case 2: if (!pb_want(&sf, 0, 1, &sseen)) return 0; stx = sf.v; break;
    case 3: if (!pb_want(&sf, 2, 1, &sseen)) return 0; salh = sf.b; break;
    case 4:
      if (!pb_want(&sf, 2, 1, &sseen)) return 0;
      has_sig = 1;
      pb_open(&gr, sf.b);
      while ((rc = pb_next(&gr, &gf)) == 1) {
        switch (gf.num) {
        case 1: if (!pb_want(&gf, 2, 1, &gseen)) return 0; spub = gf.b; break;
        case 2: if (!pb_want(&gf, 2, 1, &gseen)) return 0; ssig = gf.b; break;
        default: FAIL("protobuf: unknown field in Signature");
        }
      }
      PB_END_CHECK(rc);
      break;
    default: FAIL("protobuf: unknown field in ImmutableState");
    }
  }
  PB_END_CHECK(rc);
  if (stx == 0 || salh.n != IMMU_HASH_SIZE) FAIL("latest: state without tx id or 32-byte txHash");
  S.tx_id = stx;
  memcpy(S.alh, salh.p, IMMU_HASH_SIZE);
  if (!decode_header(sth, &hdr)) return 0;
  if (seen & (1u << 3))
    if (!decode_dual(cons, &dp)) return 0;
  /* 2: database and signature */
  if (sdb.n != strlen(expect->db_name) || (sdb.n && memcmp(sdb.p, expect->db_name, sdb.n) != 0))
    FAIL("latest: state names another database");
  if (!expect->public_key) {
    if (has_sig) FAIL("signature present but no public key given (unsigned deployment)");
  } else {
    if (!has_sig) FAIL("latest: state signature missing");
    if (spub.n != IMMU_P256_PUBKEY_SIZE || memcmp(spub.p, expect->public_key, IMMU_P256_PUBKEY_SIZE) != 0)
      FAIL("latest: state signed by another key");
    immu_state_digest(expect->db_name, strlen(expect->db_name), stx, S.alh, d);
    if (!immu_ecdsa_verify_cached(expect->cache, expect->public_key, d, ssig.p, ssig.n)) FAIL("latest: state signature does not verify");
  }
  /* 3: the header is S's */
  if (hdr.h.id != stx || !eq32(hdr.alh, S.alh)) FAIL("latest: state_header is not the header of S");
  /* 4: S extends the trusted state */
  if (trusted->tx_id > stx) FAIL("latest: S is older than the trusted state");
  if (trusted->tx_id == 0 || trusted->tx_id == stx) {
    if (seen & (1u << 3)) FAIL("latest: unexpected consistency proof");
    if (trusted->tx_id && !eq32(trusted->alh, S.alh)) FAIL("latest: same tx as the trusted state with a different Alh");
  } else {
    if (!(seen & (1u << 3))) FAIL("latest: consistency proof missing");
    if (!verify_dual(&dp, trusted->tx_id, stx, trusted->alh, S.alh)) return 0;
  }
  /* 5: the entry, with S as its target */
  has_entry = (seen & (1u << 4)) != 0;
  expect_absent = !expect->row && !expect->deleted;
  if (expect->row_count && !expect->row) FAIL("expect: row missing");
  if (has_entry && expect_absent) FAIL("latest: the key has an entry but absence was expected");
  if (!has_entry && !expect_absent) FAIL("latest: no entry for the key but a row or deletion was expected");
  if (has_entry) {
    if (!verify_sql_core(ent.p, ent.n, expect, expect->row != NULL, &S, &tmp, &etx, ehv, &edel)) return 0;
    if (tmp.tx_id != S.tx_id || !eq32(tmp.alh, S.alh) || etx > stx) FAIL("latest: entry is not proven up to S");
  }
  if (!build_row_key(expect, 0, key, &key_len)) return 0;
  /* 6: index proof or claim */
  if ((seen & (1u << 5)) && (seen & (1u << 6))) FAIL("latest: both an index proof and a claim");
  if (seen & (1u << 5)) {
    immu_index_result ir;
    if (!hdr.has_root) FAIL("latest: index proof but S carries no index root");
    immu_sha256(key, key_len, kh);
    if (!immu_verify_index_proof(idx.p, idx.n, kh, hdr.root, &ir)) return 0;
    if (ir.kind == IMMU_INDEX_MEMBER) {
      if (!has_entry) FAIL("latest: index says the key is present but no entry was given");
      if (ir.leaf_tx != etx || !eq32(ir.leaf_hvalue, ehv) || ir.leaf_deleted != edel)
        FAIL("latest: index leaf is not the given entry (a newer entry exists)");
    } else if (has_entry) {
      FAIL("latest: index proves the key absent but an entry was given");
    }
    strength = IMMU_LATEST_PROVEN;
  } else if (seen & (1u << 6)) {
    uint64_t ctx_tx = 0;
    int cdel = 0;
    immu_state cs;
    if (hdr.has_root) FAIL("latest: S carries an index root, a claim is not accepted");
    if (flags & IMMU_REQUIRE_PROOF) FAIL("latest: only a signed claim, proof required");
    if (!immu_verify_latest_claim(clm.p, clm.n, expect, trusted, &ctx_tx, &cdel, &cs)) return 0;
    if (cs.tx_id != stx || !eq32(cs.alh, S.alh)) FAIL("latest: claim is about another state than S");
    if (ctx_tx != (has_entry ? etx : 0) || (has_entry && cdel != edel))
      FAIL("latest: claim names another latest entry than the one given");
    strength = IMMU_LATEST_CLAIMED;
  } else {
    FAIL("latest: neither an index proof nor a claim");
  }
  status = !has_entry ? IMMU_LATEST_ABSENT : edel ? IMMU_LATEST_DELETED : IMMU_LATEST_PRESENT;
  /* 7 */
  memset(out, 0, sizeof *out);
  out->status = status;
  out->strength = strength;
  out->entry_tx = has_entry ? etx : 0;
  out->state = S;
  *next = S;
  verify_err = "ok";
  return 1;
}
