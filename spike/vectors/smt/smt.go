// SPDX-License-Identifier: AGPL-3.0-only
//
// Package smt is the Go reference implementation of immu-sqlite's
// current-value index: the compact sparse Merkle tree of
// docs/decisions/phase3-4.md, decision 6, and its proof message
// ImmuIndexProof. Standard library only; written from the spec, not from
// the C code, so the two implementations can pin each other.
//
// Throwaway spike code (never shipped). It lives in its own module so both
// spike/vectors (vector generator) and spike/replicate (Gate idx) can use it
// without pulling each other's dependencies.
package smt

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"sort"
)

// Hash is a SHA-256 digest.
type Hash = [32]byte

// Empty is the hash of an empty subtree and the root of the empty tree.
var Empty Hash

const (
	prefixLeaf = 0x02
	prefixNode = 0x03
)

// Proof kinds (ImmuIndexProof.kind).
const (
	Member          = 1
	AbsentEmpty     = 2
	AbsentOtherLeaf = 3
)

// KindName gives the enum name used in the vectors.
func KindName(k int) string {
	switch k {
	case Member:
		return "MEMBER"
	case AbsentEmpty:
		return "ABSENT_EMPTY"
	case AbsentOtherLeaf:
		return "ABSENT_OTHER_LEAF"
	}
	return fmt.Sprintf("UNKNOWN_%d", k)
}

// KeyHash is K = SHA-256(immudb key).
func KeyHash(key []byte) Hash { return sha256.Sum256(key) }

// LeafValue = SHA-256(tx_id(8, BE) || hvalue(32) || deleted(1)).
func LeafValue(tx uint64, hvalue Hash, deleted bool) Hash {
	var b [41]byte
	binary.BigEndian.PutUint64(b[:8], tx)
	copy(b[8:40], hvalue[:])
	if deleted {
		b[40] = 1
	}
	return sha256.Sum256(b[:])
}

// LeafHash = SHA-256(0x02 || K || leaf_value).
func LeafHash(k, leafValue Hash) Hash {
	var b [65]byte
	b[0] = prefixLeaf
	copy(b[1:33], k[:])
	copy(b[33:], leafValue[:])
	return sha256.Sum256(b[:])
}

// NodeHash = SHA-256(0x03 || left || right).
func NodeHash(l, r Hash) Hash {
	var b [65]byte
	b[0] = prefixNode
	copy(b[1:33], l[:])
	copy(b[33:], r[:])
	return sha256.Sum256(b[:])
}

// Bit returns bit i of K, MSB first: bit (7 - i%8) of byte i/8. 0 = left.
func Bit(k Hash, i int) int { return int(k[i/8]>>(7-uint(i%8))) & 1 }

// commonPrefix is the number of leading bits a and b share (256 if equal).
func commonPrefix(a, b Hash) int {
	for i := 0; i < 256; i++ {
		if Bit(a, i) != Bit(b, i) {
			return i
		}
	}
	return 256
}

// CommonPrefix is exported for the vector generator.
func CommonPrefix(a, b Hash) int { return commonPrefix(a, b) }

// Tree is the set of (K, leaf_value) pairs. The root depends only on that
// set, never on insertion order.
type Tree struct {
	leaves map[Hash]Hash
}

func New() *Tree { return &Tree{leaves: map[Hash]Hash{}} }

// Set inserts K or replaces its leaf value. Keys are never removed: an
// immudb delete is an entry, recorded with deleted = 1.
func (t *Tree) Set(k, leafValue Hash) { t.leaves[k] = leafValue }

func (t *Tree) Len() int { return len(t.leaves) }

func (t *Tree) Get(k Hash) (Hash, bool) { v, ok := t.leaves[k]; return v, ok }

func (t *Tree) sortedKeys() []Hash {
	ks := make([]Hash, 0, len(t.leaves))
	for k := range t.leaves {
		ks = append(ks, k)
	}
	sort.Slice(ks, func(i, j int) bool { return bytes.Compare(ks[i][:], ks[j][:]) < 0 })
	return ks
}

// split divides keys (all sharing their first `depth` bits) by bit `depth`.
func split(keys []Hash, depth int) (left, right []Hash) {
	for _, k := range keys {
		if Bit(k, depth) == 0 {
			left = append(left, k)
		} else {
			right = append(right, k)
		}
	}
	return
}

// subtree hashes the subtree at `depth` holding exactly `keys`:
// empty for none, the leaf hash for one, else a node over both halves.
func (t *Tree) subtree(keys []Hash, depth int) Hash {
	switch len(keys) {
	case 0:
		return Empty
	case 1:
		return LeafHash(keys[0], t.leaves[keys[0]])
	}
	if depth >= 256 {
		panic("smt: distinct keys share 256 bits")
	}
	l, r := split(keys, depth)
	return NodeHash(t.subtree(l, depth+1), t.subtree(r, depth+1))
}

// Root is subtree(all keys) at depth 0; 32 zero bytes for the empty tree.
func (t *Tree) Root() Hash { return t.subtree(t.sortedKeys(), 0) }

// Proof is ImmuIndexProof.
type Proof struct {
	Kind         int
	Siblings     []Hash // siblings[i] = hash of the off-path child of the depth-i node
	LeafTx       uint64 // MEMBER
	LeafHValue   Hash   // MEMBER
	LeafDeleted  bool   // MEMBER
	OtherKeyHash Hash   // ABSENT_OTHER_LEAF
	OtherValue   Hash   // ABSENT_OTHER_LEAF (leaf_value of the other key)
}

// Leaf is what a caller knows about a key's latest entry; the tree keeps
// only leaf values, so MEMBER proofs need the inputs from the caller.
type Leaf struct {
	Tx      uint64
	HValue  Hash
	Deleted bool
}

// Prove builds the proof for K. For MEMBER the leaf inputs come from leaf,
// which must hash to the stored leaf value.
func (t *Tree) Prove(k Hash, leaf *Leaf) (*Proof, error) {
	keys := t.sortedKeys()
	p := &Proof{}
	for depth := 0; ; depth++ {
		switch len(keys) {
		case 0:
			p.Kind = AbsentEmpty
			return p, nil
		case 1:
			if keys[0] == k {
				if leaf == nil || LeafValue(leaf.Tx, leaf.HValue, leaf.Deleted) != t.leaves[k] {
					return nil, errors.New("smt: member proof needs the leaf inputs of the stored value")
				}
				p.Kind, p.LeafTx, p.LeafHValue, p.LeafDeleted = Member, leaf.Tx, leaf.HValue, leaf.Deleted
				return p, nil
			}
			p.Kind, p.OtherKeyHash, p.OtherValue = AbsentOtherLeaf, keys[0], t.leaves[keys[0]]
			return p, nil
		}
		l, r := split(keys, depth)
		if Bit(k, depth) == 0 {
			p.Siblings = append(p.Siblings, t.subtree(r, depth+1))
			keys = l
		} else {
			p.Siblings = append(p.Siblings, t.subtree(l, depth+1))
			keys = r
		}
	}
}

// Verify checks p for K against root (decision 6, "Verification").
func Verify(root, k Hash, p *Proof) error {
	d := len(p.Siblings)
	if d > 256 {
		return errors.New("more than 256 siblings")
	}
	var h Hash
	switch p.Kind {
	case Member:
		h = LeafHash(k, LeafValue(p.LeafTx, p.LeafHValue, p.LeafDeleted))
	case AbsentEmpty:
		h = Empty
	case AbsentOtherLeaf:
		if p.OtherKeyHash == k {
			return errors.New("other_key_hash equals K")
		}
		if commonPrefix(p.OtherKeyHash, k) < d {
			return errors.New("other_key_hash differs from K within the first d bits")
		}
		h = LeafHash(p.OtherKeyHash, p.OtherValue)
	default:
		return fmt.Errorf("unknown kind %d", p.Kind)
	}
	for i := d - 1; i >= 0; i-- {
		if Bit(k, i) == 0 {
			h = NodeHash(h, p.Siblings[i])
		} else {
			h = NodeHash(p.Siblings[i], h)
		}
	}
	if h != root {
		return errors.New("root mismatch")
	}
	return nil
}

// ---- ImmuIndexProof protobuf, canonical form ----
//
// Fields in number order, proto3 defaults omitted (kind is never 0; field 5
// only when true; fields 3-7 only for their kind), siblings as repeated
// bytes (one length-delimited field 2 per sibling, each 32 bytes, an empty
// sibling written as 32 zero bytes).

func appendVarint(b []byte, v uint64) []byte {
	for v >= 0x80 {
		b = append(b, byte(v)|0x80)
		v >>= 7
	}
	return append(b, byte(v))
}

func appendBytes(b []byte, field int, v []byte) []byte {
	b = appendVarint(b, uint64(field<<3|2))
	b = appendVarint(b, uint64(len(v)))
	return append(b, v...)
}

// Marshal encodes p canonically.
func (p *Proof) Marshal() []byte {
	var b []byte
	b = appendVarint(b, 1<<3|0)
	b = appendVarint(b, uint64(p.Kind))
	for i := range p.Siblings {
		b = appendBytes(b, 2, p.Siblings[i][:])
	}
	switch p.Kind {
	case Member:
		if p.LeafTx != 0 {
			b = appendVarint(b, 3<<3|0)
			b = appendVarint(b, p.LeafTx)
		}
		b = appendBytes(b, 4, p.LeafHValue[:])
		if p.LeafDeleted {
			b = append(b, 5<<3|0, 1)
		}
	case AbsentOtherLeaf:
		b = appendBytes(b, 6, p.OtherKeyHash[:])
		b = appendBytes(b, 7, p.OtherValue[:])
	}
	return b
}

func readVarint(b []byte) (uint64, int, error) {
	var v uint64
	for i := 0; i < len(b) && i < 10; i++ {
		v |= uint64(b[i]&0x7f) << (7 * uint(i))
		if b[i] < 0x80 {
			if i > 0 && b[i] == 0 {
				return 0, 0, errors.New("non-minimal varint")
			}
			if i == 9 && b[i] > 1 {
				return 0, 0, errors.New("varint overflow")
			}
			return v, i + 1, nil
		}
	}
	return 0, 0, errors.New("truncated varint")
}

// Unmarshal decodes the canonical form strictly: known fields only, in
// number order, the right wire types, 32-byte hashes, exactly the fields of
// the kind, and Marshal(Unmarshal(b)) == b.
func Unmarshal(b []byte) (*Proof, error) {
	p := &Proof{}
	last := 0
	seen := map[int]bool{}
	for i := 0; i < len(b); {
		tag, n, err := readVarint(b[i:])
		if err != nil {
			return nil, err
		}
		i += n
		field, wt := int(tag>>3), int(tag&7)
		if field < last || (field == last && field != 2) {
			return nil, fmt.Errorf("field %d out of order or repeated", field)
		}
		last = field
		seen[field] = true
		switch field {
		case 1, 3, 5:
			if wt != 0 {
				return nil, fmt.Errorf("field %d: wire type %d", field, wt)
			}
			v, n, err := readVarint(b[i:])
			if err != nil {
				return nil, err
			}
			i += n
			switch field {
			case 1:
				if v < 1 || v > 3 {
					return nil, fmt.Errorf("kind %d", v)
				}
				p.Kind = int(v)
			case 3:
				p.LeafTx = v
			case 5:
				if v != 1 {
					return nil, errors.New("leaf_deleted must be omitted when false and 1 when true")
				}
				p.LeafDeleted = true
			}
		case 2, 4, 6, 7:
			if wt != 2 {
				return nil, fmt.Errorf("field %d: wire type %d", field, wt)
			}
			l, n, err := readVarint(b[i:])
			if err != nil {
				return nil, err
			}
			i += n
			if l != 32 || i+32 > len(b) {
				return nil, fmt.Errorf("field %d: length %d, want 32", field, l)
			}
			var h Hash
			copy(h[:], b[i:i+32])
			i += 32
			switch field {
			case 2:
				if len(p.Siblings) == 256 {
					return nil, errors.New("more than 256 siblings")
				}
				p.Siblings = append(p.Siblings, h)
			case 4:
				p.LeafHValue = h
			case 6:
				p.OtherKeyHash = h
			case 7:
				p.OtherValue = h
			}
		default:
			return nil, fmt.Errorf("unknown field %d", field)
		}
	}
	switch p.Kind {
	case Member:
		if !seen[3] || !seen[4] || seen[6] || seen[7] {
			return nil, errors.New("MEMBER needs fields 3 and 4 and no 6, 7")
		}
	case AbsentEmpty:
		if seen[3] || seen[4] || seen[5] || seen[6] || seen[7] {
			return nil, errors.New("ABSENT_EMPTY carries only fields 1 and 2")
		}
	case AbsentOtherLeaf:
		if seen[3] || seen[4] || seen[5] || !seen[6] || !seen[7] {
			return nil, errors.New("ABSENT_OTHER_LEAF needs fields 6 and 7 and no 3-5")
		}
	default:
		return nil, errors.New("missing kind")
	}
	if !bytes.Equal(p.Marshal(), b) {
		return nil, errors.New("not canonical")
	}
	return p, nil
}

// ---- transaction metadata carrying the root (decision 5) ----

// MetadataKey is the single schema.Metadata key immu-sqlite writes.
const MetadataKey = "immu.idx"

// RootTag is the tag byte before the root (0x01 = sparse Merkle tree v1).
const RootTag = 0x01

// MetadataValue = lowercase_hex(0x01 || root), 66 ASCII bytes.
func MetadataValue(root Hash) string {
	return hex.EncodeToString(append([]byte{RootTag}, root[:]...))
}

// Extra is the schema.Metadata encoding of the one entry, built by hand:
// (len(key)-1) || (len(value)-1) || key || value = 07 41 "immu.idx" value.
func Extra(root Hash) []byte {
	k, v := []byte(MetadataKey), []byte(MetadataValue(root))
	b := []byte{byte(len(k) - 1), byte(len(v) - 1)}
	return append(append(b, k...), v...)
}

// TxMd is transaction metadata holding only extra: 01 || len(2) || extra.
func TxMd(root Hash) []byte {
	e := Extra(root)
	b := []byte{0x01, byte(len(e) >> 8), byte(len(e))}
	return append(b, e...)
}

// ParseExtra is the strict reader the C verifier must match: exactly one
// entry, key "immu.idx", 66 lowercase hex characters, tag 01.
func ParseExtra(extra []byte) (Hash, error) {
	var root Hash
	if len(extra) != 76 || extra[0] != 7 || extra[1] != 65 || string(extra[2:10]) != MetadataKey {
		return root, errors.New("extra is not exactly one immu.idx entry")
	}
	v := extra[10:]
	for _, c := range v {
		if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'f') {
			return root, errors.New("value is not lowercase hex")
		}
	}
	raw, _ := hex.DecodeString(string(v))
	if raw[0] != RootTag {
		return root, fmt.Errorf("tag %02x", raw[0])
	}
	copy(root[:], raw[1:])
	return root, nil
}
