// SPDX-License-Identifier: AGPL-3.0-only

// Conformance of immu-ship's hand-encoded messages (ship/wire) with immudb's
// generated types at the pinned commit, both directions, field by field and
// byte for byte against immudb's deterministic marshalling. Plus: ship/
// must not depend on any github.com/codenotary package.
package conformance

import (
	"bytes"
	"os/exec"
	"strings"
	"testing"

	"github.com/codenotary/immudb/pkg/api/schema"
	"google.golang.org/protobuf/proto"
	"google.golang.org/protobuf/types/known/emptypb"

	"immu-sqlite/ship/wire"
)

var det = proto.MarshalOptions{Deterministic: true}

func mustMarshal(t *testing.T, m proto.Message) []byte {
	t.Helper()
	b, err := det.Marshal(m)
	if err != nil {
		t.Fatal(err)
	}
	return b
}

// check: ours -> immudb decode, immudb -> ours decode, and identical bytes.
func check(t *testing.T, name string, ours []byte, theirs proto.Message, decodeOurs func([]byte) error, fresh proto.Message, eq func() bool) {
	t.Helper()
	want := mustMarshal(t, theirs)
	if !bytes.Equal(ours, want) {
		t.Errorf("%s: bytes differ\n ours   %x\n immudb %x", name, ours, want)
	}
	if err := proto.Unmarshal(ours, fresh); err != nil {
		t.Errorf("%s: immudb cannot decode ours: %v", name, err)
	} else if !proto.Equal(fresh, theirs) {
		t.Errorf("%s: immudb decoded ours as %v, want %v", name, fresh, theirs)
	}
	if err := decodeOurs(want); err != nil {
		t.Errorf("%s: cannot decode immudb's: %v", name, err)
	} else if !eq() {
		t.Errorf("%s: decoded immudb's bytes differently", name)
	}
}

func TestChunk(t *testing.T) {
	for _, md := range []map[string][]byte{nil, {"k": []byte("v"), "a": []byte{0, 1}}} {
		ours := &wire.Chunk{Content: []byte("first chunk"), Metadata: md}
		theirs := &schema.Chunk{Content: ours.Content, Metadata: md}
		var back wire.Chunk
		check(t, "Chunk", ours.Marshal(), theirs, back.Unmarshal, &schema.Chunk{}, func() bool {
			if !bytes.Equal(back.Content, ours.Content) || len(back.Metadata) != len(md) {
				return false
			}
			for k, v := range md {
				if !bytes.Equal(back.Metadata[k], v) {
					return false
				}
			}
			return true
		})
	}
}

func TestOpenSession(t *testing.T) {
	req := &wire.OpenSessionRequest{Username: []byte("immudb"), Password: []byte("pw"), DatabaseName: "ledger"}
	var back wire.OpenSessionRequest
	check(t, "OpenSessionRequest", req.Marshal(),
		&schema.OpenSessionRequest{Username: req.Username, Password: req.Password, DatabaseName: req.DatabaseName},
		back.Unmarshal, &schema.OpenSessionRequest{}, func() bool {
			return bytes.Equal(back.Username, req.Username) && bytes.Equal(back.Password, req.Password) && back.DatabaseName == req.DatabaseName
		})
	resp := &wire.OpenSessionResponse{SessionID: "sess-1", ServerUUID: "uuid-2"}
	var rback wire.OpenSessionResponse
	check(t, "OpenSessionResponse", resp.Marshal(),
		&schema.OpenSessionResponse{SessionID: resp.SessionID, ServerUUID: resp.ServerUUID},
		rback.Unmarshal, &schema.OpenSessionResponse{}, func() bool { return rback == *resp })
}

func TestImmutableState(t *testing.T) {
	for _, sig := range []*wire.Signature{nil, {PublicKey: bytes.Repeat([]byte{4}, 65), Signature: []byte{0x30, 0x44, 1}}} {
		ours := &wire.ImmutableState{Db: "ledger", TxID: 1234567890123, TxHash: bytes.Repeat([]byte{0xaa}, 32), Signature: sig}
		theirs := &schema.ImmutableState{Db: ours.Db, TxId: ours.TxID, TxHash: ours.TxHash}
		if sig != nil {
			theirs.Signature = &schema.Signature{PublicKey: sig.PublicKey, Signature: sig.Signature}
		}
		var back wire.ImmutableState
		check(t, "ImmutableState", ours.Marshal(), theirs, back.Unmarshal, &schema.ImmutableState{}, func() bool {
			ok := back.Db == ours.Db && back.TxID == ours.TxID && bytes.Equal(back.TxHash, ours.TxHash)
			if sig == nil {
				return ok && back.Signature == nil
			}
			return ok && back.Signature != nil && bytes.Equal(back.Signature.PublicKey, sig.PublicKey) &&
				bytes.Equal(back.Signature.Signature, sig.Signature)
		})
	}
	// Fields we do not declare (precommitted*) are skipped.
	full := &schema.ImmutableState{Db: "d", TxId: 5, TxHash: []byte{1}, PrecommittedTxId: 6, PrecommittedTxHash: []byte{2}}
	var back wire.ImmutableState
	if err := back.Unmarshal(mustMarshal(t, full)); err != nil || back.TxID != 5 || back.Db != "d" {
		t.Errorf("ImmutableState with undeclared fields: %v %+v", err, back)
	}
}

func TestTxHeader(t *testing.T) {
	h32 := func(b byte) []byte { return bytes.Repeat([]byte{b}, 32) }
	for _, md := range []*wire.TxMetadata{nil, {}, {Extra: []byte("immu.idx")}, {TruncatedTxID: 9, Extra: []byte{1}}} {
		ours := &wire.TxHeader{ID: 77, PrevAlh: h32(1), Ts: 1763164800, NEntries: 1024, EH: h32(2), BlTxID: 76, BlRoot: h32(3), Version: 1, Metadata: md}
		theirs := &schema.TxHeader{Id: 77, PrevAlh: h32(1), Ts: 1763164800, Nentries: 1024, EH: h32(2), BlTxId: 76, BlRoot: h32(3), Version: 1}
		if md != nil {
			theirs.Metadata = &schema.TxMetadata{TruncatedTxID: md.TruncatedTxID, Extra: md.Extra}
		}
		var back wire.TxHeader
		check(t, "TxHeader", ours.Marshal(), theirs, back.Unmarshal, &schema.TxHeader{}, func() bool {
			ok := back.ID == ours.ID && bytes.Equal(back.PrevAlh, ours.PrevAlh) && back.Ts == ours.Ts &&
				back.NEntries == ours.NEntries && bytes.Equal(back.EH, ours.EH) && back.BlTxID == ours.BlTxID &&
				bytes.Equal(back.BlRoot, ours.BlRoot) && back.Version == ours.Version
			if md == nil {
				return ok && back.Metadata == nil
			}
			return ok && back.Metadata != nil && back.Metadata.TruncatedTxID == md.TruncatedTxID && bytes.Equal(back.Metadata.Extra, md.Extra)
		})
		// The Alh we recompute equals immudb's, through immudb's own conversion.
		ourAlh, err := wire.Alh(ours)
		if err != nil {
			t.Fatal(err)
		}
		if want := schema.TxHeaderFromProto(theirs).Alh(); ourAlh != want {
			t.Errorf("TxHeader md %+v: Alh %x, immudb %x", md, ourAlh, want)
		}
	}
}

func TestDatabaseSettings(t *testing.T) {
	tr, f := true, false
	host := "10.0.0.1"
	u := func(v uint32) *uint32 { return &v }
	cases := []wire.DatabaseSettingsResponse{
		{Database: "ledger", Replica: &tr, MaxKeyLen: u(1024), MaxValueLen: u(4096), MaxTxEntries: u(1024)},
		{Database: "ledger", Replica: &f, PrimaryHost: &host, MaxKeyLen: u(1), MaxValueLen: u(0), MaxTxEntries: u(1 << 31)},
	}
	for _, c := range cases {
		s := &schema.DatabaseNullableSettings{
			ReplicationSettings: &schema.ReplicationNullableSettings{Replica: &schema.NullableBool{Value: *c.Replica}},
			MaxKeyLen:           &schema.NullableUint32{Value: *c.MaxKeyLen},
			MaxValueLen:         &schema.NullableUint32{Value: *c.MaxValueLen},
			MaxTxEntries:        &schema.NullableUint32{Value: *c.MaxTxEntries},
		}
		if c.PrimaryHost != nil {
			s.ReplicationSettings.PrimaryHost = &schema.NullableString{Value: *c.PrimaryHost}
		}
		theirs := &schema.DatabaseSettingsResponse{Database: c.Database, Settings: s}
		var back wire.DatabaseSettingsResponse
		check(t, "DatabaseSettingsResponse", c.Marshal(), theirs, back.Unmarshal, &schema.DatabaseSettingsResponse{}, func() bool {
			eqs := (back.PrimaryHost == nil) == (c.PrimaryHost == nil) && (c.PrimaryHost == nil || *back.PrimaryHost == *c.PrimaryHost)
			return back.Database == c.Database && *back.Replica == *c.Replica && eqs &&
				*back.MaxKeyLen == *c.MaxKeyLen && *back.MaxValueLen == *c.MaxValueLen && *back.MaxTxEntries == *c.MaxTxEntries
		})
	}
	// A full response as a server sends it (all other settings set) decodes.
	full := &schema.DatabaseSettingsResponse{Database: "x", Settings: &schema.DatabaseNullableSettings{
		ReplicationSettings: &schema.ReplicationNullableSettings{
			Replica: &schema.NullableBool{Value: true}, PrimaryHost: &schema.NullableString{},
			PrimaryPort: &schema.NullableUint32{Value: 3322}, SyncAcks: &schema.NullableUint32{Value: 1},
		},
		FileSize: &schema.NullableUint32{Value: 1 << 29}, MaxTxEntries: &schema.NullableUint32{Value: 1024},
		MaxKeyLen: &schema.NullableUint32{Value: 1024}, MaxValueLen: &schema.NullableUint32{Value: 4096},
		IndexSettings: &schema.IndexNullableSettings{CacheSize: &schema.NullableUint32{Value: 100}},
		Autoload:      &schema.NullableBool{Value: true},
	}}
	var back wire.DatabaseSettingsResponse
	if err := back.Unmarshal(mustMarshal(t, full)); err != nil || !*back.Replica || *back.PrimaryHost != "" || *back.MaxValueLen != 4096 {
		t.Errorf("full settings: %v %+v", err, back)
	}
	// DatabaseSettingsRequest and google.protobuf.Empty have no fields: we send nothing.
	if b := mustMarshal(t, &schema.DatabaseSettingsRequest{}); len(b) != 0 {
		t.Errorf("DatabaseSettingsRequest marshals to %x", b)
	}
	if b := mustMarshal(t, &emptypb.Empty{}); len(b) != 0 {
		t.Errorf("Empty marshals to %x", b)
	}
}

// ship/ imports no BUSL-licensed immudb package.
func TestNoImmudbDependency(t *testing.T) {
	cmd := exec.Command("go", "list", "-deps", "./...")
	cmd.Dir = "../../ship"
	out, err := cmd.CombinedOutput()
	if err != nil {
		t.Fatalf("go list: %v\n%s", err, out)
	}
	n := 0
	for _, l := range strings.Split(string(out), "\n") {
		if strings.Contains(l, "github.com/codenotary") {
			t.Errorf("ship depends on %s", l)
		}
		if l != "" {
			n++
		}
	}
	t.Logf("go list -deps ./... in ship/: %d packages, none from github.com/codenotary", n)
}
