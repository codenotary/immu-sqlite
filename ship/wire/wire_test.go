// SPDX-License-Identifier: AGPL-3.0-only

package wire

import (
	"bytes"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"os"
	"reflect"
	"testing"
)

type vecTx struct {
	ID       uint64 `json:"id"`
	Ts       int64  `json:"ts"`
	Version  int32  `json:"version"`
	TxMd     string `json:"tx_md"`
	NEntries int32  `json:"nentries"`
	BlTxID   uint64 `json:"bl_tx_id"`
	BlRoot   string `json:"bl_root"`
	PrevAlh  string `json:"prev_alh"`
	Eh       string `json:"eh"`
	Alh      string `json:"alh"`
}

func unhex(t *testing.T, s string) []byte {
	b, err := hex.DecodeString(s)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

// Alh recomputed from header fields equals immudb's vectors, with and
// without a 33-byte extra.
func TestAlhVectors(t *testing.T) {
	n := 0
	for _, file := range []string{"transactions.json", "keyorder_extra.json", "sql2.json"} {
		b, err := os.ReadFile("../../tests/vectors/" + file)
		if err != nil {
			t.Fatal(err)
		}
		var v struct{ Transactions []vecTx }
		if err := json.Unmarshal(b, &v); err != nil {
			t.Fatal(err)
		}
		for _, x := range v.Transactions {
			h := &TxHeader{ID: x.ID, PrevAlh: unhex(t, x.PrevAlh), Ts: x.Ts, NEntries: x.NEntries, EH: unhex(t, x.Eh),
				BlTxID: x.BlTxID, BlRoot: unhex(t, x.BlRoot), Version: x.Version}
			if md := unhex(t, x.TxMd); len(md) > 0 {
				// only extra-only metadata in the vectors: 01 len(2) extra
				if md[0] != 1 || int(binary.BigEndian.Uint16(md[1:])) != len(md)-3 {
					t.Fatalf("%s tx %d: unexpected tx_md %x", file, x.ID, md)
				}
				h.Metadata = &TxMetadata{Extra: md[3:]}
			}
			got, err := Alh(h)
			if err != nil || hex.EncodeToString(got[:]) != x.Alh {
				t.Fatalf("%s tx %d: Alh %x (err %v), want %s", file, x.ID, got, err, x.Alh)
			}
			// and through the wire encoding
			var back TxHeader
			if err := back.Unmarshal(h.Marshal()); err != nil {
				t.Fatal(err)
			}
			if got2, _ := Alh(&back); got2 != got {
				t.Fatalf("%s tx %d: Alh changed after marshal round trip", file, x.ID)
			}
			n++
		}
	}
	t.Logf("%d vector headers", n)
}

func TestTxMetadataBytes(t *testing.T) {
	got := TxMetadataBytes(&TxMetadata{TruncatedTxID: 7, Extra: []byte("ab")})
	want := unhex(t, "00"+"0000000000000007"+"01"+"0002"+"6162")
	if !bytes.Equal(got, want) {
		t.Fatalf("%x, want %x", got, want)
	}
	if TxMetadataBytes(&TxMetadata{}) != nil || TxMetadataBytes(nil) != nil {
		t.Fatal("empty metadata must hash as no bytes")
	}
}

func TestFrame(t *testing.T) {
	for _, n := range []int{0, 1, ChunkSize - 8, ChunkSize - 7, 3*ChunkSize + 5} {
		msg := bytes.Repeat([]byte{0xab}, n)
		parts := Frame(msg, ChunkSize)
		var all []byte
		for i, p := range parts {
			if len(p) == 0 || len(p) > ChunkSize || (i < len(parts)-1 && len(p) != ChunkSize) {
				t.Fatalf("n=%d chunk %d has %d bytes", n, i, len(p))
			}
			all = append(all, p...)
		}
		if binary.BigEndian.Uint64(all) != uint64(n) || !bytes.Equal(all[8:], msg) {
			t.Fatalf("n=%d: bad framing", n)
		}
	}
}

func TestRoundTrip(t *testing.T) {
	tr, f := true, false
	host := "primary"
	u := func(v uint32) *uint32 { return &v }
	cases := []interface {
		Marshal() []byte
		Unmarshal([]byte) error
	}{
		&Chunk{Content: []byte{1, 2}, Metadata: map[string][]byte{"a": {3}, "b": {}}},
		&OpenSessionRequest{Username: []byte("u"), Password: []byte("p"), DatabaseName: "db"},
		&OpenSessionResponse{SessionID: "s", ServerUUID: "x"},
		&ImmutableState{Db: "db", TxID: 1 << 40, TxHash: []byte{9}, Signature: &Signature{PublicKey: []byte{4}, Signature: []byte{5}}},
		&TxHeader{ID: 3, PrevAlh: []byte{1}, Ts: -1, NEntries: -2, EH: []byte{2}, BlTxID: 2, BlRoot: []byte{3}, Version: 1,
			Metadata: &TxMetadata{TruncatedTxID: 1, Extra: []byte{7}}},
		&DatabaseSettingsResponse{Database: "d", Replica: &tr, PrimaryHost: &host, MaxKeyLen: u(1), MaxValueLen: u(0), MaxTxEntries: u(1024)},
		&DatabaseSettingsResponse{Database: "d", Replica: &f},
	}
	for _, c := range cases {
		b := c.Marshal()
		back := reflect.New(reflect.TypeOf(c).Elem()).Interface().(interface{ Unmarshal([]byte) error })
		if err := back.Unmarshal(b); err != nil {
			t.Fatalf("%T: %v", c, err)
		}
		if ch, ok := c.(*Chunk); ok { // an empty map value decodes as nil
			ch.Metadata["b"] = nil
		}
		if !reflect.DeepEqual(c, back) {
			t.Fatalf("%T: round trip\n got %+v\nwant %+v", c, back, c)
		}
	}
}

// Unknown fields are skipped; a known field with the wrong wire type fails.
func TestUnknownAndWrongType(t *testing.T) {
	var st ImmutableState
	b := append([]byte{0xa0, 0x1f, 0x05}, (&ImmutableState{Db: "x", TxID: 2}).Marshal()...) // field 500 varint
	if err := st.Unmarshal(b); err != nil || st.Db != "x" || st.TxID != 2 {
		t.Fatalf("unknown field: %v %+v", err, st)
	}
	if err := st.Unmarshal([]byte{0x12, 0x01, 0x00}); err == nil { // txId as bytes
		t.Fatal("wrong wire type accepted")
	}
}
