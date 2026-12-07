// SPDX-License-Identifier: AGPL-3.0-only

// immudb-verify is the Phase 1 exit test: it reads protobuf messages produced
// by the C extension (ImmutableState, VerifiableTx, VerifiableSQLEntry from
// immudb's schema.proto) and verifies every one with immudb's own, unmodified
// Go functions, following what immudb's client does in VerifiedTxByID and
// VerifyRow. It also checks that tampered copies are rejected.
//
// Usage:
//
//	go run . <input.json>
//	go run . -vectors ../vectors [-write adapted.json]
//
// The second form adapts immudb's own generated vectors (tests/vectors) into
// the input format, so the verifier itself can be checked against messages
// immudb produced.
//
// Exit status 0 only if every positive check passes and every tampered copy
// fails verification.
package main

import (
	"bytes"
	"crypto/ecdsa"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"

	"github.com/codenotary/immudb/embedded/sql"
	"github.com/codenotary/immudb/embedded/store"
	"github.com/codenotary/immudb/pkg/api/schema"
	"github.com/codenotary/immudb/pkg/signer"
	"google.golang.org/protobuf/encoding/protowire"
	"google.golang.org/protobuf/proto"
	"google.golang.org/protobuf/reflect/protoreflect"
)

// sqlPrefix is the SQL engine prefix immudb's client uses (pkg/client/sql.go).
const sqlPrefix byte = 2

// maxNegatives caps the number of tampered copies checked.
const maxNegatives = 1000000

var verbose = flag.Bool("v", false, "print every rejected tampered copy and the step that rejected it")

// ---------------------------------------------------------------- input ----

type Input struct {
	DBName string `json:"db_name"`
	// PublicKey (hex, 65-byte uncompressed P-256 point): when set, every
	// state and VerifiableTx must be signed by it and is checked with
	// immudb's ImmutableState.CheckSignature, as the client does.
	PublicKey string `json:"public_key,omitempty"`
	// Claims are immu-sqlite's signed latest claims (not an immudb message):
	// checked here independently of the C code, with Go's crypto/ecdsa via
	// immudb's signer.Verify over a payload rebuilt in Go.
	Claims []ClaimIn    `json:"claims,omitempty"`
	States []StateIn    `json:"states"`
	VTx    []VTxIn      `json:"vtx"`
	SQL    []SQLEntryIn `json:"sql"`
}

type StateIn struct {
	TxID uint64 `json:"tx_id"`
	PB   string `json:"pb"`
}

type ClaimIn struct {
	Table   string `json:"table"`
	TableID uint32 `json:"table_id"`
	PK      PKIn   `json:"pk"`
	Tx      uint64 `json:"tx"`
	Deleted bool   `json:"deleted"`
	PB      string `json:"pb"`
}

type VTxIn struct {
	TxID         uint64 `json:"tx_id"`
	ProveSinceTx uint64 `json:"prove_since_tx"`
	PB           string `json:"pb"`
}

type PKIn struct {
	Type    string  `json:"type"`
	MaxLen  *int    `json:"max_len,omitempty"` // VARCHAR key columns (claims)
	Int     *int64  `json:"int,omitempty"`
	Str     *string `json:"str,omitempty"`
	BlobHex *string `json:"blob_hex,omitempty"`
}

type ValIn struct {
	Int     *int64   `json:"int,omitempty"`
	Str     *string  `json:"str,omitempty"`
	Float   *float64 `json:"float,omitempty"`
	BlobHex *string  `json:"blob_hex,omitempty"`
	Bool    *bool    `json:"bool,omitempty"`
	Null    bool     `json:"null,omitempty"`
}

type SQLEntryIn struct {
	Table        string           `json:"table"`
	PK           []PKIn           `json:"pk"`
	Expect       map[string]ValIn `json:"expect"`
	Deleted      bool             `json:"deleted"`
	ProveSinceTx uint64           `json:"prove_since_tx"`
	PB           string           `json:"pb"`
}

// -------------------------------------------------------------- results ----

type category struct {
	name   string
	checks int
	fails  []string
}

type report struct {
	order []string
	cats  map[string]*category
}

func newReport() *report { return &report{cats: map[string]*category{}} }

func (r *report) cat(name string) *category {
	c, ok := r.cats[name]
	if !ok {
		c = &category{name: name}
		r.cats[name] = c
		r.order = append(r.order, name)
	}
	return c
}

func (r *report) pass(cat string) { r.cat(cat).checks++ }

func (r *report) fail(cat, format string, args ...interface{}) {
	c := r.cat(cat)
	c.checks++
	c.fails = append(c.fails, fmt.Sprintf(format, args...))
}

func (r *report) result(cat string, err error, label string) {
	if err != nil {
		r.fail(cat, "%s: %v", label, err)
	} else {
		r.pass(cat)
	}
}

// ------------------------------------------------------------- helpers ----

// safe runs f and turns a panic (from malformed input) into an error.
func safe(f func() error) (err error) {
	defer func() {
		if p := recover(); p != nil {
			err = fmt.Errorf("panic: %v", p)
		}
	}()
	return f()
}

func decodeHex(s string) ([]byte, error) {
	return hex.DecodeString(strings.TrimSpace(s))
}

// unknownFields reports any unknown fields anywhere in m. A canonical
// producer must only emit fields that schema.proto defines.
func unknownFields(m protoreflect.Message, path string) []string {
	var out []string
	if len(m.GetUnknown()) > 0 {
		out = append(out, fmt.Sprintf("%s: %d bytes of unknown fields (%x)", path, len(m.GetUnknown()), []byte(m.GetUnknown())))
	}
	m.Range(func(fd protoreflect.FieldDescriptor, v protoreflect.Value) bool {
		p := path + "." + string(fd.Name())
		switch {
		case fd.IsMap():
			if fd.MapValue().Kind() == protoreflect.MessageKind {
				v.Map().Range(func(k protoreflect.MapKey, mv protoreflect.Value) bool {
					out = append(out, unknownFields(mv.Message(), fmt.Sprintf("%s[%v]", p, k))...)
					return true
				})
			}
		case fd.IsList():
			if fd.Kind() == protoreflect.MessageKind {
				l := v.List()
				for i := 0; i < l.Len(); i++ {
					out = append(out, unknownFields(l.Get(i).Message(), fmt.Sprintf("%s[%d]", p, i))...)
				}
			}
		case fd.Kind() == protoreflect.MessageKind:
			out = append(out, unknownFields(v.Message(), p)...)
		}
		return true
	})
	return out
}

// parseCanonical unmarshals pb into m and checks that immudb's own
// deterministic marshal gives back exactly the same bytes.
func parseCanonical(pbHex string, m proto.Message) error {
	in, err := decodeHex(pbHex)
	if err != nil {
		return fmt.Errorf("bad hex: %w", err)
	}
	if err := proto.Unmarshal(in, m); err != nil {
		return fmt.Errorf("proto.Unmarshal: %w", err)
	}
	if u := unknownFields(m.ProtoReflect(), string(m.ProtoReflect().Descriptor().Name())); len(u) > 0 {
		return fmt.Errorf("unknown fields: %s", strings.Join(u, "; "))
	}
	out, err := proto.MarshalOptions{Deterministic: true}.Marshal(m)
	if err != nil {
		return fmt.Errorf("re-marshal: %w", err)
	}
	if !bytes.Equal(in, out) {
		off := 0
		for off < len(in) && off < len(out) && in[off] == out[off] {
			off++
		}
		return fmt.Errorf("not canonical: first difference at byte offset %d (input %d bytes, Go deterministic marshal %d bytes)\n      input: %x\n      go:    %x",
			off, len(in), len(out), in, out)
	}
	return nil
}

func digest(b []byte) ([sha256.Size]byte, error) {
	var d [sha256.Size]byte
	if len(b) != sha256.Size {
		return d, fmt.Errorf("digest has %d bytes, want 32", len(b))
	}
	copy(d[:], b)
	return d, nil
}

func flip(b []byte) bool {
	if len(b) == 0 {
		return false
	}
	b[0] ^= 0x01
	return true
}

// ------------------------------------------------------------ verifier ----

type verifier struct {
	dbName   string
	states   map[uint64][sha256.Size]byte
	pub      *ecdsa.PublicKey // nil: unsigned mode
	pubBytes []byte
}

// checkSig checks a state signature the way immudb's client does after a
// verification (newState.CheckSignature(serverSigningPubKey)). In unsigned
// mode a signature must be absent.
func (v *verifier) checkSig(sig *schema.Signature, txID uint64, alh [sha256.Size]byte) error {
	if v.pub == nil {
		if sig != nil {
			return errors.New("signature present but this test has no public key (unsigned mode)")
		}
		return nil
	}
	if sig == nil {
		return errors.New("signature missing")
	}
	if !bytes.Equal(sig.PublicKey, v.pubBytes) {
		return errors.New("signature.publicKey is not the expected key")
	}
	st := &schema.ImmutableState{Db: v.dbName, TxId: txID, TxHash: alh[:], Signature: sig}
	if err := st.CheckSignature(v.pub); err != nil {
		return fmt.Errorf("ImmutableState.CheckSignature(tx %d): %w", txID, err)
	}
	return nil
}

// sigTarget is the state the client builds after verifying: the target of
// the dual proof (VerifiedTxByID / VerifyRow).
func (v *verifier) sigTarget(dp *schema.DualProof, txID, trusted uint64) (uint64, [sha256.Size]byte) {
	if trusted <= txID {
		return txID, schema.TxHeaderFromProto(dp.TargetTxHeader).Alh()
	}
	return trusted, v.states[trusted]
}

// verifyTxBody checks the transaction itself: the entry digests rebuild the
// header's EH (with immudb's own TxFromProto/BuildHashTree), and the header's
// Alh equals the state recorded right after that transaction committed.
func (v *verifier) verifyTxBody(tx *schema.Tx) error {
	if tx == nil || tx.Header == nil {
		return errors.New("tx or tx.header missing")
	}
	if int(tx.Header.Nentries) != len(tx.Entries) {
		return fmt.Errorf("header nentries=%d but %d entries", tx.Header.Nentries, len(tx.Entries))
	}
	for i, e := range tx.Entries {
		if len(e.HValue) != sha256.Size {
			return fmt.Errorf("entry %d: hValue has %d bytes", i, len(e.HValue))
		}
		if len(e.Value) > 0 && sha256.Sum256(e.Value) != [sha256.Size]byte(e.HValue) {
			return fmt.Errorf("entry %d: sha256(value) != hValue", i)
		}
	}
	claimedEh, err := digest(tx.Header.EH)
	if err != nil {
		return fmt.Errorf("header eH: %w", err)
	}
	stx := schema.TxFromProto(tx)
	// TxFromProto ignores the BuildHashTree error; run it again to see it.
	if err := stx.BuildHashTree(); err != nil {
		return fmt.Errorf("BuildHashTree: %w", err)
	}
	if got := stx.Header().Eh; got != claimedEh {
		return fmt.Errorf("EH mismatch: entries give %x, header says %x", got, claimedEh)
	}
	want, ok := v.states[tx.Header.Id]
	if !ok {
		return fmt.Errorf("no state for tx %d", tx.Header.Id)
	}
	if alh := schema.TxHeaderFromProto(tx.Header).Alh(); alh != want {
		return fmt.Errorf("header Alh %x != state txHash %x", alh, want)
	}
	return nil
}

// verifyDual does what VerifiedTxByID/VerifyRow do with the dual proof. It
// returns the header the client takes for the transaction itself (target if
// trusted <= tx, else source), so callers can pick EH from it.
func (v *verifier) verifyDual(dp *schema.DualProof, txID, trusted uint64) (*schema.TxHeader, error) {
	if dp == nil || dp.SourceTxHeader == nil || dp.TargetTxHeader == nil {
		if trusted == 0 {
			return nil, errors.New("dual proof missing (needed for the tx header even without a trusted state)")
		}
		return nil, errors.New("dual proof or one of its headers missing")
	}
	dualProof := schema.DualProofFromProto(dp)

	var sourceID, targetID uint64
	var sourceAlh, targetAlh [sha256.Size]byte
	var txHdr *schema.TxHeader

	if trusted <= txID {
		ta, ok := v.states[trusted]
		if trusted > 0 && !ok {
			return nil, fmt.Errorf("no state for trusted tx %d", trusted)
		}
		sourceID, sourceAlh = trusted, ta
		targetID, targetAlh = txID, dualProof.TargetTxHeader.Alh()
		txHdr = dp.TargetTxHeader
	} else {
		ta, ok := v.states[trusted]
		if !ok {
			return nil, fmt.Errorf("no state for trusted tx %d", trusted)
		}
		sourceID, sourceAlh = txID, dualProof.SourceTxHeader.Alh()
		targetID, targetAlh = trusted, ta
		txHdr = dp.SourceTxHeader
	}

	if trusted > 0 {
		// The client calls schema.FillMissingLinearAdvanceProof first; it is a
		// no-op when the proof carries a LinearAdvanceProof (or none is
		// needed). An offline verifier cannot fetch one, so a missing but
		// needed LinearAdvanceProof fails here.
		if !store.VerifyDualProof(dualProof, sourceID, targetID, sourceAlh, targetAlh) {
			return nil, fmt.Errorf("store.VerifyDualProof(source=%d, target=%d) failed", sourceID, targetID)
		}
	}
	return txHdr, nil
}

// verifyVTx returns the step that failed, or "" and nil.
func (v *verifier) verifyVTx(vtx *schema.VerifiableTx, txID, trusted uint64) (string, error) {
	if vtx.Tx == nil || vtx.Tx.Header == nil {
		return "shape", errors.New("tx.header missing")
	}
	if vtx.Tx.Header.Id != txID {
		return "shape", fmt.Errorf("tx.header.id=%d, want %d", vtx.Tx.Header.Id, txID)
	}
	hdr, err := v.verifyDual(vtx.DualProof, txID, trusted)
	if err != nil {
		return "dual", err
	}
	if hdr.Id != txID {
		return "dual", fmt.Errorf("dual proof header for the tx has id %d, want %d", hdr.Id, txID)
	}
	// Not done by the client, but required by the contract: the header the
	// dual proof proves must be the header of the transaction returned.
	if schema.TxHeaderFromProto(hdr).Alh() != schema.TxHeaderFromProto(vtx.Tx.Header).Alh() {
		return "dual", errors.New("tx.header differs from the dual proof's header for the same tx")
	}
	if vtx.DualProof != nil && vtx.DualProof.TargetTxHeader != nil {
		id, alh := v.sigTarget(vtx.DualProof, txID, trusted)
		if err := v.checkSig(vtx.Signature, id, alh); err != nil {
			return "signature", err
		}
	}
	if err := v.verifyTxBody(vtx.Tx); err != nil {
		return "tx", err
	}
	return "", nil
}

func pkToSQLValue(p PKIn) (*schema.SQLValue, error) {
	switch {
	case p.Int != nil:
		return &schema.SQLValue{Value: &schema.SQLValue_N{N: *p.Int}}, nil
	case p.Str != nil:
		return &schema.SQLValue{Value: &schema.SQLValue_S{S: *p.Str}}, nil
	case p.BlobHex != nil:
		b, err := decodeHex(*p.BlobHex)
		if err != nil {
			return nil, err
		}
		return &schema.SQLValue{Value: &schema.SQLValue_Bs{Bs: b}}, nil
	}
	return nil, fmt.Errorf("pk value of type %q has no int/str/blob_hex", p.Type)
}

func valToSQLValue(x ValIn) (*schema.SQLValue, error) {
	switch {
	case x.Null:
		return &schema.SQLValue{Value: &schema.SQLValue_Null{}}, nil
	case x.Int != nil:
		return &schema.SQLValue{Value: &schema.SQLValue_N{N: *x.Int}}, nil
	case x.Str != nil:
		return &schema.SQLValue{Value: &schema.SQLValue_S{S: *x.Str}}, nil
	case x.Float != nil:
		return &schema.SQLValue{Value: &schema.SQLValue_F{F: *x.Float}}, nil
	case x.Bool != nil:
		return &schema.SQLValue{Value: &schema.SQLValue_B{B: *x.Bool}}, nil
	case x.BlobHex != nil:
		b, err := decodeHex(*x.BlobHex)
		if err != nil {
			return nil, err
		}
		return &schema.SQLValue{Value: &schema.SQLValue_Bs{Bs: b}}, nil
	}
	return nil, errors.New("expected value has no int/str/float/bool/blob_hex/null")
}

// decodeRowValue decodes the row layout count(4) { colID(4) len(4) bytes }
// with immudb's exported sql.DecodeValue / sql.DecodeValueLength. Columns not
// in colTypes (dropped columns) are skipped if colID <= maxColID, as the
// client does.
func decodeRowValue(b []byte, colTypes map[uint32]string, maxColID uint32) (map[uint32]*schema.SQLValue, error) {
	if len(b) < sql.EncLenLen {
		return nil, errors.New("row value shorter than its count")
	}
	n := binary.BigEndian.Uint32(b)
	off := sql.EncLenLen
	out := make(map[uint32]*schema.SQLValue, n)
	for i := uint32(0); i < n; i++ {
		if len(b) < off+sql.EncIDLen {
			return nil, fmt.Errorf("row value truncated at column %d", i)
		}
		colID := binary.BigEndian.Uint32(b[off:])
		off += sql.EncIDLen
		t, ok := colTypes[colID]
		if !ok {
			if colID > maxColID {
				return nil, fmt.Errorf("column id %d > MaxColId %d", colID, maxColID)
			}
			vlen, voff, err := sql.DecodeValueLength(b[off:])
			if err != nil {
				return nil, err
			}
			off += vlen + voff
			continue
		}
		tv, used, err := sql.DecodeValue(b[off:], t)
		if err != nil {
			return nil, fmt.Errorf("column %d (%s): %w", colID, t, err)
		}
		out[colID] = schema.TypedValueToRowValue(tv)
		off += used
	}
	if off != len(b) {
		return nil, fmt.Errorf("%d trailing bytes after row value", len(b)-off)
	}
	return out, nil
}

// compareRow mirrors the client's verifyRowAgainst.
func compareRow(table string, expect map[string]ValIn, decoded map[uint32]*schema.SQLValue, colIdsByName map[string]uint32) error {
	names := make([]string, 0, len(expect))
	for k := range expect {
		names = append(names, k)
	}
	sort.Strings(names)
	for _, name := range names {
		key := name
		if !strings.HasPrefix(key, "(") {
			key = fmt.Sprintf("(%s.%s)", table, name)
		}
		colID, ok := colIdsByName[key]
		if !ok {
			return fmt.Errorf("column %s not in ColIdsByName", key)
		}
		want, err := valToSQLValue(expect[name])
		if err != nil {
			return fmt.Errorf("column %s: %w", key, err)
		}
		got, ok := decoded[colID]
		if !ok {
			if _, isNull := want.Value.(*schema.SQLValue_Null); isNull {
				continue
			}
			return fmt.Errorf("column %s: absent (NULL) in row, expected %v", key, want)
		}
		if got == nil || got.Value == nil {
			return fmt.Errorf("column %s: decoded nil", key)
		}
		eq, err := want.Value.(schema.SqlValue).Equal(got.Value.(schema.SqlValue))
		if err != nil {
			return fmt.Errorf("column %s: %w", key, err)
		}
		if !eq {
			return fmt.Errorf("column %s: row has %v, expected %v", key, got, want)
		}
	}
	return nil
}

// verifySQL does what the client's VerifyRow does. It returns the failed step.
func (v *verifier) verifySQL(e *schema.VerifiableSQLEntry, in *SQLEntryIn) (string, error) {
	if e.SqlEntry == nil || e.VerifiableTx == nil || e.VerifiableTx.Tx == nil ||
		e.VerifiableTx.Tx.Header == nil || e.InclusionProof == nil || e.VerifiableTx.DualProof == nil {
		return "shape", errors.New("sqlEntry, verifiableTx(.tx.header, .dualProof) or inclusionProof missing")
	}
	if len(e.PKIDs) < len(in.PK) {
		return "shape", fmt.Errorf("%d PKIDs for %d pk values", len(e.PKIDs), len(in.PK))
	}
	vTx := e.SqlEntry.Tx
	if e.VerifiableTx.Tx.Header.Id != vTx {
		return "shape", fmt.Errorf("sqlEntry.tx=%d but verifiableTx.tx.header.id=%d", vTx, e.VerifiableTx.Tx.Header.Id)
	}
	mdDeleted := e.SqlEntry.Metadata != nil && e.SqlEntry.Metadata.Deleted
	if mdDeleted != in.Deleted {
		return "shape", fmt.Errorf("sqlEntry.metadata.deleted=%v but input says deleted=%v", mdDeleted, in.Deleted)
	}

	entrySpecDigest, err := store.EntrySpecDigestFor(int(e.VerifiableTx.Tx.Header.Version))
	if err != nil {
		return "shape", err
	}

	// Rebuild the R. key from the pk values (never sqlEntry.key, the M. key).
	var valbuf bytes.Buffer
	for i, p := range in.PK {
		pkID := e.PKIDs[i]
		pkType, ok := e.ColTypesById[pkID]
		if !ok {
			return "key", fmt.Errorf("no type for pk column %d", pkID)
		}
		if !strings.EqualFold(pkType, p.Type) {
			return "key", fmt.Errorf("pk column %d has type %s, input says %s", pkID, pkType, p.Type)
		}
		pkLen, ok := e.ColLenById[pkID]
		if !ok {
			return "key", fmt.Errorf("no length for pk column %d", pkID)
		}
		sv, err := pkToSQLValue(p)
		if err != nil {
			return "key", err
		}
		enc, _, err := sql.EncodeRawValueAsKey(schema.RawValue(sv), pkType, int(pkLen))
		if err != nil {
			return "key", fmt.Errorf("EncodeRawValueAsKey: %w", err)
		}
		valbuf.Write(enc)
	}
	pkKey := sql.MapKey([]byte{sqlPrefix}, sql.RowPrefix,
		sql.EncodeID(e.DatabaseId), sql.EncodeID(e.TableId), sql.EncodeID(sql.PKIndexID), valbuf.Bytes())

	decoded, err := decodeRowValue(e.SqlEntry.Value, e.ColTypesById, e.MaxColId)
	if err != nil {
		return "row", err
	}
	if err := compareRow(in.Table, in.Expect, decoded, e.ColIdsByName); err != nil {
		return "row", err
	}

	spec := &store.EntrySpec{Key: pkKey, Value: e.SqlEntry.Value}
	if in.Deleted {
		// The client never sees deleted rows; the stored entry carries KV
		// metadata deleted=true, and the digest must include it.
		spec.Metadata = schema.KVMetadataFromProto(e.SqlEntry.Metadata)
	}

	var trusted = in.ProveSinceTx
	var ehHdr *schema.TxHeader
	if trusted <= vTx {
		ehHdr = e.VerifiableTx.DualProof.TargetTxHeader
	} else {
		ehHdr = e.VerifiableTx.DualProof.SourceTxHeader
	}
	if ehHdr == nil {
		return "inclusion", errors.New("dual proof header for EH missing")
	}
	eh, err := digest(ehHdr.EH)
	if err != nil {
		return "inclusion", err
	}
	if !store.VerifyInclusion(schema.InclusionProofFromProto(e.InclusionProof), entrySpecDigest(spec), eh) {
		return "inclusion", fmt.Errorf("store.VerifyInclusion failed (R. key %x)", pkKey)
	}

	if step, err := v.verifyVTx(e.VerifiableTx, vTx, trusted); err != nil {
		return step, err
	}
	return "", nil
}

// ------------------------------------------------------------ tampering ----

type tamper struct {
	name string
	// mutate changes the message in place; false means not applicable.
	mutate func() bool
	// mustFailAt, if set, is the step that must reject the copy.
	mustFailAt string
}

func dualTampers(get func() *schema.DualProof) []tamper {
	first := func(l func(*schema.DualProof) [][]byte) func() bool {
		return func() bool {
			dp := get()
			if dp == nil {
				return false
			}
			t := l(dp)
			return len(t) > 0 && flip(t[0])
		}
	}
	return []tamper{
		{name: "dual.inclusionProof[0]", mutate: first(func(d *schema.DualProof) [][]byte { return d.InclusionProof })},
		{name: "dual.consistencyProof[0]", mutate: first(func(d *schema.DualProof) [][]byte { return d.ConsistencyProof })},
		{name: "dual.lastInclusionProof[0]", mutate: first(func(d *schema.DualProof) [][]byte { return d.LastInclusionProof })},
		{name: "dual.targetBlTxAlh", mutate: func() bool {
			dp := get()
			return dp != nil && dp.TargetTxHeader != nil && dp.TargetTxHeader.BlTxId > 0 && flip(dp.TargetBlTxAlh)
		}},
		{name: "dual.linearProof.terms[0]", mutate: first(func(d *schema.DualProof) [][]byte {
			if d.LinearProof == nil {
				return nil
			}
			return d.LinearProof.Terms
		})},
		{name: "dual.linearProof.terms[last]", mutate: func() bool {
			dp := get()
			if dp == nil || dp.LinearProof == nil || len(dp.LinearProof.Terms) < 2 {
				return false
			}
			return flip(dp.LinearProof.Terms[len(dp.LinearProof.Terms)-1])
		}},
		{name: "dual.linearAdvanceProof.linearProofTerms[0]", mutate: first(func(d *schema.DualProof) [][]byte {
			if d.LinearAdvanceProof == nil {
				return nil
			}
			return d.LinearAdvanceProof.LinearProofTerms
		})},
		{name: "dual.linearAdvanceProof.inclusionProofs[*].terms[0]", mutate: func() bool {
			dp := get()
			if dp == nil || dp.LinearAdvanceProof == nil {
				return false
			}
			for _, ip := range dp.LinearAdvanceProof.InclusionProofs {
				if ip != nil && len(ip.Terms) > 0 {
					return flip(ip.Terms[0])
				}
			}
			return false
		}},
		{name: "dual.targetTxHeader.eH", mutate: func() bool {
			dp := get()
			return dp != nil && dp.TargetTxHeader != nil && flip(dp.TargetTxHeader.EH)
		}},
		{name: "dual.sourceTxHeader.eH", mutate: func() bool {
			dp := get()
			return dp != nil && dp.SourceTxHeader != nil && flip(dp.SourceTxHeader.EH)
		}},
	}
}

// --------------------------------------------------------------- driver ----

func run(in *Input) bool {
	r := newReport()
	v := &verifier{dbName: in.DBName, states: map[uint64][sha256.Size]byte{}}
	if in.PublicKey != "" {
		kb, err := hex.DecodeString(in.PublicKey)
		if err == nil {
			v.pub, err = signer.UnmarshalKey(kb)
		}
		if err != nil {
			fmt.Fprintf(os.Stderr, "bad public_key: %v\n", err)
			os.Exit(2)
		}
		v.pubBytes = kb
		fmt.Printf("signed mode: states and proofs must verify under the given P-256 key\n")
	}

	// States.
	for i, s := range in.States {
		label := fmt.Sprintf("states[%d] tx %d", i, s.TxID)
		st := &schema.ImmutableState{}
		if err := parseCanonical(s.PB, st); err != nil {
			r.fail("canonical", "%s: %v", label, err)
			continue
		}
		r.pass("canonical")
		err := func() error {
			if st.TxId != s.TxID {
				return fmt.Errorf("txId=%d, want %d", st.TxId, s.TxID)
			}
			if len(st.TxHash) != sha256.Size {
				return fmt.Errorf("txHash has %d bytes", len(st.TxHash))
			}
			if st.Db != in.DBName {
				return fmt.Errorf("db=%q, want %q", st.Db, in.DBName)
			}
			if err := v.checkSig(st.Signature, st.TxId, [sha256.Size]byte(st.TxHash)); err != nil {
				return err
			}
			if _, dup := v.states[st.TxId]; dup {
				return fmt.Errorf("duplicate state for tx %d", st.TxId)
			}
			return nil
		}()
		r.result("states", err, label)
		if err == nil {
			v.states[st.TxId] = [sha256.Size]byte(st.TxHash)
		}
	}

	negLeft := maxNegatives

	// VerifiableTx.
	for i, x := range in.VTx {
		label := fmt.Sprintf("vtx[%d] tx %d since %d", i, x.TxID, x.ProveSinceTx)
		m := &schema.VerifiableTx{}
		if err := parseCanonical(x.PB, m); err != nil {
			r.fail("canonical", "%s: %v", label, err)
			continue
		}
		r.pass("canonical")
		err := safe(func() error {
			step, err := v.verifyVTx(m, x.TxID, x.ProveSinceTx)
			if err != nil {
				return fmt.Errorf("[%s] %w", step, err)
			}
			return nil
		})
		r.result("vtx", err, label)
		if err != nil {
			continue
		}

		var c *schema.VerifiableTx
		get := func() *schema.DualProof { return c.DualProof }
		// With no trusted state (prove_since_tx 0) immudb's client checks no
		// dual proof at all, so tampering it proves nothing; only the tx
		// itself is checked then.
		var tampers []tamper
		if x.ProveSinceTx != 0 {
			tampers = dualTampers(get)
		}
		tampers = append(tampers,
			tamper{name: "tx.header.eH", mutate: func() bool { return flip(c.Tx.Header.EH) }},
			tamper{name: "signature.signature", mutate: func() bool {
				return c.Signature != nil && flip(c.Signature.Signature)
			}, mustFailAt: "signature"},
			tamper{name: "tx.entries[0].hValue", mutate: func() bool {
				return len(c.Tx.Entries) > 0 && flip(c.Tx.Entries[0].HValue)
			}, mustFailAt: "tx"},
		)
		for _, t := range tampers {
			if negLeft == 0 {
				break
			}
			c = proto.Clone(m).(*schema.VerifiableTx)
			if !t.mutate() {
				continue
			}
			negLeft--
			nlabel := fmt.Sprintf("%s / %s", label, t.name)
			step := "panic"
			perr := safe(func() error {
				var err error
				step, err = v.verifyVTx(c, x.TxID, x.ProveSinceTx)
				return err
			})
			switch {
			case perr == nil:
				r.fail("vtx-negative", "%s: tampered copy still verifies", nlabel)
			case t.mustFailAt != "" && step != t.mustFailAt:
				r.fail("vtx-negative", "%s: rejected at %q, expected at %q (%v)", nlabel, step, t.mustFailAt, perr)
			default:
				r.pass("vtx-negative")
				if *verbose {
					fmt.Printf("  ok   %s: rejected at %s (%v)\n", nlabel, step, perr)
				}
			}
		}
	}

	// VerifiableSQLEntry.
	for i := range in.SQL {
		x := &in.SQL[i]
		label := fmt.Sprintf("sql[%d] %s pk=%s since %d", i, x.Table, pkString(x.PK), x.ProveSinceTx)
		m := &schema.VerifiableSQLEntry{}
		if err := parseCanonical(x.PB, m); err != nil {
			r.fail("canonical", "%s: %v", label, err)
			continue
		}
		r.pass("canonical")
		err := safe(func() error {
			step, err := v.verifySQL(m, x)
			if err != nil {
				return fmt.Errorf("[%s] %w", step, err)
			}
			return nil
		})
		r.result("sql", err, label)
		if err != nil {
			continue
		}

		var c *schema.VerifiableSQLEntry
		get := func() *schema.DualProof { return c.VerifiableTx.DualProof }
		var tampers []tamper // no dual-proof tampers without a trusted state, as above
		if x.ProveSinceTx != 0 {
			tampers = dualTampers(get)
		}
		tampers = append(tampers,
			tamper{name: "verifiableTx.signature.signature", mutate: func() bool {
				return c.VerifiableTx.Signature != nil && flip(c.VerifiableTx.Signature.Signature)
			}, mustFailAt: "signature"},
			tamper{name: "inclusionProof.terms[0]", mutate: func() bool {
				return c.InclusionProof.Width > 1 && len(c.InclusionProof.Terms) > 0 && flip(c.InclusionProof.Terms[0])
			}, mustFailAt: "inclusion"},
			tamper{name: "sqlEntry.value[last]", mutate: func() bool {
				val := c.SqlEntry.Value
				if len(val) == 0 {
					return false
				}
				val[len(val)-1] ^= 0x01
				return true
			}}, // rejected at "row" when the flipped byte is a length field (decoding comes first, as in VerifyRow), else at "inclusion"
		)
		for _, t := range tampers {
			if negLeft == 0 {
				break
			}
			c = proto.Clone(m).(*schema.VerifiableSQLEntry)
			if !t.mutate() {
				continue
			}
			negLeft--
			nlabel := fmt.Sprintf("%s / %s", label, t.name)
			step := "panic"
			perr := safe(func() error {
				var err error
				if t.name == "sqlEntry.value[last]" {
					// The value is checked against expect before inclusion;
					// drop expect so the inclusion step itself is exercised.
					y := *x
					y.Expect = nil
					step, err = v.verifySQL(c, &y)
					return err
				}
				step, err = v.verifySQL(c, x)
				return err
			})
			switch {
			case perr == nil:
				r.fail("sql-negative", "%s: tampered copy still verifies", nlabel)
			case t.mustFailAt != "" && step != t.mustFailAt:
				r.fail("sql-negative", "%s: rejected at %q, expected at %q (%v)", nlabel, step, t.mustFailAt, perr)
			default:
				r.pass("sql-negative")
				if *verbose {
					fmt.Printf("  ok   %s: rejected at %s (%v)\n", nlabel, step, perr)
				}
			}
		}
	}

	// Signed latest claims.
	for i, c := range in.Claims {
		label := fmt.Sprintf("claims[%d] %s pk=%s", i, c.Table, pkString([]PKIn{c.PK}))
		raw, err := decodeHex(c.PB)
		if err == nil {
			err = v.verifyClaim(raw, &c)
		}
		r.result("claims", err, label)
		if err != nil {
			continue
		}
		// Tampered copies: every byte flipped in turn must be rejected.
		for j := range raw {
			t := append([]byte(nil), raw...)
			t[j] ^= 0x01
			if v.verifyClaim(t, &c) == nil {
				r.fail("claims-negative", "%s: flipped byte %d still verifies", label, j)
			} else {
				r.pass("claims-negative")
			}
		}
	}

	total, failures := 0, 0
	for _, name := range r.order {
		c := r.cats[name]
		total += c.checks
		failures += len(c.fails)
		fmt.Printf("%-13s %4d checks, %d failures\n", c.name+":", c.checks, len(c.fails))
		for _, f := range c.fails {
			fmt.Printf("  FAIL %s\n", f)
		}
	}
	if len(in.States) == 0 && len(in.VTx) == 0 && len(in.SQL) == 0 {
		fmt.Println("input has no messages")
		failures++
	}
	fmt.Printf("immudb-verify: %d checks, %d failures\n", total, failures)
	return failures == 0
}

func pkString(pk []PKIn) string {
	parts := make([]string, len(pk))
	for i, p := range pk {
		switch {
		case p.Int != nil:
			parts[i] = fmt.Sprint(*p.Int)
		case p.Str != nil:
			parts[i] = fmt.Sprintf("%q", *p.Str)
		case p.BlobHex != nil:
			parts[i] = "x'" + *p.BlobHex + "'"
		}
	}
	return strings.Join(parts, ",")
}

// --------------------------------------------- immudb vectors adapter ----

type vecTransactions struct {
	DBName       string `json:"db_name"`
	Transactions []struct {
		ID  uint64 `json:"id"`
		Alh string `json:"alh"`
	} `json:"transactions"`
}

type vecProofs struct {
	Proofs []struct {
		Name         string          `json:"name"`
		Table        string          `json:"table"`
		PK           json.RawMessage `json:"pk"`
		TxID         uint64          `json:"tx_id"`
		ProveSinceTx uint64          `json:"prove_since_tx"`
		Message      string          `json:"message"`
		Protobuf     string          `json:"protobuf"`
	} `json:"proofs"`
}

func i64(v int64) *int64     { return &v }
func str(v string) *string   { return &v }
func f64(v float64) *float64 { return &v }

// vectorExpect holds the row each SQL vector proves, from the SQL script in
// tests/vectors/transactions.json (column customer was later renamed client;
// column note was dropped, so it is not in ColTypesById and is skipped).
var vectorExpect = map[string]map[string]ValIn{
	"sql_orders_1_since_1": {
		"id": {Int: i64(1)}, "client": {Str: str("acme")}, "total": {Float: f64(130.25)},
	},
	"sql_orders_3_since_5": {
		"id": {Int: i64(3)}, "client": {Str: str("initech")}, "total": {Float: f64(-0.5)},
	},
	"sql_orders_neg5_since_last": {
		"id": {Int: i64(-5)}, "client": {Str: str("neg")}, "total": {Float: f64(0.0)},
	},
}

func loadVectors(dir string) (*Input, error) {
	var txs vecTransactions
	var prs vecProofs
	for f, dst := range map[string]interface{}{"transactions.json": &txs, "proofs.json": &prs} {
		b, err := os.ReadFile(filepath.Join(dir, f))
		if err != nil {
			return nil, err
		}
		if err := json.Unmarshal(b, dst); err != nil {
			return nil, fmt.Errorf("%s: %w", f, err)
		}
	}
	in := &Input{DBName: txs.DBName}
	for _, t := range txs.Transactions {
		alh, err := decodeHex(t.Alh)
		if err != nil {
			return nil, err
		}
		pb, err := proto.MarshalOptions{Deterministic: true}.Marshal(&schema.ImmutableState{Db: txs.DBName, TxId: t.ID, TxHash: alh})
		if err != nil {
			return nil, err
		}
		in.States = append(in.States, StateIn{TxID: t.ID, PB: hex.EncodeToString(pb)})
	}
	for _, p := range prs.Proofs {
		switch p.Message {
		case "immudb.schema.VerifiableTx":
			in.VTx = append(in.VTx, VTxIn{TxID: p.TxID, ProveSinceTx: p.ProveSinceTx, PB: p.Protobuf})
		case "immudb.schema.VerifiableSQLEntry":
			exp, ok := vectorExpect[p.Name]
			if !ok {
				return nil, fmt.Errorf("no expected row for vector %s", p.Name)
			}
			var pk PKIn
			var n int64
			var s string
			if err := json.Unmarshal(p.PK, &n); err == nil {
				pk = PKIn{Type: "INTEGER", Int: &n}
			} else if err := json.Unmarshal(p.PK, &s); err == nil {
				pk = PKIn{Type: "VARCHAR", Str: &s}
			} else {
				return nil, fmt.Errorf("vector %s: unsupported pk %s", p.Name, p.PK)
			}
			in.SQL = append(in.SQL, SQLEntryIn{
				Table: p.Table, PK: []PKIn{pk}, Expect: exp,
				ProveSinceTx: p.ProveSinceTx, PB: p.Protobuf,
			})
		default:
			return nil, fmt.Errorf("vector %s: unknown message %s", p.Name, p.Message)
		}
	}
	return in, nil
}

func main() {
	vectors := flag.String("vectors", "", "adapt immudb's generated vectors in this directory (tests/vectors) instead of reading an input file")
	write := flag.String("write", "", "with -vectors: also write the adapted input JSON to this file")
	flag.Usage = func() {
		fmt.Fprintf(os.Stderr, "usage: %s <input.json>\n       %s -vectors <dir> [-write out.json]\nflags: -v (list each tampered copy)\n", os.Args[0], os.Args[0])
	}
	flag.Parse()

	var in *Input
	switch {
	case *vectors != "" && flag.NArg() == 0:
		var err error
		in, err = loadVectors(*vectors)
		if err != nil {
			fmt.Fprintln(os.Stderr, "immudb-verify:", err)
			os.Exit(2)
		}
		if *write != "" {
			b, _ := json.MarshalIndent(in, "", "  ")
			if err := os.WriteFile(*write, append(b, '\n'), 0o644); err != nil {
				fmt.Fprintln(os.Stderr, "immudb-verify:", err)
				os.Exit(2)
			}
		}
	case *vectors == "" && flag.NArg() == 1:
		b, err := os.ReadFile(flag.Arg(0))
		if err != nil {
			fmt.Fprintln(os.Stderr, "immudb-verify:", err)
			os.Exit(2)
		}
		dec := json.NewDecoder(bytes.NewReader(b))
		dec.DisallowUnknownFields()
		in = &Input{}
		if err := dec.Decode(in); err != nil {
			fmt.Fprintln(os.Stderr, "immudb-verify: input:", err)
			os.Exit(2)
		}
	default:
		flag.Usage()
		os.Exit(2)
	}

	if !run(in) {
		os.Exit(1)
	}
}

// verifyClaim decodes an ImmuLatestClaim strictly (fields 1..7 in order,
// canonical), rebuilds the R. key with immudb's own key encoding, checks
// the claimed latest tx and deleted flag, that the state is one we hold, and
// the signature over the domain-separated payload with signer.Verify.
func (v *verifier) verifyClaim(b []byte, c *ClaimIn) error {
	if v.pub == nil {
		return errors.New("claims need a public key")
	}
	type fld struct {
		num  protowire.Number
		v    uint64
		data []byte
	}
	var fs []fld
	for len(b) > 0 {
		num, typ, n := protowire.ConsumeTag(b)
		if n < 0 {
			return errors.New("bad tag")
		}
		b = b[n:]
		f := fld{num: num}
		switch typ {
		case protowire.VarintType:
			f.v, n = protowire.ConsumeVarint(b)
		case protowire.BytesType:
			f.data, n = protowire.ConsumeBytes(b)
		default:
			return fmt.Errorf("wire type %d", typ)
		}
		if n < 0 {
			return errors.New("truncated field")
		}
		b = b[n:]
		if len(fs) > 0 && fs[len(fs)-1].num >= num {
			return errors.New("fields out of order or repeated")
		}
		fs = append(fs, f)
	}
	get := func(num protowire.Number) *fld {
		for i := range fs {
			if fs[i].num == num {
				return &fs[i]
			}
		}
		return nil
	}
	for _, f := range fs {
		if f.num < 1 || f.num > 7 {
			return fmt.Errorf("unknown field %d", f.num)
		}
	}
	db, key, alh, sigm := get(1), get(2), get(6), get(7)
	if db == nil || key == nil || alh == nil || sigm == nil || get(5) == nil {
		return errors.New("missing field")
	}
	var tx, deleted, stateTx uint64
	if f := get(3); f != nil {
		tx = f.v
	}
	if f := get(4); f != nil {
		deleted = f.v
	}
	stateTx = get(5).v
	if string(db.data) != v.dbName {
		return fmt.Errorf("db %q", db.data)
	}
	// R. key from immudb's encoders.
	sv, err := pkToSQLValue(c.PK)
	if err != nil {
		return err
	}
	typ, maxLen := sql.IntegerType, 8
	if c.PK.Type == "VARCHAR" {
		typ = sql.VarcharType
		if c.PK.MaxLen == nil {
			return errors.New("VARCHAR pk needs max_len")
		}
		maxLen = *c.PK.MaxLen
	}
	enc, _, err := sql.EncodeRawValueAsKey(schema.RawValue(sv), typ, maxLen)
	if err != nil {
		return err
	}
	want := sql.MapKey([]byte{sqlPrefix}, sql.RowPrefix, sql.EncodeID(1), sql.EncodeID(c.TableID), sql.EncodeID(sql.PKIndexID), enc)
	if !bytes.Equal(key.data, want) {
		return fmt.Errorf("key %x, want %x", key.data, want)
	}
	if tx != c.Tx || (deleted == 1) != c.Deleted || deleted > 1 {
		return fmt.Errorf("claim says tx %d deleted %d, expected tx %d deleted %v", tx, deleted, c.Tx, c.Deleted)
	}
	st, ok := v.states[stateTx]
	if !ok || !bytes.Equal(alh.data, st[:]) || tx > stateTx {
		return fmt.Errorf("claim state tx %d does not match a known state", stateTx)
	}
	// Signature {1 publicKey, 2 signature}.
	sig := &schema.Signature{}
	if err := proto.Unmarshal(sigm.data, sig); err != nil {
		return err
	}
	if !bytes.Equal(sig.PublicKey, v.pubBytes) {
		return errors.New("claim signed by another key")
	}
	payload := []byte("immu-sqlite/latest-claim/v1")
	payload = binary.BigEndian.AppendUint32(payload, uint32(len(db.data)))
	payload = append(payload, db.data...)
	payload = binary.BigEndian.AppendUint32(payload, uint32(len(key.data)))
	payload = append(payload, key.data...)
	payload = binary.BigEndian.AppendUint64(payload, tx)
	payload = append(payload, byte(deleted))
	payload = binary.BigEndian.AppendUint64(payload, stateTx)
	payload = append(payload, alh.data...)
	return signer.Verify(payload, sig.Signature, v.pub)
}
