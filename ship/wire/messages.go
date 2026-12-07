// SPDX-License-Identifier: AGPL-3.0-only

// Package wire holds the few immudb protobuf messages immu-ship needs,
// encoded and decoded by hand with protowire. Field numbers are those of
// immudb's public schema.proto (package immudb.schema); only the fields used
// are declared. Unknown fields are skipped on decode, as protobuf requires.
// No immudb code is used or copied; tests/ship-conformance checks every
// message against immudb's generated types.
package wire

import (
	"fmt"
	"sort"

	"google.golang.org/protobuf/encoding/protowire"
)

// Chunk: content = 1, metadata = 2 (map<string, bytes>).
type Chunk struct {
	Content  []byte
	Metadata map[string][]byte
}

// OpenSessionRequest: username = 1, password = 2, databaseName = 3.
type OpenSessionRequest struct {
	Username     []byte
	Password     []byte
	DatabaseName string
}

// OpenSessionResponse: sessionID = 1, serverUUID = 2.
type OpenSessionResponse struct {
	SessionID  string
	ServerUUID string
}

// Signature: publicKey = 1, signature = 2.
type Signature struct {
	PublicKey []byte
	Signature []byte
}

// ImmutableState: db = 1, txId = 2, txHash = 3, signature = 4.
type ImmutableState struct {
	Db        string
	TxID      uint64
	TxHash    []byte
	Signature *Signature
}

// TxMetadata: truncatedTxID = 1, extra = 2.
type TxMetadata struct {
	TruncatedTxID uint64
	Extra         []byte
}

// TxHeader: id = 1, prevAlh = 2, ts = 3, nentries = 4, eH = 5, blTxId = 6,
// blRoot = 7, version = 8, metadata = 9.
type TxHeader struct {
	ID       uint64
	PrevAlh  []byte
	Ts       int64
	NEntries int32
	EH       []byte
	BlTxID   uint64
	BlRoot   []byte
	Version  int32
	Metadata *TxMetadata
}

// DatabaseSettingsResponse: database = 1, settings = 2
// (DatabaseNullableSettings: replicationSettings = 2, maxKeyLen = 9,
// maxValueLen = 10, maxTxEntries = 11; ReplicationNullableSettings:
// replica = 1, primaryHost = 3). Nullable wrappers have value = 1; a nil
// pointer means the field was absent.
type DatabaseSettingsResponse struct {
	Database     string
	Replica      *bool
	PrimaryHost  *string
	MaxKeyLen    *uint32
	MaxValueLen  *uint32
	MaxTxEntries *uint32
}

// ---- encoding ----

func appendBytes(b []byte, num protowire.Number, v []byte) []byte {
	if len(v) == 0 {
		return b
	}
	b = protowire.AppendTag(b, num, protowire.BytesType)
	return protowire.AppendBytes(b, v)
}

func appendString(b []byte, num protowire.Number, v string) []byte {
	if v == "" {
		return b
	}
	b = protowire.AppendTag(b, num, protowire.BytesType)
	return protowire.AppendString(b, v)
}

func appendVarint(b []byte, num protowire.Number, v uint64) []byte {
	if v == 0 {
		return b
	}
	b = protowire.AppendTag(b, num, protowire.VarintType)
	return protowire.AppendVarint(b, v)
}

// appendMessage writes an embedded message; present even when empty.
func appendMessage(b []byte, num protowire.Number, m []byte) []byte {
	b = protowire.AppendTag(b, num, protowire.BytesType)
	return protowire.AppendBytes(b, m)
}

func (m *Chunk) Marshal() []byte {
	var b []byte
	b = appendBytes(b, 1, m.Content)
	keys := make([]string, 0, len(m.Metadata))
	for k := range m.Metadata {
		keys = append(keys, k)
	}
	sort.Strings(keys) // deterministic
	for _, k := range keys {
		var e []byte
		e = appendString(e, 1, k)
		e = appendBytes(e, 2, m.Metadata[k])
		b = appendMessage(b, 2, e)
	}
	return b
}

func (m *OpenSessionRequest) Marshal() []byte {
	var b []byte
	b = appendBytes(b, 1, m.Username)
	b = appendBytes(b, 2, m.Password)
	return appendString(b, 3, m.DatabaseName)
}

func (m *OpenSessionResponse) Marshal() []byte {
	var b []byte
	b = appendString(b, 1, m.SessionID)
	return appendString(b, 2, m.ServerUUID)
}

func (m *Signature) Marshal() []byte {
	var b []byte
	b = appendBytes(b, 1, m.PublicKey)
	return appendBytes(b, 2, m.Signature)
}

func (m *ImmutableState) Marshal() []byte {
	var b []byte
	b = appendString(b, 1, m.Db)
	b = appendVarint(b, 2, m.TxID)
	b = appendBytes(b, 3, m.TxHash)
	if m.Signature != nil {
		b = appendMessage(b, 4, m.Signature.Marshal())
	}
	return b
}

func (m *TxMetadata) Marshal() []byte {
	var b []byte
	b = appendVarint(b, 1, m.TruncatedTxID)
	return appendBytes(b, 2, m.Extra)
}

func (m *TxHeader) Marshal() []byte {
	var b []byte
	b = appendVarint(b, 1, m.ID)
	b = appendBytes(b, 2, m.PrevAlh)
	b = appendVarint(b, 3, uint64(m.Ts))
	b = appendVarint(b, 4, uint64(int64(m.NEntries))) // int32: sign-extended
	b = appendBytes(b, 5, m.EH)
	b = appendVarint(b, 6, m.BlTxID)
	b = appendBytes(b, 7, m.BlRoot)
	b = appendVarint(b, 8, uint64(int64(m.Version)))
	if m.Metadata != nil {
		b = appendMessage(b, 9, m.Metadata.Marshal())
	}
	return b
}

func nullableBool(v *bool) []byte {
	if *v {
		return appendVarint(nil, 1, 1)
	}
	return nil
}

func nullableU32(v *uint32) []byte { return appendVarint(nil, 1, uint64(*v)) }

func (m *DatabaseSettingsResponse) Marshal() []byte {
	var s, r []byte
	if m.Replica != nil {
		r = appendMessage(r, 1, nullableBool(m.Replica))
	}
	if m.PrimaryHost != nil {
		r = appendMessage(r, 3, appendString(nil, 1, *m.PrimaryHost))
	}
	if m.Replica != nil || m.PrimaryHost != nil {
		s = appendMessage(s, 2, r)
	}
	if m.MaxKeyLen != nil {
		s = appendMessage(s, 9, nullableU32(m.MaxKeyLen))
	}
	if m.MaxValueLen != nil {
		s = appendMessage(s, 10, nullableU32(m.MaxValueLen))
	}
	if m.MaxTxEntries != nil {
		s = appendMessage(s, 11, nullableU32(m.MaxTxEntries))
	}
	b := appendString(nil, 1, m.Database)
	return appendMessage(b, 2, s)
}

// ---- decoding ----

// field is one decoded protobuf field: varint value or length-delimited bytes.
type field struct {
	num protowire.Number
	typ protowire.Type
	v   uint64
	b   []byte
}

// fields walks a message and calls fn for every field. Fixed32/64 and groups
// are skipped (none of our fields uses them).
func fields(b []byte, fn func(f field) error) error {
	for len(b) > 0 {
		num, typ, n := protowire.ConsumeTag(b)
		if n < 0 {
			return fmt.Errorf("wire: bad tag: %w", protowire.ParseError(n))
		}
		b = b[n:]
		f := field{num: num, typ: typ}
		switch typ {
		case protowire.VarintType:
			f.v, n = protowire.ConsumeVarint(b)
		case protowire.BytesType:
			f.b, n = protowire.ConsumeBytes(b)
		default:
			n = protowire.ConsumeFieldValue(num, typ, b)
		}
		if n < 0 {
			return fmt.Errorf("wire: bad field %d: %w", num, protowire.ParseError(n))
		}
		b = b[n:]
		if typ == protowire.VarintType || typ == protowire.BytesType {
			if err := fn(f); err != nil {
				return err
			}
		}
	}
	return nil
}

// is reports whether f is field num of the expected wire type; a known
// field number with the wrong type is an error.
func (f field) is(num protowire.Number, typ protowire.Type) (bool, error) {
	if f.num != num {
		return false, nil
	}
	if f.typ != typ {
		return false, fmt.Errorf("wire: field %d has wire type %d", num, f.typ)
	}
	return true, nil
}

func clone(b []byte) []byte { return append([]byte(nil), b...) }

// decoder dispatches fields by number; bytes/string/varint targets.
type decoder map[protowire.Number]func(f field) error

func bytesTo(p *[]byte) func(field) error { return func(f field) error { *p = clone(f.b); return nil } }
func stringTo(p *string) func(field) error {
	return func(f field) error { *p = string(f.b); return nil }
}
func u64To(p *uint64) func(field) error { return func(f field) error { *p = f.v; return nil } }

func (d decoder) run(b []byte, types map[protowire.Number]protowire.Type) error {
	return fields(b, func(f field) error {
		fn, ok := d[f.num]
		if !ok {
			return nil
		}
		if ok, err := f.is(f.num, types[f.num]); !ok || err != nil {
			return err
		}
		return fn(f)
	})
}

const (
	vt = protowire.VarintType
	bt = protowire.BytesType
)

func (m *Chunk) Unmarshal(b []byte) error {
	*m = Chunk{}
	return decoder{
		1: bytesTo(&m.Content),
		2: func(f field) error {
			var k string
			var v []byte
			if err := (decoder{1: stringTo(&k), 2: bytesTo(&v)}).run(f.b, map[protowire.Number]protowire.Type{1: bt, 2: bt}); err != nil {
				return err
			}
			if m.Metadata == nil {
				m.Metadata = map[string][]byte{}
			}
			m.Metadata[k] = v
			return nil
		},
	}.run(b, map[protowire.Number]protowire.Type{1: bt, 2: bt})
}

func (m *OpenSessionRequest) Unmarshal(b []byte) error {
	*m = OpenSessionRequest{}
	return decoder{1: bytesTo(&m.Username), 2: bytesTo(&m.Password), 3: stringTo(&m.DatabaseName)}.
		run(b, map[protowire.Number]protowire.Type{1: bt, 2: bt, 3: bt})
}

func (m *OpenSessionResponse) Unmarshal(b []byte) error {
	*m = OpenSessionResponse{}
	return decoder{1: stringTo(&m.SessionID), 2: stringTo(&m.ServerUUID)}.
		run(b, map[protowire.Number]protowire.Type{1: bt, 2: bt})
}

func (m *Signature) Unmarshal(b []byte) error {
	*m = Signature{}
	return decoder{1: bytesTo(&m.PublicKey), 2: bytesTo(&m.Signature)}.
		run(b, map[protowire.Number]protowire.Type{1: bt, 2: bt})
}

func (m *ImmutableState) Unmarshal(b []byte) error {
	*m = ImmutableState{}
	return decoder{
		1: stringTo(&m.Db), 2: u64To(&m.TxID), 3: bytesTo(&m.TxHash),
		4: func(f field) error { m.Signature = &Signature{}; return m.Signature.Unmarshal(f.b) },
	}.run(b, map[protowire.Number]protowire.Type{1: bt, 2: vt, 3: bt, 4: bt})
}

func (m *TxMetadata) Unmarshal(b []byte) error {
	*m = TxMetadata{}
	return decoder{1: u64To(&m.TruncatedTxID), 2: bytesTo(&m.Extra)}.
		run(b, map[protowire.Number]protowire.Type{1: vt, 2: bt})
}

func (m *TxHeader) Unmarshal(b []byte) error {
	*m = TxHeader{}
	return decoder{
		1: u64To(&m.ID), 2: bytesTo(&m.PrevAlh),
		3: func(f field) error { m.Ts = int64(f.v); return nil },
		4: func(f field) error { m.NEntries = int32(f.v); return nil },
		5: bytesTo(&m.EH), 6: u64To(&m.BlTxID), 7: bytesTo(&m.BlRoot),
		8: func(f field) error { m.Version = int32(f.v); return nil },
		9: func(f field) error { m.Metadata = &TxMetadata{}; return m.Metadata.Unmarshal(f.b) },
	}.run(b, map[protowire.Number]protowire.Type{1: vt, 2: bt, 3: vt, 4: vt, 5: bt, 6: vt, 7: bt, 8: vt, 9: bt})
}

var wrapperTypes = map[protowire.Number]protowire.Type{1: vt}

func u32Wrapper(p **uint32) func(field) error {
	return func(f field) error {
		var v uint64
		if err := (decoder{1: u64To(&v)}).run(f.b, wrapperTypes); err != nil {
			return err
		}
		x := uint32(v)
		*p = &x
		return nil
	}
}

func (m *DatabaseSettingsResponse) Unmarshal(b []byte) error {
	*m = DatabaseSettingsResponse{}
	repl := func(f field) error {
		return decoder{
			1: func(f field) error {
				var v uint64
				if err := (decoder{1: u64To(&v)}).run(f.b, wrapperTypes); err != nil {
					return err
				}
				x := v != 0
				m.Replica = &x
				return nil
			},
			3: func(f field) error {
				var s string
				if err := (decoder{1: stringTo(&s)}).run(f.b, map[protowire.Number]protowire.Type{1: bt}); err != nil {
					return err
				}
				m.PrimaryHost = &s
				return nil
			},
		}.run(f.b, map[protowire.Number]protowire.Type{1: bt, 3: bt})
	}
	settings := func(f field) error {
		return decoder{2: repl, 9: u32Wrapper(&m.MaxKeyLen), 10: u32Wrapper(&m.MaxValueLen), 11: u32Wrapper(&m.MaxTxEntries)}.
			run(f.b, map[protowire.Number]protowire.Type{2: bt, 9: bt, 10: bt, 11: bt})
	}
	return decoder{1: stringTo(&m.Database), 2: settings}.run(b, map[protowire.Number]protowire.Type{1: bt, 2: bt})
}
