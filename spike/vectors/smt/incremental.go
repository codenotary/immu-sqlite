// SPDX-License-Identifier: AGPL-3.0-only

package smt

// Stored is a second implementation that follows decision 6's storage and
// update algorithm (the `_immu_index` rows keyed by depth and path, walk
// down, split on a foreign leaf, rehash bottom-up). The generator checks
// that it agrees with the recursive definition in Tree after every update,
// so the vectors also pin the algorithm the C code implements.
type Stored struct {
	nodes map[string]*storedNode
}

type storedNode struct {
	hash      Hash
	leaf      bool
	keyHash   Hash
	leafValue Hash
}

func NewStored() *Stored { return &Stored{nodes: map[string]*storedNode{}} }

// Path is the first `depth` bits of k, MSB first, in ceil(depth/8) bytes,
// unused bits zero.
func Path(k Hash, depth int) []byte {
	p := make([]byte, (depth+7)/8)
	copy(p, k[:len(p)])
	if r := depth % 8; r != 0 {
		p[len(p)-1] &= byte(0xff << (8 - uint(r)))
	}
	return p
}

func nodeKey(depth int, path []byte) string {
	return string([]byte{byte(depth >> 8), byte(depth)}) + string(path)
}

func (s *Stored) at(depth int, k Hash) *storedNode { return s.nodes[nodeKey(depth, Path(k, depth))] }

func (s *Stored) put(depth int, k Hash, n *storedNode) { s.nodes[nodeKey(depth, Path(k, depth))] = n }

func (s *Stored) childHash(depth int, k Hash, bit int) Hash {
	// Child of the depth-`depth` node on k's path, on side `bit`.
	var c Hash = k
	byteI, shift := depth/8, 7-uint(depth%8)
	if bit == 1 {
		c[byteI] |= 1 << shift
	} else {
		c[byteI] &^= 1 << shift
	}
	if n := s.nodes[nodeKey(depth+1, Path(c, depth+1))]; n != nil {
		return n.hash
	}
	return Empty
}

// Update sets k's leaf value.
func (s *Stored) Update(k, leafValue Hash) {
	leafDepth := 0
	for d := 0; ; d++ {
		n := s.at(d, k)
		if n == nil {
			leafDepth = d
			break
		}
		if !n.leaf {
			continue
		}
		if n.keyHash == k {
			leafDepth = d
			break
		}
		// Foreign leaf K': internal nodes along the common prefix, both
		// leaves one level below it.
		other := n
		c := commonPrefix(k, other.keyHash)
		for j := d; j <= c; j++ {
			s.put(j, k, &storedNode{})
		}
		other.hash = LeafHash(other.keyHash, other.leafValue)
		s.put(c+1, other.keyHash, other)
		leafDepth = c + 1
		break
	}
	s.put(leafDepth, k, &storedNode{leaf: true, keyHash: k, leafValue: leafValue, hash: LeafHash(k, leafValue)})
	for j := leafDepth - 1; j >= 0; j-- {
		s.at(j, k).hash = NodeHash(s.childHash(j, k, 0), s.childHash(j, k, 1))
	}
}

func (s *Stored) Root() Hash {
	if n := s.nodes[nodeKey(0, nil)]; n != nil {
		return n.hash
	}
	return Empty
}

// Rows is the number of stored (non-empty) nodes.
func (s *Stored) Rows() int { return len(s.nodes) }
