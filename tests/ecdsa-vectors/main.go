// SPDX-License-Identifier: AGPL-3.0-only

// Command ecdsa-vectors writes tests/vectors/ecdsa_p256.tsv: ECDSA P-256
// signatures over SHA-256 digests with Go's verdicts, for the C verifier's
// tests (tests/test_p256.c). Standard library only, offline:
//
//	cd tests/ecdsa-vectors && go run . -out ../vectors/ecdsa_p256.tsv
//
// Each line: kind, public key (65 bytes), digest (32 bytes), signature (DER),
// then two verdicts:
//
//	asn1    crypto/ecdsa.ParseUncompressedPublicKey + ecdsa.VerifyASN1: strict
//	        DER, which is what immu_ecdsa_verify implements
//	immudb  what immudb's signer.Verify does at the pinned commit:
//	        elliptic.Unmarshal of the key, encoding/asn1.Unmarshal into
//	        {R, S *big.Int} (trailing data ignored), ecdsa.Verify
//
// and a note. The two verdicts differ only where immudb's encoding/asn1 is
// laxer than strict DER (trailing bytes after the SEQUENCE, extra elements
// inside it); the generator checks that and fails otherwise.
//
// Keys and signatures come from crypto/rand, so the file differs per run
// (like state_signature.json); the edge cases are the same every run.
package main

import (
	"bufio"
	"crypto/ecdsa"
	"crypto/elliptic"
	"crypto/rand"
	"crypto/sha256"
	"encoding/asn1"
	"encoding/hex"
	"flag"
	"fmt"
	"math/big"
	mrand "math/rand/v2"
	"os"
)

var (
	curve = elliptic.P256()
	P     = curve.Params().P
	N     = curve.Params().N
	B     = curve.Params().B
)

type vec struct {
	kind, note    string
	pub, dig, sig []byte
}

var (
	out     []vec
	counts  = map[string]int{}
	lenient int
)

// verdicts computes both of Go's answers for one input.
func verdicts(pub, dig, sig []byte) (bool, bool) {
	a := false
	if k, err := ecdsa.ParseUncompressedPublicKey(curve, pub); err == nil {
		a = ecdsa.VerifyASN1(k, dig, sig)
	}
	b := false
	if len(pub) == 65 {
		//lint:ignore SA1019 immudb's signer.UnmarshalKey uses it
		if x, y := elliptic.Unmarshal(curve, pub); x != nil {
			var es struct{ R, S *big.Int }
			if _, err := asn1.Unmarshal(sig, &es); err == nil {
				b = ecdsa.Verify(&ecdsa.PublicKey{Curve: curve, X: x, Y: y}, dig, es.R, es.S)
			}
		}
	}
	return a, b
}

func add(kind, note string, pub, dig, sig []byte) {
	out = append(out, vec{kind, note, append([]byte(nil), pub...), append([]byte(nil), dig...), append([]byte(nil), sig...)})
	counts[kind]++
}

func must(err error) {
	if err != nil {
		fmt.Fprintln(os.Stderr, "ecdsa-vectors:", err)
		os.Exit(1)
	}
}

func pubBytes(k *ecdsa.PublicKey) []byte {
	b, err := k.Bytes()
	must(err)
	return b
}

// derInt is a DER INTEGER with exactly these content bytes (no checks).
func derInt(content []byte) []byte {
	return append([]byte{0x02, byte(len(content))}, content...)
}

// minimal is the minimal two's-complement content of a non-negative v.
func minimal(v *big.Int) []byte {
	b := v.Bytes()
	if len(b) == 0 {
		return []byte{0}
	}
	if b[0]&0x80 != 0 {
		b = append([]byte{0}, b...)
	}
	return b
}

func seq(parts ...[]byte) []byte {
	var body []byte
	for _, p := range parts {
		body = append(body, p...)
	}
	return append([]byte{0x30, byte(len(body))}, body...)
}

func sigRS(r, s *big.Int) []byte { return seq(derInt(minimal(r)), derInt(minimal(s))) }

func parseRS(sig []byte) (*big.Int, *big.Int) {
	var es struct{ R, S *big.Int }
	_, err := asn1.Unmarshal(sig, &es)
	must(err)
	return es.R, es.S
}

func digest32(v *big.Int) []byte {
	b := make([]byte, 32)
	v.FillBytes(b)
	return b
}

func randDigest() []byte {
	m := make([]byte, 1+mrand.IntN(64))
	_, err := rand.Read(m)
	must(err)
	h := sha256.Sum256(m)
	return h[:]
}

func newKey() *ecdsa.PrivateKey {
	k, err := ecdsa.GenerateKey(curve, rand.Reader)
	must(err)
	return k
}

func sign(k *ecdsa.PrivateKey, dig []byte) []byte {
	s, err := ecdsa.SignASN1(rand.Reader, k, dig)
	must(err)
	return s
}

func flip(b []byte, bit int) []byte {
	c := append([]byte(nil), b...)
	c[bit/8] ^= 1 << (bit % 8)
	return c
}

// sqrtP is a square root mod p (p = 3 mod 4), or nil.
func sqrtP(a *big.Int) *big.Int {
	e := new(big.Int).Add(P, big.NewInt(1))
	e.Rsh(e, 2)
	y := new(big.Int).Exp(a, e, P)
	if new(big.Int).Exp(y, big.NewInt(2), P).Cmp(new(big.Int).Mod(a, P)) != 0 {
		return nil
	}
	return y
}

func rhs(x *big.Int) *big.Int { // x^3 - 3x + b mod p
	v := new(big.Int).Exp(x, big.NewInt(3), P)
	v.Sub(v, new(big.Int).Mul(big.NewInt(3), x))
	v.Add(v, B)
	return v.Mod(v, P)
}

func encodePoint(x, y *big.Int) []byte {
	b := make([]byte, 65)
	b[0] = 4
	x.FillBytes(b[1:33])
	y.FillBytes(b[33:])
	return b
}

func randScalar() *big.Int {
	for {
		k, err := rand.Int(rand.Reader, N)
		must(err)
		if k.Sign() > 0 {
			return k
		}
	}
}

func main() {
	outPath := flag.String("out", "../vectors/ecdsa_p256.tsv", "output file")
	nValid := flag.Int("valid", 2000, "random valid signatures")
	nKeys := flag.Int("keys", 50, "random keys they use")
	flag.Parse()

	keys := make([]*ecdsa.PrivateKey, *nKeys)
	for i := range keys {
		keys[i] = newKey()
	}

	// 1. Random valid signatures, and 2. one corruption of each.
	for i := 0; i < *nValid; i++ {
		k := keys[i%len(keys)]
		pub, dig := pubBytes(&k.PublicKey), randDigest()
		sig := sign(k, dig)
		add("valid", "random", pub, dig, sig)
		switch i % 6 {
		case 0, 1, 2:
			add("corrupt", "one bit of the signature flipped", pub, dig, flip(sig, mrand.IntN(8*len(sig))))
		case 3:
			add("corrupt", "one bit of the digest flipped", pub, flip(dig, mrand.IntN(256)), sig)
		case 4:
			add("corrupt", "one bit of the public key flipped", flip(pub, 8+mrand.IntN(8*64)), dig, sig)
		case 5:
			other := keys[(i+1)%len(keys)]
			add("corrupt", "signed by another key", pubBytes(&other.PublicKey), dig, sig)
		}
	}

	// 3. Edge cases.
	k := keys[0]
	pub := pubBytes(&k.PublicKey)
	d := k.D
	dig := randDigest()
	sig := sign(k, dig)
	r, s := parseRS(sig)
	nm1 := new(big.Int).Sub(N, big.NewInt(1))

	// high s and its low form: Go accepts both
	for j := 0; j < 20; j++ {
		dg := randDigest()
		rr, ss := parseRS(sign(keys[j], dg))
		hs := new(big.Int).Sub(N, ss)
		add("edge", "s replaced by n - s (high-s form of a valid signature)", pubBytes(&keys[j].PublicKey), dg, sigRS(rr, hs))
	}
	// r and s out of range
	for _, c := range []struct {
		note string
		r, s *big.Int
	}{
		{"r = 0", big.NewInt(0), s},
		{"s = 0", r, big.NewInt(0)},
		{"r = 0, s = 0", big.NewInt(0), big.NewInt(0)},
		{"r = n", N, s},
		{"s = n", r, N},
		{"r = n + r (same value mod n)", new(big.Int).Add(N, r), s},
		{"s = n + s (same value mod n)", r, new(big.Int).Add(N, s)},
		{"r = n - 1", nm1, s},
		{"s = n - 1", r, nm1},
		{"r = 1", big.NewInt(1), s},
		{"s = 1", r, big.NewInt(1)},
		{"r = p", P, s},
		{"r = 2^256 - 1", new(big.Int).Sub(new(big.Int).Lsh(big.NewInt(1), 256), big.NewInt(1)), s},
		{"s = 2^256 - 1", r, new(big.Int).Sub(new(big.Int).Lsh(big.NewInt(1), 256), big.NewInt(1))},
		{"r = 2^256 (33 value bytes)", new(big.Int).Lsh(big.NewInt(1), 256), s},
	} {
		add("edge", c.note, pub, dig, sigRS(c.r, c.s))
	}

	// DER encodings of the valid (r, s)
	rb, sb := minimal(r), minimal(s)
	rInt, sInt := derInt(rb), derInt(sb)
	add("edge", "the valid signature itself", pub, dig, sig)
	add("edge", "trailing 0x00 after the SEQUENCE", pub, dig, append(append([]byte(nil), sig...), 0))
	add("edge", "trailing 0x01 0x02 after the SEQUENCE", pub, dig, append(append([]byte(nil), sig...), 1, 2))
	add("edge", "extra INTEGER inside the SEQUENCE", pub, dig, seq(rInt, sInt, derInt([]byte{0})))
	add("edge", "extra NULL inside the SEQUENCE", pub, dig, seq(rInt, sInt, []byte{0x05, 0x00}))
	add("edge", "s missing", pub, dig, seq(rInt))
	add("edge", "empty SEQUENCE", pub, dig, seq())
	add("edge", "empty input", pub, dig, []byte{})
	add("edge", "SET instead of SEQUENCE", pub, dig, append([]byte{0x31}, sig[1:]...))
	add("edge", "primitive tag 0x10 instead of SEQUENCE", pub, dig, append([]byte{0x10}, sig[1:]...))
	add("edge", "SEQUENCE length one too long", pub, dig, append([]byte{0x30, sig[1] + 1}, sig[2:]...))
	add("edge", "SEQUENCE length one too short", pub, dig, append([]byte{0x30, sig[1] - 1}, sig[2:]...))
	add("edge", "long-form SEQUENCE length (0x81, non-minimal)", pub, dig, append([]byte{0x30, 0x81, sig[1]}, sig[2:]...))
	add("edge", "indefinite SEQUENCE length (0x80 ... 00 00)", pub, dig, append(append([]byte{0x30, 0x80}, sig[2:]...), 0, 0))
	add("edge", "r with a non-minimal 0x00 prefix", pub, dig, seq(derInt(append([]byte{0}, rb...)), sInt))
	add("edge", "s with a non-minimal 0x00 prefix", pub, dig, seq(rInt, derInt(append([]byte{0}, sb...))))
	add("edge", "r with two 0x00 prefix bytes", pub, dig, seq(derInt(append([]byte{0, 0}, rb...)), sInt))
	add("edge", "r empty INTEGER", pub, dig, seq(derInt(nil), sInt))
	add("edge", "r INTEGER tag 0x03 (BIT STRING)", pub, dig, seq(append([]byte{0x03}, rInt[1:]...), sInt))
	add("edge", "r length longer than the SEQUENCE", pub, dig, seq(append([]byte{0x02, rInt[1] + 5}, rInt[2:]...), sInt))
	{
		// negative encodings: drop the 0x00 sign byte of a high-bit value, or
		// set the top bit of a 32-byte value
		var lo, hi []byte
		for j := 1; j < len(keys) && (lo == nil || hi == nil); j++ {
			dg := randDigest()
			rr, ss := parseRS(sign(keys[j], dg))
			rbj := minimal(rr)
			if len(rbj) == 33 && hi == nil {
				hi = rbj
				add("edge", "r with its 0x00 sign byte (33 bytes, valid)", pubBytes(&keys[j].PublicKey), dg, sigRS(rr, ss))
				add("edge", "r without its 0x00 sign byte (negative)", pubBytes(&keys[j].PublicKey), dg,
					seq(derInt(rbj[1:]), derInt(minimal(ss))))
			}
			if len(rbj) <= 32 && lo == nil {
				lo = rbj
				nb := append([]byte{0xff}, rbj...)
				add("edge", "r with a 0xff prefix (negative)", pubBytes(&keys[j].PublicKey), dg, seq(derInt(nb), derInt(minimal(ss))))
			}
		}
		add("edge", "r = -1 (0xff)", pub, dig, seq(derInt([]byte{0xff}), sInt))
		add("edge", "s = -s (two's complement, negative)", pub, dig,
			seq(rInt, derInt(new(big.Int).Sub(new(big.Int).Lsh(big.NewInt(1), uint(8*len(sb))), s).FillBytes(make([]byte, len(sb))))))
	}

	// digests reduced mod n: sign e < 2^256 - n, then present e + n
	for j := 0; j < 10; j++ {
		e := new(big.Int).SetBytes(randDigest())
		e.Mod(e, new(big.Int).Sub(new(big.Int).Lsh(big.NewInt(1), 256), N))
		kk := keys[j]
		sg := sign(kk, digest32(e))
		add("edge", "digest e signed, digest e + n presented (equal mod n)", pubBytes(&kk.PublicKey), digest32(new(big.Int).Add(e, N)), sg)
		add("edge", "digest e signed and presented, e < 2^256 - n", pubBytes(&kk.PublicKey), digest32(e), sg)
	}
	zero := make([]byte, 32)
	add("edge", "digest 0", pub, zero, sign(k, zero))
	ff := make([]byte, 32)
	for i := range ff {
		ff[i] = 0xff
	}
	add("edge", "digest 2^256 - 1", pub, ff, sign(k, ff))
	add("edge", "digest n (= 0 mod n), signed as 0", pub, digest32(N), sign(k, zero))
	add("edge", "digest n - 1", pub, digest32(nm1), sign(k, digest32(nm1)))

	// result at infinity: u1 G + u2 Q = ((e + r d)/s) G = O when r = -e/d mod n
	for j := 0; j < 5; j++ {
		e := new(big.Int).SetBytes(randDigest())
		e.Mod(e, N)
		rr := new(big.Int).Neg(e)
		rr.Mul(rr, new(big.Int).ModInverse(d, N))
		rr.Mod(rr, N)
		add("edge", "u1 G + u2 Q is the point at infinity", pub, digest32(e), sigRS(rr, randScalar()))
	}

	// x(R) >= n: R = (x, y) with x = n + t; any u1, u2 give the key Q =
	// (R - u1 G) / u2; r = x - n, s = r / u2, digest u1 s. Go accepts r = x - n
	// and rejects r = x (out of range).
	found := 0
	for t := int64(1); found < 4 && t < 1000; t++ {
		x := new(big.Int).Add(N, big.NewInt(t))
		y := sqrtP(rhs(x))
		if y == nil {
			continue
		}
		found++
		u1, u2 := randScalar(), randScalar()
		gx, gy := curve.ScalarBaseMult(digest32(u1))
		ngy := new(big.Int).Sub(P, gy)
		qx, qy := curve.Add(x, y, gx, ngy) // R - u1 G
		inv := new(big.Int).ModInverse(u2, N)
		qx, qy = curve.ScalarMult(qx, qy, digest32(inv))
		rr := new(big.Int).Sub(x, N)
		ss := new(big.Int).Mul(rr, inv)
		ss.Mod(ss, N)
		e := new(big.Int).Mul(u1, ss)
		e.Mod(e, N)
		qpub := encodePoint(qx, qy)
		add("edge", "x(R) in [n, p): r = x(R) - n", qpub, digest32(e), sigRS(rr, ss))
		add("edge", "x(R) in [n, p): high s", qpub, digest32(e), sigRS(rr, new(big.Int).Sub(N, ss)))
		add("edge", "x(R) in [n, p): r = x(R) itself (>= n)", qpub, digest32(e), sigRS(x, ss))
		add("edge", "x(R) in [n, p): r = x(R) - n, digest + 1", qpub, digest32(new(big.Int).Add(e, big.NewInt(1))), sigRS(rr, ss))
	}

	// public keys
	X, Y := new(big.Int).SetBytes(pub[1:33]), new(big.Int).SetBytes(pub[33:])
	bad := func(note string, p []byte) { add("edge", note, p, dig, sig) }
	bad("public key y + 1 (not on the curve)", encodePoint(X, new(big.Int).Add(Y, big.NewInt(1))))
	bad("public key -Q (on the curve, another key)", encodePoint(X, new(big.Int).Sub(P, Y)))
	bad("public key (0, 0) (infinity has no affine encoding)", encodePoint(big.NewInt(0), big.NewInt(0)))
	bad("public key all zero bytes (prefix 0x00)", make([]byte, 65))
	{
		p2 := append([]byte(nil), pub...)
		p2[0] = 0x02
		bad("public key prefix 0x02 with 64 bytes", p2)
		p2[0] = 0x06
		bad("public key prefix 0x06 (hybrid)", p2)
	}
	bad("public key x = p", encodePoint(P, Y))
	{
		// a point whose y is above p once p is added: y + p < 2^256 needs y < 2^256 - p
		lim := new(big.Int).Sub(new(big.Int).Lsh(big.NewInt(1), 256), P)
		for j := int64(0); j < 100000; j++ {
			x := big.NewInt(j)
			y := sqrtP(rhs(x))
			if y == nil {
				continue
			}
			if new(big.Int).Sub(P, y).Cmp(lim) < 0 {
				y = new(big.Int).Sub(P, y)
			}
			if y.Cmp(lim) < 0 {
				bad("public key with y + p (same point mod p, coordinate >= p)", encodePoint(x, new(big.Int).Add(y, P)))
				bad("public key with x small, on the curve (valid key, wrong signer)", encodePoint(x, y))
				break
			}
		}
		for j := int64(0); j < 100000; j++ {
			x := big.NewInt(j)
			if y := sqrtP(rhs(x)); y != nil {
				if x.Cmp(lim) < 0 {
					bad("public key with x + p (coordinate >= p)", encodePoint(new(big.Int).Add(x, P), y))
				}
				break
			}
		}
	}
	bad("public key G (on the curve, another key)", encodePoint(curve.Params().Gx, curve.Params().Gy))

	// Key G (d = 1) and -G (d = n - 1): u1 G and u2 Q are multiples of one
	// point, so additions meet equal or opposite points (the doubling and
	// infinity branches of the addition formulas). Valid signatures from a
	// nonce k: r = x(kG) mod n, s = (e + r d)/k.
	gpub := encodePoint(curve.Params().Gx, curve.Params().Gy)
	ngpub := encodePoint(curve.Params().Gx, new(big.Int).Sub(P, curve.Params().Gy))
	signD := func(dd, e, kk *big.Int) (*big.Int, *big.Int) {
		rx, _ := curve.ScalarBaseMult(digest32(kk))
		rr := new(big.Int).Mod(rx, N)
		ss := new(big.Int).Mul(rr, dd)
		ss.Add(ss, e)
		ss.Mul(ss, new(big.Int).ModInverse(kk, N))
		return rr, ss.Mod(ss, N)
	}
	for j := 0; j < 10; j++ {
		kk := randScalar()
		// key G with e = r: u1 = u2 = k/2
		rx, _ := curve.ScalarBaseMult(digest32(kk))
		e := new(big.Int).Mod(rx, N) // e = r
		rr, ss := signD(big.NewInt(1), e, kk)
		add("edge", "key G, digest = r (u1 = u2: equal points meet)", gpub, digest32(e), sigRS(rr, ss))
		add("edge", "key G, digest = r, high s", gpub, digest32(e), sigRS(rr, new(big.Int).Sub(N, ss)))
		// key -G with a random digest: u1 G + u2 (-G) = (u1 - u2) G
		e2 := new(big.Int).Mod(new(big.Int).SetBytes(randDigest()), N)
		r2, s2 := signD(nm1, e2, kk)
		if s2.Sign() > 0 {
			add("edge", "key -G, random digest (opposite points meet)", ngpub, digest32(e2), sigRS(r2, s2))
		}
		// key -G with e = r: u1 = u2, the result is the point at infinity
		add("edge", "key -G, digest = r (u1 G + u2 Q = O)", ngpub, digest32(rr), sigRS(rr, randScalar()))
	}

	// write
	f, err := os.Create(*outPath)
	must(err)
	w := bufio.NewWriter(f)
	fmt.Fprintln(w, "# SPDX-License-Identifier: AGPL-3.0-only")
	fmt.Fprintln(w, "# ECDSA P-256 / SHA-256 vectors with Go's verdicts (tests/ecdsa-vectors, go run . -out ...).")
	fmt.Fprintln(w, "# kind<TAB>pub<TAB>digest<TAB>sig<TAB>asn1<TAB>immudb<TAB>note; hex; verdicts 1 = accepted.")
	fmt.Fprintln(w, "# asn1: ecdsa.ParseUncompressedPublicKey + ecdsa.VerifyASN1 (strict DER; immu_ecdsa_verify must equal it).")
	fmt.Fprintln(w, "# immudb: elliptic.Unmarshal + encoding/asn1.Unmarshal + ecdsa.Verify, as immudb's signer.Verify.")
	var acc [2]int
	for _, v := range out {
		a, b := verdicts(v.pub, v.dig, v.sig)
		if a != b {
			if !a && b {
				lenient++
			} else {
				must(fmt.Errorf("strict DER accepts what immudb rejects: %s", v.note))
			}
		}
		if v.kind == "valid" && !(a && b) {
			must(fmt.Errorf("a fresh signature does not verify"))
		}
		if a {
			acc[0]++
		}
		if b {
			acc[1]++
		}
		fmt.Fprintf(w, "%s\t%s\t%s\t%s\t%d\t%d\t%s\n", v.kind, hex.EncodeToString(v.pub), hex.EncodeToString(v.dig),
			hex.EncodeToString(v.sig), b2i(a), b2i(b), v.note)
	}
	must(w.Flush())
	must(f.Close())
	fmt.Printf("ecdsa-vectors: %d vectors (valid %d, corrupt %d, edge %d); accepted: asn1 %d, immudb %d; immudb-only (lax DER) %d\n",
		len(out), counts["valid"], counts["corrupt"], counts["edge"], acc[0], acc[1], lenient)
}

func b2i(b bool) int {
	if b {
		return 1
	}
	return 0
}
