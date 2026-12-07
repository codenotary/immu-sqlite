// SPDX-License-Identifier: AGPL-3.0-only
//
// Known-answer vectors for immu-sqlite's current-value index (decision 6 of
// docs/decisions/phase3-4.md): tests/vectors/smt.json. These are
// immu-sqlite's own format, not immudb's. They are produced by the Go
// reference in ./smt and pinned by the C implementation agreeing with it.
package main

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"fmt"
	"math/rand"
	"sort"

	"google.golang.org/protobuf/encoding/protowire"

	"immu-sqlite/spike/vectors/smt"
)

// optHex is hex like hexb, but nil is written as null (constructed K
// values have no immudb key).
type optHex []byte

func (h optHex) MarshalJSON() ([]byte, error) {
	if h == nil {
		return []byte("null"), nil
	}
	return hexb(h).MarshalJSON()
}

type smtLeafVec struct {
	Key       optHex `json:"key"` // immudb key; null when K was constructed directly
	KeyHash   hexb   `json:"key_hash"`
	Tx        uint64 `json:"tx"`
	HValue    hexb   `json:"hvalue"`
	Deleted   bool   `json:"deleted"`
	LeafValue hexb   `json:"leaf_value"`
	LeafHash  hexb   `json:"leaf_hash"`
}

type smtProofVec struct {
	Name         string  `json:"name"`
	Key          optHex  `json:"key"`
	KeyHash      hexb    `json:"key_hash"`
	Kind         int     `json:"kind"`
	KindName     string  `json:"kind_name"`
	Depth        int     `json:"depth"`
	Siblings     []hexb  `json:"siblings"`
	LeafTx       *uint64 `json:"leaf_tx,omitempty"`
	LeafHValue   hexb    `json:"leaf_hvalue,omitempty"`
	LeafDeleted  *bool   `json:"leaf_deleted,omitempty"`
	OtherKeyHash hexb    `json:"other_key_hash,omitempty"`
	OtherValue   hexb    `json:"other_value,omitempty"`
	Protobuf     hexb    `json:"protobuf"`
}

type smtCaseVec struct {
	Name        string        `json:"name"`
	Description string        `json:"description"`
	Root        hexb          `json:"root"`
	StoredRows  int           `json:"stored_rows"`
	Leaves      []smtLeafVec  `json:"leaves"`
	Proofs      []smtProofVec `json:"proofs"`
}

type smtInvalidVec struct {
	Name     string `json:"name"`
	Case     string `json:"case"`
	KeyHash  hexb   `json:"key_hash"`
	Root     hexb   `json:"root"`
	Protobuf hexb   `json:"protobuf"`
	RejectAt string `json:"reject_at"` // "decode" or "verify"
	Reason   string `json:"reason"`
}

type smtOutput struct {
	Generator string          `json:"generator"`
	Spec      string          `json:"spec"`
	Note      string          `json:"note"`
	Cases     []smtCaseVec    `json:"cases"`
	Invalid   []smtInvalidVec `json:"invalid_proofs"`
}

// rowKey is an immudb SQL row key for an INTEGER primary key:
// 02 'R.' dbID(4)=1 tableID(4) indexID(4)=0 80 uint64(v XOR 1<<63).
func rowKey(table uint32, id int64) []byte {
	k := []byte{0x02, 'R', '.'}
	k = binary.BigEndian.AppendUint32(k, 1)
	k = binary.BigEndian.AppendUint32(k, table)
	k = binary.BigEndian.AppendUint32(k, 0)
	k = append(k, 0x80)
	return binary.BigEndian.AppendUint64(k, uint64(id)^(1<<63))
}

// varcharRowKey is the row key for a VARCHAR[n] primary key:
// ... 80 bytes zero-padded to n, len(4).
func varcharRowKey(table uint32, v string, n int) []byte {
	k := rowKey(table, 0)[:16]
	b := make([]byte, n+4)
	copy(b, v)
	binary.BigEndian.PutUint32(b[n:], uint32(len(v)))
	return append(k, b...)
}

func tag(s string) smt.Hash { return sha256.Sum256([]byte("immu-sqlite smt " + s)) }

func flipBit(k smt.Hash, i int) smt.Hash {
	k[i/8] ^= 1 << (7 - uint(i%8))
	return k
}

// smtKey is one key of a case: the immudb key (nil if constructed) and K.
type smtKey struct {
	key []byte
	k   smt.Hash
}

func realKey(table uint32, id int64) smtKey {
	key := rowKey(table, id)
	return smtKey{key, smt.KeyHash(key)}
}

func constructed(k smt.Hash) smtKey { return smtKey{nil, k} }

type smtLeafIn struct {
	key  smtKey
	leaf smt.Leaf
}

type smtProofReq struct {
	name string
	key  smtKey
	kind int // expected kind
}

type smtBuilt struct {
	vec   smtCaseVec
	tree  *smt.Tree
	byK   map[smt.Hash]smt.Leaf
	proof map[string]*smt.Proof
}

func buildSMTCase(name, desc string, leaves []smtLeafIn, reqs []smtProofReq) *smtBuilt {
	t := smt.New()
	byK := map[smt.Hash]smt.Leaf{}
	lv := []smtLeafVec{}
	for _, l := range leaves {
		v := smt.LeafValue(l.leaf.Tx, l.leaf.HValue, l.leaf.Deleted)
		t.Set(l.key.k, v)
		byK[l.key.k] = l.leaf
		lh := smt.LeafHash(l.key.k, v)
		lv = append(lv, smtLeafVec{
			Key: l.key.key, KeyHash: l.key.k[:], Tx: l.leaf.Tx, HValue: l.leaf.HValue[:],
			Deleted: l.leaf.Deleted, LeafValue: v[:], LeafHash: lh[:],
		})
	}
	if t.Len() != len(leaves) {
		must(fmt.Errorf("case %s: duplicate key", name), "smt")
	}
	sort.Slice(lv, func(i, j int) bool { return bytes.Compare(lv[i].KeyHash, lv[j].KeyHash) < 0 })
	root := t.Root()

	// The storage algorithm must agree with the definition after every
	// update, in insertion order and in two other orders.
	for o := 0; o < 3; o++ {
		ord := append([]smtLeafIn(nil), leaves...)
		switch o {
		case 1:
			for i, j := 0, len(ord)-1; i < j; i, j = i+1, j-1 {
				ord[i], ord[j] = ord[j], ord[i]
			}
		case 2:
			r := rand.New(rand.NewSource(int64(len(ord))))
			r.Shuffle(len(ord), func(i, j int) { ord[i], ord[j] = ord[j], ord[i] })
		}
		st := smt.NewStored()
		partial := smt.New()
		for _, l := range ord {
			v := smt.LeafValue(l.leaf.Tx, l.leaf.HValue, l.leaf.Deleted)
			st.Update(l.key.k, v)
			partial.Set(l.key.k, v)
			if o == 0 && len(leaves) <= 64 && st.Root() != partial.Root() {
				must(fmt.Errorf("case %s: stored tree differs from definition", name), "smt")
			}
		}
		if st.Root() != root {
			must(fmt.Errorf("case %s order %d: stored root differs", name, o), "smt")
		}
	}
	st := smt.NewStored()
	for _, l := range leaves {
		st.Update(l.key.k, smt.LeafValue(l.leaf.Tx, l.leaf.HValue, l.leaf.Deleted))
	}

	b := &smtBuilt{tree: t, byK: byK, proof: map[string]*smt.Proof{}}
	b.vec = smtCaseVec{Name: name, Description: desc, Root: root[:], StoredRows: st.Rows(), Leaves: lv}
	for _, r := range reqs {
		var lp *smt.Leaf
		if l, ok := byK[r.key.k]; ok {
			lp = &l
		}
		p, err := t.Prove(r.key.k, lp)
		must(err, "prove "+r.name)
		if p.Kind != r.kind {
			must(fmt.Errorf("case %s proof %s: kind %s, want %s", name, r.name, smt.KindName(p.Kind), smt.KindName(r.kind)), "smt")
		}
		must(smt.Verify(root, r.key.k, p), "verify "+r.name)
		pb := p.Marshal()
		q, err := smt.Unmarshal(pb)
		must(err, "unmarshal "+r.name)
		if !bytes.Equal(q.Marshal(), pb) {
			must(fmt.Errorf("%s: round trip", r.name), "smt")
		}
		checkProtowire(r.name, pb, p)
		pv := smtProofVec{
			Name: r.name, Key: r.key.key, KeyHash: r.key.k[:], Kind: p.Kind, KindName: smt.KindName(p.Kind),
			Depth: len(p.Siblings), Siblings: []hexb{}, Protobuf: pb,
		}
		for i := range p.Siblings {
			pv.Siblings = append(pv.Siblings, p.Siblings[i][:])
		}
		switch p.Kind {
		case smt.Member:
			tx, del := p.LeafTx, p.LeafDeleted
			pv.LeafTx, pv.LeafHValue, pv.LeafDeleted = &tx, p.LeafHValue[:], &del
		case smt.AbsentOtherLeaf:
			pv.OtherKeyHash, pv.OtherValue = p.OtherKeyHash[:], p.OtherValue[:]
		}
		b.vec.Proofs = append(b.vec.Proofs, pv)
		b.proof[r.name] = p
	}
	return b
}

// checkProtowire decodes the canonical bytes with Google's protowire as an
// independent reader and compares every field.
func checkProtowire(name string, b []byte, p *smt.Proof) {
	var sibs [][]byte
	var kind, tx uint64
	var del bool
	var hv, ok6, ov []byte
	last := protowire.Number(0)
	for len(b) > 0 {
		num, typ, n := protowire.ConsumeTag(b)
		if n < 0 || num < last {
			must(fmt.Errorf("%s: protowire tag", name), "smt")
		}
		last = num
		b = b[n:]
		switch typ {
		case protowire.VarintType:
			v, n := protowire.ConsumeVarint(b)
			b = b[n:]
			switch num {
			case 1:
				kind = v
			case 3:
				tx = v
			case 5:
				del = v != 0
			}
		case protowire.BytesType:
			v, n := protowire.ConsumeBytes(b)
			b = b[n:]
			switch num {
			case 2:
				sibs = append(sibs, v)
			case 4:
				hv = v
			case 6:
				ok6 = v
			case 7:
				ov = v
			}
		default:
			must(fmt.Errorf("%s: wire type %d", name, typ), "smt")
		}
	}
	good := int(kind) == p.Kind && tx == p.LeafTx && del == p.LeafDeleted && len(sibs) == len(p.Siblings)
	for i := range sibs {
		good = good && bytes.Equal(sibs[i], p.Siblings[i][:])
	}
	switch p.Kind {
	case smt.Member:
		good = good && bytes.Equal(hv, p.LeafHValue[:]) && ok6 == nil && ov == nil
	case smt.AbsentOtherLeaf:
		good = good && bytes.Equal(ok6, p.OtherKeyHash[:]) && bytes.Equal(ov, p.OtherValue[:]) && hv == nil
	default:
		good = good && hv == nil && ok6 == nil && ov == nil
	}
	if !good {
		must(fmt.Errorf("%s: protowire decode differs", name), "smt")
	}
}

func smtVectors() smtOutput {
	var cases []*smtBuilt
	add := func(b *smtBuilt) *smtBuilt { cases = append(cases, b); return b }
	hv := func(s string) smt.Hash { return tag(s) }

	add(buildSMTCase("empty", "No keys: root is 32 zero bytes; any key is ABSENT_EMPTY at depth 0 (protobuf 0802)",
		nil,
		[]smtProofReq{{"absent_orders_1", realKey(1, 1), smt.AbsentEmpty}}))

	k1 := realKey(1, 1)
	add(buildSMTCase("one_key", "One key: root = leaf_hash(K, leaf_value); proofs have no siblings",
		[]smtLeafIn{{k1, smt.Leaf{Tx: 3, HValue: hv("one_key 1")}}},
		[]smtProofReq{
			{"member_orders_1", k1, smt.Member},
			{"absent_orders_2", realKey(1, 2), smt.AbsentOtherLeaf},
		}))

	// Found once by brute force over orders ids 1..2^23 (stdlib search,
	// not part of the generator): the longest common K prefix, 46 bits.
	ra, rb := realKey(1, 976564), realKey(1, 7467950)
	if c := smt.CommonPrefix(ra.k, rb.k); c != 46 {
		must(fmt.Errorf("long prefix pair shares %d bits, want 46", c), "smt")
	}
	add(buildSMTCase("two_keys_long_prefix_real",
		"Real row keys orders id 976564 and 7467950 whose K share the first 46 bits: both leaves at depth 47, siblings 0..45 empty",
		[]smtLeafIn{
			{ra, smt.Leaf{Tx: 10, HValue: hv("long a")}},
			{rb, smt.Leaf{Tx: 11, HValue: hv("long b")}},
		},
		[]smtProofReq{
			{"member_orders_976564", ra, smt.Member},
			{"member_orders_7467950", rb, smt.Member},
			{"absent_orders_1", k1, smt.AbsentEmpty},
		}))

	c1 := constructed(tag("constructed 255"))
	c2 := constructed(flipBit(c1.k, 255))
	c3 := constructed(flipBit(c1.k, 200))
	add(buildSMTCase("two_keys_255_bit_prefix",
		"Constructed K values (no immudb key) that differ only in bit 255: leaves at depth 256, the maximum; second leaf deleted",
		[]smtLeafIn{
			{c1, smt.Leaf{Tx: 1, HValue: hv("c1")}},
			{c2, smt.Leaf{Tx: 2, HValue: hv("c2"), Deleted: true}},
		},
		[]smtProofReq{
			{"member_c1", c1, smt.Member},
			{"member_c2_deleted", c2, smt.Member},
			{"absent_c1_bit200_flipped", c3, smt.AbsentEmpty},
		}))

	pa := constructed(tag("constructed prefix 100"))
	pb := constructed(flipBit(pa.k, 100))
	pc := constructed(flipBit(pa.k, 150))
	pd := constructed(flipBit(pa.k, 50))
	add(buildSMTCase("constructed_prefix_100",
		"Constructed A, B = A with bit 100 flipped (leaves at depth 101); C = A with bit 150 flipped is ABSENT_OTHER_LEAF (A) at depth 101; D = A with bit 50 flipped is ABSENT_EMPTY at depth 51",
		[]smtLeafIn{
			{pa, smt.Leaf{Tx: 5, HValue: hv("A")}},
			{pb, smt.Leaf{Tx: 6, HValue: hv("B")}},
		},
		[]smtProofReq{
			{"member_a", pa, smt.Member},
			{"absent_c_other_leaf_a", pc, smt.AbsentOtherLeaf},
			{"absent_d_empty", pd, smt.AbsentEmpty},
		}))

	five := func(mod func(id int64, l *smt.Leaf)) []smtLeafIn {
		var ls []smtLeafIn
		for id := int64(1); id <= 5; id++ {
			l := smt.Leaf{Tx: uint64(id), HValue: hv(fmt.Sprintf("five %d v1", id))}
			if mod != nil {
				mod(id, &l)
			}
			ls = append(ls, smtLeafIn{realKey(1, id), l})
		}
		return ls
	}
	k3 := realKey(1, 3)
	k2 := realKey(1, 2)
	before := add(buildSMTCase("update_before", "orders ids 1..5, tx = id, live",
		five(nil),
		[]smtProofReq{{"member_orders_3", k3, smt.Member}, {"member_orders_2", k2, smt.Member}}))
	upd := func(id int64, l *smt.Leaf) {
		if id == 3 {
			l.Tx, l.HValue = 9, hv("five 3 v2")
		}
	}
	after := add(buildSMTCase("update_after", "update_before with orders id 3 rewritten in tx 9 (new hvalue): only that leaf value changes",
		five(upd),
		[]smtProofReq{{"member_orders_3", k3, smt.Member}}))
	del := add(buildSMTCase("delete_after",
		"update_after with orders id 2 deleted in tx 10: same hvalue as its last value (an immudb delete stores the last row value), deleted = 1",
		five(func(id int64, l *smt.Leaf) {
			upd(id, l)
			if id == 2 {
				l.Tx, l.Deleted = 10, true
			}
		}),
		[]smtProofReq{{"member_orders_2_deleted", k2, smt.Member}}))

	var big []smtLeafIn
	for id := int64(1); id <= 1000; id++ {
		big = append(big, smtLeafIn{realKey(1, id), smt.Leaf{
			Tx: uint64(1 + id%50), HValue: hv(fmt.Sprintf("1000 %d", id)), Deleted: id%7 == 0,
		}})
	}
	bt := smt.New()
	for _, l := range big {
		bt.Set(l.key.k, smt.LeafValue(l.leaf.Tx, l.leaf.HValue, l.leaf.Deleted))
	}
	reqs := []smtProofReq{
		{"member_orders_1", k1, smt.Member},
		{"member_orders_7_deleted", realKey(1, 7), smt.Member},
		{"member_orders_1000", realKey(1, 1000), smt.Member},
	}
	// First ids above 1000 that give each absence kind.
	var gotEmpty, gotOther bool
	for id := int64(1001); !gotEmpty || !gotOther; id++ {
		k := realKey(1, id)
		p, err := bt.Prove(k.k, nil)
		must(err, "prove absent")
		if p.Kind == smt.AbsentEmpty && !gotEmpty {
			reqs = append(reqs, smtProofReq{fmt.Sprintf("absent_empty_orders_%d", id), k, smt.AbsentEmpty})
			gotEmpty = true
		}
		if p.Kind == smt.AbsentOtherLeaf && !gotOther {
			reqs = append(reqs, smtProofReq{fmt.Sprintf("absent_other_leaf_orders_%d", id), k, smt.AbsentOtherLeaf})
			gotOther = true
		}
	}
	bigCase := add(buildSMTCase("keys_1000",
		"orders ids 1..1000: tx = 1 + id%50, hvalue = sha256(\"immu-sqlite smt 1000 \" + id), deleted = (id%7 == 0)",
		big, reqs))

	// Invalid proofs.
	var inv []smtInvalidVec
	addInv := func(name string, c *smtBuilt, k smt.Hash, pb []byte, at, reason string) {
		_, derr := smt.Unmarshal(pb)
		var verr error
		if derr == nil {
			p, _ := smt.Unmarshal(pb)
			verr = smt.Verify([32]byte(c.vec.Root), k, p)
		}
		switch {
		case at == "decode" && derr == nil:
			must(fmt.Errorf("invalid %s: decodes", name), "smt")
		case at == "verify" && (derr != nil || verr == nil):
			must(fmt.Errorf("invalid %s: decode %v verify %v", name, derr, verr), "smt")
		}
		inv = append(inv, smtInvalidVec{Name: name, Case: c.vec.Name, KeyHash: k[:], Root: c.vec.Root, Protobuf: pb, RejectAt: at, Reason: reason})
	}
	cp := func(p *smt.Proof) *smt.Proof {
		q := *p
		q.Siblings = append([]smt.Hash(nil), p.Siblings...)
		return &q
	}
	m1 := bigCase.proof["member_orders_1"]
	q := cp(m1)
	q.LeafDeleted = true
	addInv("member_deleted_flipped", bigCase, k1.k, q.Marshal(), "verify", "leaf_deleted set on a live leaf")
	q = cp(m1)
	q.LeafTx++
	addInv("member_tx_changed", bigCase, k1.k, q.Marshal(), "verify", "leaf_tx one higher")
	q = cp(m1)
	q.LeafHValue[0] ^= 1
	addInv("member_hvalue_changed", bigCase, k1.k, q.Marshal(), "verify", "leaf_hvalue first byte changed")
	q = cp(m1)
	q.Siblings[0][31] ^= 1
	addInv("member_sibling_changed", bigCase, k1.k, q.Marshal(), "verify", "siblings[0] last byte changed")
	q = cp(m1)
	q.Siblings = q.Siblings[:len(q.Siblings)-1]
	addInv("member_sibling_dropped", bigCase, k1.k, q.Marshal(), "verify", "last sibling removed")
	addInv("member_wrong_key", bigCase, realKey(1, 2).k, m1.Marshal(), "verify", "valid proof for orders id 1 checked for K of orders id 2")
	addInv("stale_member_after_update", after, k3.k, before.proof["member_orders_3"].Marshal(), "verify",
		"proof from update_before checked against the update_after root")
	addInv("live_member_after_delete", del, k2.k, before.proof["member_orders_2"].Marshal(), "verify",
		"pre-delete (live) proof for orders id 2 checked against the delete_after root")
	// A member leaf disguised as absence would hash to the root: the
	// verifier must reject other_key_hash == K.
	one := cases[1]
	ol := one.byK[k1.k]
	disguised := &smt.Proof{Kind: smt.AbsentOtherLeaf, OtherKeyHash: k1.k, OtherValue: smt.LeafValue(ol.Tx, ol.HValue, ol.Deleted)}
	addInv("absent_other_leaf_is_k", one, k1.k, disguised.Marshal(), "verify", "other_key_hash equals K (the key is present; this would otherwise hash to the root)")
	pcCase := cases[4]
	cpf := cp(pcCase.proof["absent_c_other_leaf_a"])
	bl := pcCase.byK[pb.k]
	cpf.OtherKeyHash, cpf.OtherValue = pb.k, smt.LeafValue(bl.Tx, bl.HValue, bl.Deleted)
	addInv("absent_other_leaf_prefix_mismatch", pcCase, pc.k, cpf.Marshal(), "verify", "other leaf B differs from K within the first d = 101 bits")
	ae := cases[0].proof["absent_orders_1"]
	addInv("absent_empty_against_nonempty_root", one, k1.k, ae.Marshal(), "verify", "empty-tree proof for a present key")

	// Decoder rejections (non-canonical or malformed bytes).
	mb := m1.Marshal()
	addInv("decode_deleted_false_explicit", bigCase, k1.k, append(append([]byte(nil), mb...), 0x28, 0x00), "decode", "field 5 written as 0 (proto3 default must be omitted)")
	addInv("decode_unknown_field", bigCase, k1.k, append(append([]byte(nil), mb...), 0x40, 0x01), "decode", "unknown field 8")
	short := []byte{0x08, 0x02, 0x12, 0x1f}
	short = append(short, make([]byte, 31)...)
	addInv("decode_sibling_31_bytes", cases[0], k1.k, short, "decode", "sibling of 31 bytes")
	addInv("decode_kind_missing", cases[0], k1.k, []byte{}, "decode", "empty message (kind is required)")
	addInv("decode_kind_4", cases[0], k1.k, []byte{0x08, 0x04}, "decode", "unknown kind 4")
	addInv("decode_absent_empty_with_leaf_tx", cases[0], k1.k, []byte{0x08, 0x02, 0x18, 0x01}, "decode", "ABSENT_EMPTY carrying leaf_tx")
	// Fields out of order: hvalue (4) before siblings (2).
	ooo := []byte{0x08, 0x01, 0x18}
	ooo = protowire.AppendVarint(ooo, m1.LeafTx)
	ooo = protowire.AppendBytes(append(ooo, 0x22), m1.LeafHValue[:])
	for i := range m1.Siblings {
		ooo = protowire.AppendBytes(append(ooo, 0x12), m1.Siblings[i][:])
	}
	addInv("decode_fields_out_of_order", bigCase, k1.k, ooo, "decode", "fields 3 and 4 before the siblings")
	many := []byte{0x08, 0x02}
	for i := 0; i < 257; i++ {
		many = protowire.AppendBytes(append(many, 0x12), make([]byte, 32))
	}
	addInv("decode_257_siblings", cases[0], k1.k, many, "decode", "more than 256 siblings")
	nm := append([]byte{0x08, 0x82, 0x00}, mb[2:]...)
	addInv("decode_non_minimal_varint", bigCase, k1.k, nm, "decode", "kind written as a two-byte varint")

	out := smtOutput{
		Generator: "spike/vectors smt_vectors.go (go run .), reference spike/vectors/smt",
		Spec:      "docs/decisions/phase3-4.md, decision 6",
		Note: "immu-sqlite's own format, not immudb's: pinned by two independent implementations " +
			"(Go reference and C) agreeing, not by immudb",
	}
	for _, c := range cases {
		out.Cases = append(out.Cases, c.vec)
	}
	out.Invalid = inv
	return out
}
