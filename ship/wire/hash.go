// SPDX-License-Identifier: AGPL-3.0-only

package wire

import (
	"crypto/ecdsa"
	"crypto/sha256"
	"encoding/binary"
	"errors"
	"fmt"
)

// TxMetadataBytes is the transaction metadata as hashed into the header:
// attribute 00 (truncated up to tx, 8 bytes) if set, then attribute 01
// (extra, 2-byte length + bytes) if not empty.
func TxMetadataBytes(md *TxMetadata) []byte {
	if md == nil {
		return nil
	}
	var b []byte
	if md.TruncatedTxID > 0 {
		b = append(b, 0x00)
		b = binary.BigEndian.AppendUint64(b, md.TruncatedTxID)
	}
	if len(md.Extra) > 0 {
		b = append(b, 0x01)
		b = binary.BigEndian.AppendUint16(b, uint16(len(md.Extra)))
		b = append(b, md.Extra...)
	}
	return b
}

// Alh recomputes a transaction's accumulated hash from a header returned by
// the server: sha256(id(8) ‖ prevAlh ‖ sha256(ts(8) ‖ version(2) ‖
// mdLen(2) ‖ md ‖ nentries(4) ‖ eh ‖ blTxId(8) ‖ blRoot)) for version 1,
// and nentries(2) without metadata for version 0.
func Alh(h *TxHeader) ([32]byte, error) {
	if len(h.PrevAlh) != 32 || len(h.EH) != 32 || len(h.BlRoot) != 32 {
		return [32]byte{}, errors.New("wire: header digest of wrong length")
	}
	var in []byte
	in = binary.BigEndian.AppendUint64(in, uint64(h.Ts))
	in = binary.BigEndian.AppendUint16(in, uint16(h.Version))
	switch h.Version {
	case 0:
		in = binary.BigEndian.AppendUint16(in, uint16(h.NEntries))
	case 1:
		md := TxMetadataBytes(h.Metadata)
		in = binary.BigEndian.AppendUint16(in, uint16(len(md)))
		in = append(in, md...)
		in = binary.BigEndian.AppendUint32(in, uint32(h.NEntries))
	default:
		return [32]byte{}, fmt.Errorf("wire: unknown header version %d", h.Version)
	}
	in = append(in, h.EH...)
	in = binary.BigEndian.AppendUint64(in, h.BlTxID)
	in = append(in, h.BlRoot...)
	inner := sha256.Sum256(in)

	var a []byte
	a = binary.BigEndian.AppendUint64(a, h.ID)
	a = append(a, h.PrevAlh...)
	a = append(a, inner[:]...)
	return sha256.Sum256(a), nil
}

// StatePayload is what immudb signs for an ImmutableState (SHA-256 of it):
// nameLen(4) ‖ name ‖ txId(8) ‖ txHash.
func StatePayload(db string, txID uint64, txHash []byte) []byte {
	var b []byte
	b = binary.BigEndian.AppendUint32(b, uint32(len(db)))
	b = append(b, db...)
	b = binary.BigEndian.AppendUint64(b, txID)
	return append(b, txHash...)
}

// VerifyState checks the state's signature with key and that it names db.
func VerifyState(st *ImmutableState, db string, key *ecdsa.PublicKey) error {
	if st.Db != db {
		return fmt.Errorf("state names database %q, want %q", st.Db, db)
	}
	if st.Signature == nil || len(st.Signature.Signature) == 0 {
		return errors.New("state is not signed")
	}
	d := sha256.Sum256(StatePayload(st.Db, st.TxID, st.TxHash))
	if !ecdsa.VerifyASN1(key, d[:], st.Signature.Signature) {
		return errors.New("state signature does not verify with --server-key")
	}
	return nil
}

// Frame splits one message into chunk contents for a client stream: the
// first chunk starts with the 8-byte big-endian message length; every chunk
// is at most size bytes, including that prefix.
func Frame(msg []byte, size int) [][]byte {
	buf := binary.BigEndian.AppendUint64(make([]byte, 0, len(msg)+8), uint64(len(msg)))
	buf = append(buf, msg...)
	var out [][]byte
	for len(buf) > 0 {
		n := min(size, len(buf))
		out = append(out, buf[:n])
		buf = buf[n:]
	}
	return out
}
