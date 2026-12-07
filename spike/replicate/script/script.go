// SPDX-License-Identifier: AGPL-3.0-only
//
// Package script expresses the Gate F SQL script as logical operations
// (schema changes and full row states) and builds the transactions with
// txbuild. Nothing here is copied from the vectors; the check command
// compares the result against them.
package script

import (
	"crypto/sha256"
	"encoding/hex"
	"fmt"

	tb "immu-sqlite/spike/replicate/txbuild"
	"immu-sqlite/spike/vectors/smt"
)

// GateBExtra is the 33-byte stand-in for an index root:
// 0x01 + sha256("immu-sqlite gate B " + decimal id).
func GateBExtra(id uint64) []byte {
	h := sha256.Sum256([]byte(fmt.Sprintf("immu-sqlite gate B %d", id)))
	return append([]byte{0x01}, h[:]...)
}

// GateB is the Gate B variant: key order and a 33-byte extra.
var GateB = Options{SortKeys: true, Extra: GateBExtra}

// GateBMetaExtra wraps the 33-byte value as one entry in immudb's request
// metadata format (schema.Metadata: lenK-1, lenV-1, key, value), key
// "immu.idx". 43 bytes. Exploratory, not part of the gate.
func GateBMetaExtra(id uint64) []byte {
	k, v := []byte("immu.idx"), GateBExtra(id)
	b := []byte{byte(len(k) - 1), byte(len(v) - 1)}
	return append(append(b, k...), v...)
}

// GateBMeta is GateB with the extra wrapped as immudb request metadata.
var GateBMeta = Options{SortKeys: true, Extra: GateBMetaExtra}

// GateIdx is the Phase 4 index variant: key order, and extra carrying the
// current-value index root after each transaction (decision 5 of
// docs/decisions/phase3-4.md), the root from the Go reference SMT.
var GateIdx = Options{SortKeys: true, Index: true}

// IndexExtra is the extra for an index root, built by hand: one
// schema.Metadata entry, (len(key)-1) || (len(value)-1) || "immu.idx" ||
// lowercase_hex(0x01 || root) = 76 bytes.
func IndexExtra(root [32]byte) []byte {
	k := []byte("immu.idx")
	v := []byte(hex.EncodeToString(append([]byte{0x01}, root[:]...)))
	b := []byte{byte(len(k) - 1), byte(len(v) - 1)}
	return append(append(b, k...), v...)
}

type Step struct {
	Name string
	Tx   *tb.Tx
	// IndexRoot is the index root after this transaction (Index only).
	IndexRoot [32]byte
}

type R = map[string]tb.Value

// Options vary how transactions are assembled from the same logical script.
type Options struct {
	SortKeys bool                   // Gate B: entries in byte-wise key order
	Extra    func(id uint64) []byte // Gate B: tx metadata extra per tx; nil = none
	Index    bool                   // Gate idx: extra = IndexExtra(index root after the tx)
}

// Build returns the 14 transactions of the Gate F script, all with timestamp ts.
func Build(ts int64) ([]Step, *tb.Ledger, error) { return BuildWith(ts, Options{}) }

// BuildWith is Build with options.
func BuildWith(ts int64, o Options) ([]Step, *tb.Ledger, error) {
	l := &tb.Ledger{}
	var steps []Step
	var err error
	index := smt.New()

	add := func(name string, entries ...tb.Entry) {
		if err != nil {
			return
		}
		var tx *tb.Tx
		var txMd []byte
		if o.Extra != nil {
			txMd = tb.TxMdExtra(o.Extra(uint64(len(l.Alhs)) + 1))
		}
		if o.SortKeys {
			entries = tb.SortByKey(entries)
		}
		var root [32]byte
		if o.Index {
			id := uint64(len(l.Alhs)) + 1
			for _, e := range entries {
				del := len(e.Md) == 1 && e.Md[0] == 0x00
				index.Set(smt.KeyHash(e.Key), smt.LeafValue(id, e.HValue(), del))
			}
			root = index.Root()
			txMd = tb.TxMdExtra(IndexExtra(root))
		}
		tx, err = l.Append(ts, txMd, entries)
		steps = append(steps, Step{name, tx, root})
	}
	must := func(e tb.Entry, e2 error) tb.Entry {
		if e2 != nil && err == nil {
			err = e2
		}
		return e
	}

	ordID := tb.Column{ID: 1, Name: "id", Type: tb.Integer}
	ordCustomer := tb.Column{ID: 2, Name: "customer", Type: tb.Varchar}
	ordTotal := tb.Column{ID: 3, Name: "total", Type: tb.Float}
	orders := &tb.Table{ID: 1, Name: "orders", Cols: []tb.Column{ordID, ordCustomer, ordTotal}, PKColIDs: []uint32{1}}

	tagName := tb.Column{ID: 1, Name: "name", Type: tb.Varchar, MaxLen: 32}
	tagNote := tb.Column{ID: 2, Name: "note", Type: tb.Varchar}
	tagData := tb.Column{ID: 3, Name: "data", Type: tb.Blob}
	tags := &tb.Table{ID: 2, Name: "tags", Cols: []tb.Column{tagName, tagNote, tagData}, PKColIDs: []uint32{1}}

	add("create_orders", tb.CreateTable(orders.ID, orders.Name, orders.Cols, 1)...)
	add("create_tags", tb.CreateTable(tags.ID, tags.Name, tags.Cols, 1)...)

	add("insert_one", must(orders.Upsert(R{"id": int64(1), "customer": "acme", "total": 120.0})))

	row2 := R{"id": int64(2), "customer": "globex", "total": nil}
	alpha := R{"name": "alpha", "note": "n", "data": []byte{0x00, 0xff}}
	add("insert_multi_tx",
		must(orders.Upsert(row2)),
		must(orders.Upsert(R{"id": int64(3), "customer": "initech", "total": -0.5})),
		must(tags.Upsert(alpha)),
	)

	add("insert_negative_key", must(orders.Upsert(R{"id": int64(-5), "customer": "neg", "total": 0.0})))
	add("update", must(orders.Upsert(R{"id": int64(1), "customer": "acme", "total": 130.25})))
	add("delete", must(orders.Delete(row2)))

	ordNote := tb.Column{ID: 4, Name: "note", Type: tb.Varchar}
	orders.Cols = append(orders.Cols, ordNote)
	add("add_column", tb.CatalogColumn(orders.ID, ordNote))

	add("update_new_column", must(orders.Upsert(R{"id": int64(3), "customer": "initech", "total": -0.5, "note": "hi"})))

	orders.Cols[1].Name = "client"
	add("rename_column", tb.CatalogColumn(orders.ID, orders.Cols[1]))

	orders.Cols = orders.Cols[:3]
	add("drop_column", tb.CatalogColumnDropped(orders.ID, ordNote))

	add("insert_after_drop", must(orders.Upsert(R{"id": int64(4), "client": "umbrella", "total": 1.0})))
	// Two updates of row 4 in one SQLite transaction: one entry, final state.
	add("same_row_twice", must(orders.Upsert(R{"id": int64(4), "client": "umbrella", "total": 2.5})))
	add("delete_tag", must(tags.Delete(alpha)))

	return steps, l, err
}
