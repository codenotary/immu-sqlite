// SPDX-License-Identifier: AGPL-3.0-only

// Go crypto/ecdsa P-256 sign and verify on this machine, for comparison
// with bench/p6/p256bench.c: cd bench/p6/goecdsa && go test -bench . -benchtime 2s

package goecdsa

import (
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"testing"
)

func BenchmarkVerify(b *testing.B) {
	k, _ := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	h := sha256.Sum256([]byte("x"))
	r, s, _ := ecdsa.Sign(rand.Reader, k, h[:])
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		if !ecdsa.Verify(&k.PublicKey, h[:], r, s) {
			b.Fatal()
		}
	}
}
func BenchmarkSign(b *testing.B) {
	k, _ := ecdsa.GenerateKey(elliptic.P256(), rand.Reader)
	h := sha256.Sum256([]byte("x"))
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		ecdsa.Sign(rand.Reader, k, h[:])
	}
}
