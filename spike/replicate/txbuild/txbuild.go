// SPDX-License-Identifier: AGPL-3.0-only
//
// Package txbuild builds immudb transactions without immudb's code: header,
// entries, Eh, Alh, export bytes, the append-only tree, and the SQL row and
// catalog encodings. Standard library only; it must not import immudb.
//
// Throwaway Gate A spike code. Layouts come from docs/plan.md and the Gate F
// vectors in tests/vectors, and are checked against those vectors.
package txbuild

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"fmt"
	"math"
	"sort"
)

type Hash = [32]byte

// SQLPrefix is the key prefix of immudb's SQL engine inside a server database.
const SQLPrefix = 0x02

// DatabaseID is the fixed database id immudb writes into SQL keys.
const DatabaseID = 1

// Entry is one key written in a transaction.
type Entry struct {
	Key   []byte
	Md    []byte // KV metadata bytes; nil = none
	Value []byte
}

// MdDeleted is KV metadata carrying only the deleted attribute (code 0).
var MdDeleted = []byte{0x00}

// Header is a version 1 transaction header.
type Header struct {
	ID       uint64
	Ts       int64
	BlTxID   uint64
	BlRoot   Hash
	PrevAlh  Hash
	TxMd     []byte
	NEntries int
	Eh       Hash
}

func (e *Entry) HValue() Hash { return sha256.Sum256(e.Value) }

// Digest is the entry digest for header version 1:
// mdLen(2) + md + keyLen(2) + key + sha256(value).
func (e *Entry) Digest() Hash {
	hv := e.HValue()
	b := make([]byte, 0, 4+len(e.Md)+len(e.Key)+32)
	b = binary.BigEndian.AppendUint16(b, uint16(len(e.Md)))
	b = append(b, e.Md...)
	b = binary.BigEndian.AppendUint16(b, uint16(len(e.Key)))
	b = append(b, e.Key...)
	b = append(b, hv[:]...)
	return sha256.Sum256(b)
}

func leafHash(d Hash) Hash {
	var b [33]byte
	b[0] = 0x00
	copy(b[1:], d[:])
	return sha256.Sum256(b[:])
}

func nodeHash(l, r Hash) Hash {
	var b [65]byte
	b[0] = 0x01
	copy(b[1:], l[:])
	copy(b[33:], r[:])
	return sha256.Sum256(b[:])
}

// MerkleRoot is the RFC 6962 tree head over leaf data items that are
// already 32-byte values: leaf = sha256(0x00 + d), node = sha256(0x01 + l + r).
func MerkleRoot(items []Hash) Hash {
	switch len(items) {
	case 0:
		return Hash{}
	case 1:
		return leafHash(items[0])
	}
	k := 1
	for k*2 < len(items) {
		k *= 2
	}
	return nodeHash(MerkleRoot(items[:k]), MerkleRoot(items[k:]))
}

// Eh is the root of the hash tree over the entry digests, in entry order.
func Eh(entries []Entry) Hash {
	ds := make([]Hash, len(entries))
	for i := range entries {
		ds[i] = entries[i].Digest()
	}
	return MerkleRoot(ds)
}

// Bytes is the serialized header: id + PrevAlh + ts + version + mdLen + md +
// nentries + Eh + BlTxID + BlRoot.
func (h *Header) Bytes() []byte {
	b := make([]byte, 0, 128+len(h.TxMd))
	b = binary.BigEndian.AppendUint64(b, h.ID)
	b = append(b, h.PrevAlh[:]...)
	b = binary.BigEndian.AppendUint64(b, uint64(h.Ts))
	b = binary.BigEndian.AppendUint16(b, 1)
	b = binary.BigEndian.AppendUint16(b, uint16(len(h.TxMd)))
	b = append(b, h.TxMd...)
	b = binary.BigEndian.AppendUint32(b, uint32(h.NEntries))
	b = append(b, h.Eh[:]...)
	b = binary.BigEndian.AppendUint64(b, h.BlTxID)
	b = append(b, h.BlRoot[:]...)
	return b
}

// InnerHash = sha256(ts + version + mdLen + md + nentries + Eh + BlTxID + BlRoot).
func (h *Header) InnerHash() Hash {
	b := make([]byte, 0, 96+len(h.TxMd))
	b = binary.BigEndian.AppendUint64(b, uint64(h.Ts))
	b = binary.BigEndian.AppendUint16(b, 1)
	b = binary.BigEndian.AppendUint16(b, uint16(len(h.TxMd)))
	b = append(b, h.TxMd...)
	b = binary.BigEndian.AppendUint32(b, uint32(h.NEntries))
	b = append(b, h.Eh[:]...)
	b = binary.BigEndian.AppendUint64(b, h.BlTxID)
	b = append(b, h.BlRoot[:]...)
	return sha256.Sum256(b)
}

// Alh = sha256(id + PrevAlh + InnerHash).
func (h *Header) Alh() Hash {
	ih := h.InnerHash()
	b := make([]byte, 0, 72)
	b = binary.BigEndian.AppendUint64(b, h.ID)
	b = append(b, h.PrevAlh[:]...)
	b = append(b, ih[:]...)
	return sha256.Sum256(b)
}

// Export serializes a transaction in immudb's export format:
// hdrLen(4) + header, then per entry keyLen(2) key mdLen(2) md valueLen(4)
// value, then the trailer 0x0001 + truncated flag (0).
func Export(h *Header, entries []Entry) []byte {
	hb := h.Bytes()
	b := make([]byte, 0, 4+len(hb)+64*len(entries)+3)
	b = binary.BigEndian.AppendUint32(b, uint32(len(hb)))
	b = append(b, hb...)
	for _, e := range entries {
		b = binary.BigEndian.AppendUint16(b, uint16(len(e.Key)))
		b = append(b, e.Key...)
		b = binary.BigEndian.AppendUint16(b, uint16(len(e.Md)))
		b = append(b, e.Md...)
		b = binary.BigEndian.AppendUint32(b, uint32(len(e.Value)))
		b = append(b, e.Value...)
	}
	b = append(b, 0x00, 0x01, 0x00)
	return b
}

// TxMdExtra is transaction metadata holding only the extra attribute:
// code 0x01 + length(2) + bytes. immudb allows up to 256 bytes.
func TxMdExtra(extra []byte) []byte {
	b := []byte{0x01}
	b = binary.BigEndian.AppendUint16(b, uint16(len(extra)))
	return append(b, extra...)
}

// SortByKey orders entries byte-wise by key, as the plan's finalize step does.
func SortByKey(entries []Entry) []Entry {
	out := append([]Entry(nil), entries...)
	sort.Slice(out, func(i, j int) bool { return bytes.Compare(out[i].Key, out[j].Key) < 0 })
	return out
}

// Ledger chains transactions: it keeps every Alh and assigns ids, PrevAlh,
// BlTxID = id - 1 and BlRoot.
type Ledger struct {
	Alhs []Hash
}

// Tx is a built transaction.
type Tx struct {
	Header  Header
	Entries []Entry
	Alh     Hash
	Export  []byte
	// TreeRoot is the append-only tree root over Alh 1..ID after this tx.
	TreeRoot Hash
}

func (l *Ledger) Append(ts int64, txMd []byte, entries []Entry) (*Tx, error) {
	if len(entries) == 0 {
		return nil, fmt.Errorf("transaction without entries")
	}
	seen := map[string]bool{}
	for _, e := range entries {
		if seen[string(e.Key)] {
			return nil, fmt.Errorf("duplicate key in transaction: %x", e.Key)
		}
		seen[string(e.Key)] = true
	}
	id := uint64(len(l.Alhs)) + 1
	h := Header{ID: id, Ts: ts, BlTxID: id - 1, TxMd: txMd, NEntries: len(entries)}
	if id > 1 {
		h.PrevAlh = l.Alhs[id-2]
		h.BlRoot = MerkleRoot(l.Alhs)
	} else {
		// immudb's genesis: PrevAlh of tx 1 is sha256 of the empty string,
		// not zero bytes (found by the Gate F vectors). BlRoot stays zero.
		h.PrevAlh = sha256.Sum256(nil)
	}
	h.Eh = Eh(entries)
	alh := h.Alh()
	l.Alhs = append(l.Alhs, alh)
	return &Tx{
		Header: h, Entries: entries, Alh: alh,
		Export: Export(&h, entries), TreeRoot: MerkleRoot(l.Alhs),
	}, nil
}

// ---- SQL encodings ----

func id32(v uint32) []byte { return binary.BigEndian.AppendUint32(nil, v) }

func cat(parts ...[]byte) []byte {
	var b []byte
	for _, p := range parts {
		b = append(b, p...)
	}
	return b
}

// ColType is an immudb SQL column type name as written in catalog keys.
type ColType string

const (
	Integer ColType = "INTEGER"
	Varchar ColType = "VARCHAR"
	Float   ColType = "FLOAT"
	Blob    ColType = "BLOB"
)

type Column struct {
	ID      uint32
	Name    string
	Type    ColType
	MaxLen  int // VARCHAR/BLOB declared length, 0 = unbounded
	NotNull bool
}

// CatalogMaxLen is the maxLen immudb records: 8 for INTEGER and FLOAT.
func (c *Column) CatalogMaxLen() int {
	if c.Type == Integer || c.Type == Float {
		return 8
	}
	return c.MaxLen
}

func CatalogTable(tableID uint32, name string) Entry {
	return Entry{
		Key:   cat([]byte{SQLPrefix}, []byte("CTL.TABLE."), id32(DatabaseID), id32(tableID)),
		Value: []byte(name),
	}
}

func catalogColumnKey(tableID uint32, c Column) []byte {
	return cat([]byte{SQLPrefix}, []byte("CTL.COLUMN."), id32(DatabaseID), id32(tableID), id32(c.ID), []byte(c.Type))
}

// CatalogColumn: value flags(1) + maxLen(4) + name; flag bit 0 = NOT NULL.
func CatalogColumn(tableID uint32, c Column) Entry {
	var flags byte
	if c.NotNull {
		flags |= 1
	}
	v := cat([]byte{flags}, id32(uint32(c.CatalogMaxLen())), []byte(c.Name))
	return Entry{Key: catalogColumnKey(tableID, c), Value: v}
}

// CatalogColumnDropped marks a column as dropped: deleted md, empty value.
func CatalogColumnDropped(tableID uint32, c Column) Entry {
	return Entry{Key: catalogColumnKey(tableID, c), Md: MdDeleted, Value: []byte{}}
}

// CatalogIndex: value unique(1) + {colID(4) + order(1, 0 = ASC)}.
func CatalogIndex(tableID, indexID uint32, unique bool, colIDs ...uint32) Entry {
	v := []byte{0}
	if unique {
		v[0] = 1
	}
	for _, c := range colIDs {
		v = append(v, id32(c)...)
		v = append(v, 0)
	}
	return Entry{
		Key:   cat([]byte{SQLPrefix}, []byte("CTL.INDEX."), id32(DatabaseID), id32(tableID), id32(indexID)),
		Value: v,
	}
}

// CreateTable returns the entries immudb writes for CREATE TABLE, in
// immudb's order: primary index, columns, table.
func CreateTable(tableID uint32, name string, cols []Column, pkColIDs ...uint32) []Entry {
	es := []Entry{CatalogIndex(tableID, 0, true, pkColIDs...)}
	for _, c := range cols {
		es = append(es, CatalogColumn(tableID, c))
	}
	return append(es, CatalogTable(tableID, name))
}

// Value is a typed SQL value; nil means NULL.
type Value any

// KeyValue is the sortable key encoding of one non-NULL key value.
func KeyValue(c Column, v Value) ([]byte, error) {
	switch c.Type {
	case Integer:
		n, ok := v.(int64)
		if !ok {
			return nil, fmt.Errorf("column %s: want int64", c.Name)
		}
		return cat([]byte{0x80}, binary.BigEndian.AppendUint64(nil, uint64(n)^(1<<63))), nil
	case Varchar:
		s, ok := v.(string)
		if !ok {
			return nil, fmt.Errorf("column %s: want string", c.Name)
		}
		if c.MaxLen <= 0 || len(s) > c.MaxLen {
			return nil, fmt.Errorf("column %s: VARCHAR key needs a max length >= value", c.Name)
		}
		b := make([]byte, 1+c.MaxLen+4)
		b[0] = 0x80
		copy(b[1:], s)
		binary.BigEndian.PutUint32(b[1+c.MaxLen:], uint32(len(s)))
		return b, nil
	}
	return nil, fmt.Errorf("column %s: unsupported key type %s", c.Name, c.Type)
}

// RowKey = prefix + "R." + dbID + tableID + indexID 0 + key values.
func RowKey(tableID uint32, pkCols []Column, pk []Value) ([]byte, error) {
	k := cat([]byte{SQLPrefix}, []byte("R."), id32(DatabaseID), id32(tableID), id32(0))
	for i, c := range pkCols {
		kv, err := KeyValue(c, pk[i])
		if err != nil {
			return nil, err
		}
		k = append(k, kv...)
	}
	return k, nil
}

func encodeValue(c Column, v Value) ([]byte, error) {
	switch c.Type {
	case Integer:
		n, ok := v.(int64)
		if !ok {
			return nil, fmt.Errorf("column %s: want int64", c.Name)
		}
		return binary.BigEndian.AppendUint64(nil, uint64(n)), nil
	case Float:
		f, ok := v.(float64)
		if !ok {
			return nil, fmt.Errorf("column %s: want float64", c.Name)
		}
		return binary.BigEndian.AppendUint64(nil, math.Float64bits(f)), nil
	case Varchar:
		s, ok := v.(string)
		if !ok {
			return nil, fmt.Errorf("column %s: want string", c.Name)
		}
		return []byte(s), nil
	case Blob:
		b, ok := v.([]byte)
		if !ok {
			return nil, fmt.Errorf("column %s: want []byte", c.Name)
		}
		return b, nil
	}
	return nil, fmt.Errorf("column %s: unsupported type %s", c.Name, c.Type)
}

// RowValue = count(4) + per non-NULL column colID(4) + len(4) + bytes.
// vals is parallel to cols.
func RowValue(cols []Column, vals []Value) ([]byte, error) {
	var body []byte
	n := 0
	for i, c := range cols {
		if vals[i] == nil {
			continue
		}
		ev, err := encodeValue(c, vals[i])
		if err != nil {
			return nil, err
		}
		body = append(body, id32(c.ID)...)
		body = append(body, id32(uint32(len(ev)))...)
		body = append(body, ev...)
		n++
	}
	return cat(id32(uint32(n)), body), nil
}

// Table is a minimal schema description for building row entries.
type Table struct {
	ID       uint32
	Name     string
	Cols     []Column // current columns, in column id order
	PKColIDs []uint32
}

func (t *Table) pkCols() []Column {
	var out []Column
	for _, id := range t.PKColIDs {
		for _, c := range t.Cols {
			if c.ID == id {
				out = append(out, c)
			}
		}
	}
	return out
}

func (t *Table) pkValues(row map[string]Value) []Value {
	var out []Value
	for _, c := range t.pkCols() {
		out = append(out, row[c.Name])
	}
	return out
}

// Upsert builds the entry for an insert or update with the row's full state.
func (t *Table) Upsert(row map[string]Value) (Entry, error) {
	k, err := RowKey(t.ID, t.pkCols(), t.pkValues(row))
	if err != nil {
		return Entry{}, err
	}
	vals := make([]Value, len(t.Cols))
	for i, c := range t.Cols {
		vals[i] = row[c.Name]
	}
	v, err := RowValue(t.Cols, vals)
	if err != nil {
		return Entry{}, err
	}
	return Entry{Key: k, Value: v}, nil
}

// Delete builds a deletion: deleted md, value = the row's last state.
func (t *Table) Delete(lastRow map[string]Value) (Entry, error) {
	e, err := t.Upsert(lastRow)
	if err != nil {
		return Entry{}, err
	}
	e.Md = MdDeleted
	return e, nil
}
