// SPDX-License-Identifier: AGPL-3.0-only
//
// End-to-end index vector (decision 5 of docs/decisions/phase3-4.md):
// tests/vectors/index_extra.json. For each transaction of transactions.json,
// entries in key order, the current-value index root after it is computed
// with the Go reference SMT (./smt) over the latest entry of every key so
// far; extra is built by immudb's own schema.Metadata.Marshal; the
// transaction is committed by immudb's store with that extra; then every
// exported transaction is replicated into a replica database of immudb's
// database layer (pkg/database) and immudb's SQL engine is asked for
// _tx_metadata.
package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/json"
	"fmt"
	"os"
	"sort"
	"time"

	"github.com/codenotary/immudb/embedded/logger"
	"github.com/codenotary/immudb/embedded/sql"
	"github.com/codenotary/immudb/embedded/store"
	"github.com/codenotary/immudb/pkg/api/schema"
	"github.com/codenotary/immudb/pkg/database"

	"immu-sqlite/spike/vectors/smt"
)

type idxTxVec struct {
	IndexKeys         int             `json:"index_keys"`
	IndexRoot         hexb            `json:"index_root"`
	MetadataValue     string          `json:"metadata_value"`
	Extra             hexb            `json:"extra"`
	MetadataUnmarshal map[string]any  `json:"metadata_unmarshal"`
	SQLQuery          string          `json:"sql_query"`
	SQLTxMetadata     json.RawMessage `json:"sql_tx_metadata"`
	txVec
}

type idxOutput struct {
	Generator    string     `json:"generator"`
	ImmudbCommit string     `json:"immudb_commit"`
	Note         string     `json:"note"`
	FixedTs      int64      `json:"fixed_ts"`
	Transactions []idxTxVec `json:"transactions"`
}

func isDeleted(md []byte) bool {
	switch {
	case len(md) == 0:
		return false
	case bytes.Equal(md, []byte{0x00}):
		return true
	}
	must(fmt.Errorf("unexpected kv metadata %x", md), "index")
	return false
}

// indexRoots replays src (in key order inside each transaction) into the
// reference tree and returns the root and key count after each tx id.
func indexRoots(src []txVec) (map[uint64]smt.Hash, map[uint64]int) {
	t := smt.New()
	st := smt.NewStored()
	roots, counts := map[uint64]smt.Hash{}, map[uint64]int{}
	for _, tx := range src {
		ents := append([]entryVec(nil), tx.Entries...)
		sort.Slice(ents, func(i, j int) bool { return bytes.Compare(ents[i].Key, ents[j].Key) < 0 })
		for _, e := range ents {
			lv := smt.LeafValue(tx.ID, sha256.Sum256(e.Value), isDeleted(e.Md))
			k := smt.KeyHash(e.Key)
			t.Set(k, lv)
			st.Update(k, lv)
		}
		roots[tx.ID], counts[tx.ID] = t.Root(), t.Len()
		if st.Root() != roots[tx.ID] {
			must(fmt.Errorf("tx %d: stored tree root differs", tx.ID), "index")
		}
	}
	return roots, counts
}

func immudbExtra(root smt.Hash) []byte {
	b, err := schema.Metadata{smt.MetadataKey: smt.MetadataValue(root)}.Marshal()
	must(err, "schema.Metadata.Marshal")
	if !bytes.Equal(b, smt.Extra(root)) || len(b) != 76 {
		must(fmt.Errorf("immudb extra %x differs from hand-built %x", b, smt.Extra(root)), "index")
	}
	return b
}

func indexExtra(src output) idxOutput {
	ctx := context.Background()
	roots, counts := indexRoots(src.Transactions)
	txs := keyOrderCommit(src.Transactions, func(id uint64) []byte { return immudbExtra(roots[id]) })

	// Replica database of immudb's database layer, fed with the exports.
	dir, err := os.MkdirTemp("", "immu-vectors-idx-")
	must(err, "tempdir")
	defer os.RemoveAll(dir)
	stOpts := store.DefaultOptions().
		WithTimeFunc(func() time.Time { return time.Unix(FixedTs, 0) }).
		WithSynced(true)
	opts := database.DefaultOptions().WithDBRootPath(dir).WithStoreOptions(stOpts).AsReplica(true)
	db, err := database.NewDB("vectorsidx", nil, opts, logger.NewMemoryLogger())
	must(err, "NewDB replica")

	for _, t := range txs {
		ph, err := db.ReplicateTx(ctx, t.ExportTx, false, true)
		must(err, fmt.Sprintf("ReplicateTx %d", t.ID))
		h := schema.TxHeaderFromProto(ph)
		alh := h.Alh()
		if h.ID != t.ID || !bytes.Equal(alh[:], t.Alh) {
			must(fmt.Errorf("tx %d: replicated header differs", t.ID), "index")
		}
	}

	// _tx_metadata of every row revision. The SQL engine has no _tx_id
	// column, so a revision is mapped to its transaction by _rev: the n-th
	// write of the row key in the source script. HISTORY OF also returns
	// deleted revisions; catalog-only transactions have no row at all.
	writes := map[string][]uint64{}
	for _, t := range txs {
		for _, e := range t.Entries {
			writes[string(e.Key)] = append(writes[string(e.Key)], t.ID)
		}
	}
	sqlMd := map[uint64]json.RawMessage{}
	sqlQ := map[uint64]string{}
	type hist struct {
		table, pkCol string
		key          func(v any) []byte
		lit          func(v any) string
	}
	for _, h := range []hist{
		{"orders", "id", func(v any) []byte { return rowKey(1, v.(int64)) }, func(v any) string { return fmt.Sprint(v) }},
		{"tags", "name", func(v any) []byte { return varcharRowKey(2, v.(string), 32) }, func(v any) string { return fmt.Sprintf("'%s'", v) }},
	} {
		q := fmt.Sprintf("SELECT %s, _rev, _tx_metadata FROM (HISTORY OF %s)", h.pkCol, h.table)
		rows, err := db.SQLQueryAll(ctx, nil, &schema.SQLQueryRequest{Sql: q})
		must(err, q)
		for _, r := range rows {
			pk := r.ValuesByPosition[0].RawValue()
			rev := r.ValuesByPosition[1].RawValue().(int64)
			w := writes[string(h.key(pk))]
			if rev < 1 || int(rev) > len(w) {
				must(fmt.Errorf("%s %v: rev %d of %d writes", h.table, pk, rev, len(w)), "index")
			}
			id := w[rev-1]
			// Ask again for exactly this revision; record that query.
			one := fmt.Sprintf("SELECT _tx_metadata FROM (HISTORY OF %s) WHERE %s = %s AND _rev = %d", h.table, h.pkCol, h.lit(pk), rev)
			rs, err := db.SQLQueryAll(ctx, nil, &schema.SQLQueryRequest{Sql: one})
			must(err, one)
			if len(rs) != 1 || rs[0].ValuesByPosition[0].Type() != sql.JSONType {
				must(fmt.Errorf("%s: %d rows", one, len(rs)), "index")
			}
			bs, err := json.Marshal(rs[0].ValuesByPosition[0].RawValue())
			must(err, "json")
			full, _ := json.Marshal(r.ValuesByPosition[2].RawValue())
			if !bytes.Equal(full, bs) {
				must(fmt.Errorf("%s: differs from the full history scan", one), "index")
			}
			if _, dup := sqlMd[id]; dup {
				continue // first row revision of the tx wins; all carry the same extra
			}
			sqlMd[id], sqlQ[id] = bs, one
		}
	}
	must(db.Close(), "close replica db")

	out := idxOutput{
		Generator:    "spike/vectors index_extra.go (go run .), reference spike/vectors/smt",
		ImmudbCommit: src.ImmudbCommit,
		Note: "Entries of transactions.json, sorted by key, committed by immudb's store with tx metadata " +
			"extra = schema.Metadata{\"immu.idx\": lowercase_hex(0x01 || index_root)}.Marshal(); index_root from " +
			"the reference SMT over the latest entry of every key after the transaction. Replicated into a " +
			"pkg/database replica; sql_tx_metadata is immudb's SQL engine rendering of _tx_metadata for one row " +
			"revision written by the transaction, asked with sql_query (HISTORY OF includes deleted revisions); null " +
			"for catalog-only transactions, which no SELECT reaches",
		FixedTs: FixedTs,
	}
	for _, t := range txs {
		root := roots[t.ID]
		extra := immudbExtra(root)
		if !bytes.Equal(t.TxMd, smt.TxMd(root)) || len(t.TxMd) != 79 || len(t.HeaderBytes) != 207 {
			must(fmt.Errorf("tx %d: tx_md %x / header %d bytes", t.ID, []byte(t.TxMd), len(t.HeaderBytes)), "index")
		}
		md := schema.Metadata{}
		must(md.Unmarshal(extra), "Metadata.Unmarshal")
		if r, err := smt.ParseExtra(extra); err != nil || r != root {
			must(fmt.Errorf("tx %d: ParseExtra: %v", t.ID, err), "index")
		}
		um := map[string]any{}
		for k, v := range md {
			um[k] = v
		}
		want, _ := json.Marshal(map[string]string{smt.MetadataKey: smt.MetadataValue(root)})
		v := idxTxVec{
			IndexKeys: counts[t.ID], IndexRoot: root[:], MetadataValue: smt.MetadataValue(root),
			Extra: extra, MetadataUnmarshal: um, txVec: t,
		}
		if got, ok := sqlMd[t.ID]; ok {
			if !bytes.Equal(got, want) {
				must(fmt.Errorf("tx %d: SQL _tx_metadata %s, want %s", t.ID, got, want), "index")
			}
			v.SQLQuery, v.SQLTxMetadata = sqlQ[t.ID], got
		} else {
			v.SQLTxMetadata = json.RawMessage("null")
			for _, e := range t.Entries {
				if bytes.HasPrefix(e.Key, []byte("\x02R.")) {
					must(fmt.Errorf("tx %d has a row entry but no history row", t.ID), "index")
				}
			}
		}
		out.Transactions = append(out.Transactions, v)
	}
	return out
}
