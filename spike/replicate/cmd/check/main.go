// SPDX-License-Identifier: AGPL-3.0-only
//
// Gate A step 1: compare hand-built transactions with the Gate F vectors,
// field by field and byte for byte. Standard library only.
package main

import (
	"bytes"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"os"
	"path/filepath"

	"immu-sqlite/spike/replicate/script"
)

type vEntry struct {
	Key, Md, Value, HValue, Digest string
}

type vTx struct {
	Step        string
	ID          uint64
	TxMd        string `json:"tx_md"`
	Ts          int64
	NEntries    int
	BlTxID      uint64 `json:"bl_tx_id"`
	BlRoot      string `json:"bl_root"`
	PrevAlh     string `json:"prev_alh"`
	Eh          string
	InnerHash   string `json:"inner_hash"`
	Alh         string
	HeaderBytes string `json:"header_bytes"`
	Entries     []vEntry
	ExportTx    string `json:"export_tx"`
	TreeRoot    string `json:"tree_root_after"`
	IndexRoot   string `json:"index_root"` // index_extra.json only
}

func main() {
	dir := flag.String("vectors", "../../tests/vectors", "vector directory")
	gate := flag.String("gate", "a", "a: transactions.json as immudb ordered it; b: keyorder_extra.json; idx: index_extra.json")
	flag.Parse()

	file, opts := "transactions.json", script.Options{}
	switch *gate {
	case "b":
		file, opts = "keyorder_extra.json", script.GateB
	case "idx":
		file, opts = "index_extra.json", script.GateIdx
	}
	raw, err := os.ReadFile(filepath.Join(*dir, file))
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	var v struct {
		FixedTs      int64 `json:"fixed_ts"`
		Transactions []vTx
	}
	if err := json.Unmarshal(raw, &v); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}

	steps, _, err := script.BuildWith(v.FixedTs, opts)
	if err != nil {
		fmt.Fprintln(os.Stderr, "build:", err)
		os.Exit(1)
	}
	if len(steps) != len(v.Transactions) {
		fmt.Fprintf(os.Stderr, "built %d transactions, vectors have %d\n", len(steps), len(v.Transactions))
		os.Exit(1)
	}

	fails := 0
	h := hex.EncodeToString
	cmp := func(tx uint64, field, want, got string) {
		if want != got {
			fails++
			fmt.Printf("  MISMATCH tx %d %s\n    vector: %s\n    built:  %s\n", tx, field, want, got)
		}
	}
	for i, s := range steps {
		w := v.Transactions[i]
		t := s.Tx
		id := t.Header.ID
		cmp(id, "step", w.Step, s.Name)
		cmp(id, "nentries", fmt.Sprint(w.NEntries), fmt.Sprint(len(t.Entries)))
		n := len(t.Entries)
		if len(w.Entries) < n {
			n = len(w.Entries)
		}
		for j := 0; j < n; j++ {
			e, we := t.Entries[j], w.Entries[j]
			f := fmt.Sprintf("entry %d ", j)
			cmp(id, f+"key", we.Key, h(e.Key))
			cmp(id, f+"md", we.Md, h(e.Md))
			cmp(id, f+"value", we.Value, h(e.Value))
			hv := e.HValue()
			cmp(id, f+"hvalue", we.HValue, h(hv[:]))
			d := e.Digest()
			cmp(id, f+"digest", we.Digest, h(d[:]))
		}
		ih := t.Header.InnerHash()
		cmp(id, "tx_md", w.TxMd, h(t.Header.TxMd))
		cmp(id, "bl_tx_id", fmt.Sprint(w.BlTxID), fmt.Sprint(t.Header.BlTxID))
		cmp(id, "bl_root", w.BlRoot, h(t.Header.BlRoot[:]))
		cmp(id, "prev_alh", w.PrevAlh, h(t.Header.PrevAlh[:]))
		cmp(id, "eh", w.Eh, h(t.Header.Eh[:]))
		cmp(id, "inner_hash", w.InnerHash, h(ih[:]))
		cmp(id, "alh", w.Alh, h(t.Alh[:]))
		cmp(id, "header_bytes", w.HeaderBytes, h(t.Header.Bytes()))
		cmp(id, "export_tx", w.ExportTx, h(t.Export))
		cmp(id, "tree_root_after", w.TreeRoot, h(t.TreeRoot[:]))
		if *gate == "idx" {
			cmp(id, "index_root", w.IndexRoot, h(s.IndexRoot[:]))
		}
		status := "ok"
		if !bytes.Equal([]byte(w.ExportTx), []byte(h(t.Export))) || w.Alh != h(t.Alh[:]) {
			status = "DIFFERS"
		}
		fmt.Printf("tx %2d %-20s entries=%d export=%d bytes alh=%s… %s\n", id, s.Name, len(t.Entries), len(t.Export), h(t.Alh[:4]), status)
	}
	if fails > 0 {
		fmt.Printf("replicate-check: %d mismatches\n", fails)
		os.Exit(1)
	}
	fmt.Printf("replicate-check (gate %s, %s): all %d hand-built transactions match the vectors byte for byte\n", *gate, file, len(steps))
}
