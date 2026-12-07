// SPDX-License-Identifier: AGPL-3.0-only
//
// Gate B vectors: the same entries immudb's SQL engine wrote in the main
// script, committed again by immudb's own store with two changes per
// transaction: entries in byte-wise key order, and a 33-byte value in the
// transaction metadata extra field (tag 0x01 + 32-byte stand-in for an index
// root). immudb computes every header field, Eh, Alh and export byte.
//
// keyOrderPlain does the same without any transaction metadata (keyorder.json,
// sql2_keyorder.json): the shape immu-sqlite's finalizer writes today.
package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"time"

	"github.com/codenotary/immudb/embedded/ahtree"
	"github.com/codenotary/immudb/embedded/htree"
	"github.com/codenotary/immudb/embedded/logger"
	"github.com/codenotary/immudb/embedded/store"
)

// GateBExtra is the 33-byte extra value for transaction id:
// 0x01 + sha256("immu-sqlite gate B " + decimal id).
func GateBExtra(id uint64) []byte {
	h := sha256.Sum256([]byte(fmt.Sprintf("immu-sqlite gate B %d", id)))
	return append([]byte{0x01}, h[:]...)
}

type kxOutput struct {
	Generator    string  `json:"generator"`
	ImmudbCommit string  `json:"immudb_commit"`
	Note         string  `json:"note"`
	FixedTs      int64   `json:"fixed_ts"`
	Transactions []txVec `json:"transactions"`
}

func keyOrderExtra(src output) kxOutput {
	return kxOutput{
		Generator:    "spike/vectors keyorder_extra.go (go run .)",
		ImmudbCommit: src.ImmudbCommit,
		Note: "Entries of transactions.json, sorted by key, committed by immudb's store with " +
			"tx metadata extra = 0x01 || sha256(\"immu-sqlite gate B \" + id)",
		FixedTs:      FixedTs,
		Transactions: keyOrderCommit(src.Transactions, GateBExtra),
	}
}

// keyOrderPlain is keyOrderExtra without any transaction metadata: what
// immu-sqlite writes today (entries renumbered into key order, no extra).
func keyOrderPlain(src []txVec, from string) kxOutput {
	return kxOutput{
		Generator:    "spike/vectors keyorder_extra.go keyOrderPlain (go run .)",
		ImmudbCommit: immudbCommit,
		Note: "Entries of " + from + ", sorted by key, committed by immudb's store " +
			"with no transaction metadata",
		FixedTs:      FixedTs,
		Transactions: keyOrderCommit(src, nil),
	}
}

// keyOrderCommit commits the entries of each source transaction, sorted by
// key, into a fresh immudb store. extra, when not nil, gives the tx metadata
// extra value per transaction id; nil means no transaction metadata at all.
func keyOrderCommit(src []txVec, extra func(uint64) []byte) []txVec {
	ctx := context.Background()
	dir, err := os.MkdirTemp("", "immu-vectors-kx-")
	must(err, "tempdir")
	defer os.RemoveAll(dir)

	opts := store.DefaultOptions().
		WithTimeFunc(func() time.Time { return time.Unix(FixedTs, 0) }).
		WithSynced(true).
		WithLogger(logger.NewMemoryLogger())
	st, err := store.Open(dir, opts)
	must(err, "store open")

	var res []txVec

	for _, t := range src {
		ents := append([]entryVec(nil), t.Entries...)
		sort.Slice(ents, func(i, j int) bool { return bytes.Compare(ents[i].Key, ents[j].Key) < 0 })

		otx, err := st.NewWriteOnlyTx(ctx)
		must(err, "new tx")
		if extra != nil {
			txmd := store.NewTxMetadata()
			must(txmd.WithExtra(extra(t.ID)), "extra")
			otx.WithMetadata(txmd)
		}
		for _, e := range ents {
			var md *store.KVMetadata
			if len(e.Md) > 0 {
				if !bytes.Equal(e.Md, []byte{0x00}) {
					must(fmt.Errorf("unexpected md %x", []byte(e.Md)), "md")
				}
				md = store.NewKVMetadata()
				must(md.AsDeleted(true), "deleted")
			}
			must(otx.Set(e.Key, md, e.Value), "set")
		}
		hdr, err := otx.Commit(ctx)
		must(err, "commit")
		if hdr.ID != t.ID || hdr.BlTxID != hdr.ID-1 {
			must(fmt.Errorf("tx %d: got id %d bl %d", t.ID, hdr.ID, hdr.BlTxID), "check")
		}

		tx := store.NewTx(st.MaxTxEntries(), st.MaxKeyLen())
		exp, err := st.ExportTx(hdr.ID, false, false, tx)
		must(err, "export")
		h := tx.Header()
		hb, err := h.Bytes()
		must(err, "header bytes")
		if binary.BigEndian.Uint32(exp) != uint32(len(hb)) || !bytes.Equal(exp[4:4+len(hb)], hb) {
			must(fmt.Errorf("tx %d: export header differs", hdr.ID), "check")
		}

		var out []entryVec
		digests := make([][32]byte, 0, len(ents))
		for i, e := range tx.Entries() {
			if !bytes.Equal(e.Key(), ents[i].Key) {
				must(fmt.Errorf("tx %d: immudb reordered entries", hdr.ID), "check")
			}
			d, err := store.TxEntryDigest_v1_2(e)
			must(err, "digest")
			digests = append(digests, d)
			hv := e.HVal()
			var md []byte
			if e.Metadata() != nil {
				md = e.Metadata().Bytes()
			}
			out = append(out, entryVec{
				Idx: i, Key: e.Key(), KeyPrintable: printable(e.Key()), Md: md,
				Value: ents[i].Value, HValue: hv[:], Digest: d[:],
			})
		}
		if extra == nil {
			// Without metadata the header must have none, and Eh/Alh must
			// recompute from the key-ordered digests.
			if h.Metadata != nil && len(h.Metadata.Bytes()) != 0 {
				must(fmt.Errorf("tx %d: unexpected tx metadata", hdr.ID), "check")
			}
			ht, err := htree.New(len(digests))
			must(err, "htree")
			must(ht.BuildWith(digests), "htree build")
			if ht.Root() != h.Eh {
				must(fmt.Errorf("tx %d: recomputed Eh differs", hdr.ID), "check")
			}
		}
		var txmd []byte
		if h.Metadata != nil {
			txmd = h.Metadata.Bytes()
		}
		ih := innerHash(h)
		alh := h.Alh()
		res = append(res, txVec{
			Step: t.Step, SQL: t.SQL, ID: h.ID, Ts: h.Ts, Version: h.Version,
			TxMd: txmd, NEntries: h.NEntries, BlTxID: h.BlTxID,
			BlRoot: h.BlRoot[:], PrevAlh: h.PrevAlh[:], Eh: h.Eh[:],
			InnerHash: ih[:], Alh: alh[:], HeaderBytes: hb, Entries: out, ExportTx: exp,
		})
	}
	must(st.Close(), "close store")

	aht, err := ahtree.Open(filepath.Join(dir, "aht"), ahtree.DefaultOptions().WithReadOnly(true))
	must(err, "open aht")
	for i := range res {
		r, err := aht.RootAt(res[i].ID)
		must(err, "RootAt")
		res[i].TreeRoot = r[:]
		if i+1 < len(res) && hex.EncodeToString(res[i+1].BlRoot) != hex.EncodeToString(r[:]) {
			must(fmt.Errorf("tx %d: tree root != next BlRoot", res[i].ID), "check")
		}
	}
	must(aht.Close(), "close aht")
	return res
}
