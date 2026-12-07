/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * ECDSA P-256 verification microbenchmark: micro-ecc (the old verifier)
 * against src/immu_p256.c, plain, with a cached key table and with the
 * memo. Includes src/immu_verify.c for micro-ecc's verify.
 *   cc -std=c99 -O2 -Isrc bench/p6/p256bench.c -o build/p256bench
 * (add -DIMMU_P256_PORTABLE for the 32-bit limb build)
 */
#define IMMU_P256_TEST 1
#include "immu_verify.c"

#include <stdio.h>
#include <time.h>

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static immu_verify_cache cache;

int main(void) {
  uint8_t priv[32], pub[65], d[32], sig[72];
  size_t n;
  int i, N = 20000, ok = 0;
  double t0;
  immu_ecdsa_make_key(priv, pub);
  for (i = 0; i < 32; i++) d[i] = (uint8_t)i;
  n = immu_ecdsa_sign(priv, d, sig);
  printf("%s\n", immu_ecdsa_impl());
  t0 = now();
  for (i = 0; i < 2000; i++) ok += uecc_ecdsa_verify(pub, d, sig, n);
  printf("micro-ecc verify        %8.2f us\n", (now() - t0) / 2000 * 1e6);
  t0 = now();
  for (i = 0; i < N; i++) ok += immu_ecdsa_verify(pub, d, sig, n);
  printf("immu-p256, plain        %8.2f us\n", (now() - t0) / N * 1e6);
  t0 = now();
  immu_verify_cache_init(&cache, pub, IMMU_CACHE_NO_MEMO);
  printf("cache init              %8.2f us\n", (now() - t0) * 1e6);
  t0 = now();
  for (i = 0; i < N; i++) ok += immu_ecdsa_verify_cached(&cache, pub, d, sig, n);
  printf("immu-p256, key table    %8.2f us\n", (now() - t0) / N * 1e6);
  immu_verify_cache_init(&cache, pub, 0);
  t0 = now();
  for (i = 0; i < N; i++) ok += immu_ecdsa_verify_cached(&cache, pub, d, sig, n);
  printf("immu-p256, memo hit     %8.3f us\n", (now() - t0) / N * 1e6);
  printf("verified %d of %d\n", ok, 2000 + 3 * N);
  return ok == 2000 + 3 * N ? 0 : 1;
}
