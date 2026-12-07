# SPDX-License-Identifier: AGPL-3.0-only
"""Turn proof messages into a C header for tests/test_verify.c.

    python3 -I tests/gen_proof_vectors.py OUT.h VECTORS_DIR PROOFS_JSON

VECTORS_DIR is tests/vectors (immudb's own messages: proofs.json, unsigned,
trusted states from transactions.json). PROOFS_JSON is build/proofs/proofs.json
from `make proofs` (our producer, signed; format in tests/immudb-verify/main.go).
Standard library only.

For every message the header carries the bytes, the trusted state, the state
the verifier must return, the expectation (SQL entries), and tamper points:
byte offsets whose change must make verification fail, found by walking the
protobuf with the field numbers of immudb's schema.proto. Structural tampers
(nested duplicate, unknown, wrong wire type, oversized length, overlong
varint) are emitted as whole rewritten messages for a subset of messages.
"""
import json
import struct
import sys

# --------------------------------------------------------------- protobuf --

# message name -> {field number: submessage name}; other fields are scalars
SUB = {
    "VerifiableSQLEntry": {1: "SQLEntry", 2: "VerifiableTx", 3: "InclusionProof"},
    "VerifiableTx": {1: "Tx", 2: "DualProof", 3: "Signature"},
    "Tx": {1: "TxHeader", 2: "TxEntry"},
    "TxHeader": {9: "TxMetadata"},
    "TxEntry": {4: "KVMetadata"},
    "SQLEntry": {4: "KVMetadata"},
    "DualProof": {1: "TxHeader", 2: "TxHeader", 7: "LinearProof", 8: "LinearAdvanceProof"},
    "LinearAdvanceProof": {2: "InclusionProof"},
    "KVMetadata": {2: "Expiration"},
}


def varint(b, i):
    v = 0
    shift = 0
    while True:
        c = b[i]
        i += 1
        v |= (c & 0x7F) << shift
        if not c & 0x80:
            return v, i
        shift += 7


def enc_varint(v):
    out = bytearray()
    while True:
        c = v & 0x7F
        v >>= 7
        if v:
            out.append(c | 0x80)
        else:
            out.append(c)
            return bytes(out)


class Field:
    """One field: num, wt, start (tag offset), voff (value offset), vend,
    value (int for varints), sub (list of Field) for submessages."""

    def __init__(self, num, wt, start, voff, vend, value, sub):
        self.num, self.wt, self.start, self.voff, self.vend = num, wt, start, voff, vend
        self.value, self.sub = value, sub


def parse(b, msg, base=0, end=None):
    """Parse b[base:end] as message msg; offsets are absolute in b."""
    if end is None:
        end = len(b)
    out = []
    i = base
    while i < end:
        start = i
        key, i = varint(b, i)
        num, wt = key >> 3, key & 7
        if wt == 0:
            v, j = varint(b, i)
            out.append(Field(num, wt, start, i, j, v, None))
            i = j
        elif wt == 2:
            ln, i = varint(b, i)
            sub = None
            name = SUB.get(msg, {}).get(num)
            if name:
                sub = parse(b, name, i, i + ln)
            out.append(Field(num, wt, start, i, i + ln, b[i : i + ln], sub))
            i += ln
        else:
            raise ValueError("unexpected wire type %d in %s" % (wt, msg))
    return out


def get(fields, num):
    for f in fields:
        if f.num == num:
            return f
    return None


def get_all(fields, num):
    return [f for f in fields if f.num == num]


# ---------------------------------------------------------------- tampers --

# flags: 1 = only when trusted tx > 0 (the dual proof is not checked
# otherwise); 2 = must still verify (fields the verifier ignores by design)
DUAL, IGNORED = 1, 2


class Tampers:
    def __init__(self):
        self.items = []  # (offset, mask, flags, name)

    def byte(self, f, name, flags=0, last=False):
        """Flip one byte of a bytes field's content."""
        if f is None or f.vend == f.voff:
            return
        off = f.vend - 1 if last else f.voff
        self.items.append((off, 0x01, flags, name))

    def varint_low(self, f, name, flags=0):
        """Flip bit 0 of a varint field's last byte (keeps the structure)."""
        if f is None:
            return
        self.items.append((f.vend - 1, 0x01, flags, name))

    def digest_list(self, fields, num, name, flags=0):
        lst = get_all(fields, num)
        for k, f in enumerate(lst):
            self.byte(f, "%s[%d]" % (name, k), flags)


def header_tampers(t, hf, name, flags=0):
    if hf is None:
        return
    h = hf.sub
    for num, fname in ((1, "id"), (3, "ts"), (4, "nentries"), (6, "blTxId"), (8, "version")):
        t.varint_low(get(h, num), "%s.%s" % (name, fname), flags)
    for num, fname in ((2, "prevAlh"), (5, "eH"), (7, "blRoot")):
        t.byte(get(h, num), "%s.%s" % (name, fname), flags)


def vtx_tampers(t, vtx, prefix, src_is_tx, tgt_bl):
    """vtx: parsed VerifiableTx fields. src_is_tx: the dual proof's source
    header is the transaction's header (trusted newer than the tx)."""
    tx = get(vtx, 1)
    header_tampers(t, get(tx.sub, 1), prefix + "tx.header")
    for k, e in enumerate(get_all(tx.sub, 2)):
        t.byte(get(e.sub, 1), "%stx.entries[%d].key" % (prefix, k))
        t.byte(get(e.sub, 2), "%stx.entries[%d].hValue" % (prefix, k))
        # vLen is covered by no hash; it is checked only when the value is sent
        t.varint_low(get(e.sub, 3), "%stx.entries[%d].vLen" % (prefix, k), 0 if get(e.sub, 5) else IGNORED)
    dp = get(vtx, 2)
    d = dp.sub
    # Target header: bound to the tx (trusted <= tx) or the trusted state.
    header_tampers(t, get(d, 2), prefix + "dual.target", 0 if not src_is_tx else DUAL)
    # Source header: the tx header when trusted > tx, else the trusted state.
    header_tampers(t, get(d, 1), prefix + "dual.source", 0 if src_is_tx else DUAL)
    t.digest_list(d, 3, prefix + "dual.inclusionProof", DUAL)
    t.digest_list(d, 4, prefix + "dual.consistencyProof", DUAL)
    t.digest_list(d, 6, prefix + "dual.lastInclusionProof", DUAL)
    if tgt_bl > 0:
        t.byte(get(d, 5), prefix + "dual.targetBlTxAlh", DUAL)
    lp = get(d, 7)
    if lp is not None:
        t.varint_low(get(lp.sub, 1), prefix + "dual.linearProof.sourceTxId", DUAL)
        t.varint_low(get(lp.sub, 2), prefix + "dual.linearProof.TargetTxId", DUAL)
        t.digest_list(lp.sub, 3, prefix + "dual.linearProof.terms", DUAL)
    lap = get(d, 8)
    if lap is not None:
        t.digest_list(lap.sub, 1, prefix + "dual.linearAdvanceProof.linearProofTerms", DUAL)
        for k, ip in enumerate(get_all(lap.sub, 2)):
            t.digest_list(ip.sub, 3, prefix + "dual.linearAdvanceProof.inclusionProofs[%d].terms" % k, DUAL)
    sig = get(vtx, 3)
    if sig is not None:
        t.byte(get(sig.sub, 1), prefix + "signature.publicKey", 0, last=True)
        t.byte(get(sig.sub, 2), prefix + "signature.signature", 0, last=True)
        t.byte(get(sig.sub, 2), prefix + "signature.signature[0]", 0)


def top_ranges(fields, nums):
    return [(f.start, f.vend) for f in fields if f.num in nums]


# ----------------------------------------------------- structural rewrites --


def rebuild(b, fields, edit):
    """Re-encode a parsed message. edit(path, field) returns the bytes to put
    in place of that field, or None to keep it (submessages re-encoded, so
    their lengths follow any change inside)."""

    def enc(fs, path):
        out = bytearray()
        for f in fs:
            p = path + (f.num,)
            r = edit(p, f)
            if r is not None:
                out += r
            elif f.sub is not None:
                inner = enc(f.sub, p)
                out += enc_varint((f.num << 3) | 2) + enc_varint(len(inner)) + inner
            else:
                out += b[f.start : f.vend]
        return bytes(out)

    return enc(fields, ())


def structural(b, kind):
    """Rewritten copies that must all fail. Returns [(name, bytes)]."""
    msg = "VerifiableSQLEntry" if kind == "sql" else "VerifiableTx"
    fields = parse(b, msg)
    vt = (2, 1) if kind == "sql" else (1,)  # path to Tx
    hdr = vt + (1,)  # path to tx.header
    dual = (2, 2) if kind == "sql" else (2,)
    tx = get(fields, 2).sub if kind == "sql" else fields
    first = get(get(tx, 1).sub, 2)  # first TxEntry

    def at(path, then, only=None):
        return rebuild(b, fields, lambda p, g: then(g) if p == path and (only is None or g is only) else None)

    raw = lambda g: b[g.start : g.vend]

    def overlong(g):
        v = bytearray(b[g.voff : g.vend])
        v[-1] |= 0x80
        return b[g.start : g.voff] + bytes(v) + b"\x00"

    f0 = fields[0]
    return [
        ("nested duplicate tx.header.id", at(hdr + (1,), lambda g: raw(g) + raw(g))),
        ("unknown field in DualProof", at(dual + (2,), lambda g: raw(g) + enc_varint(15 << 3) + b"\x01")),
        ("tx.header.id with wire type 2",
         at(hdr + (1,), lambda g: enc_varint((1 << 3) | 2) + enc_varint(g.vend - g.voff) + b[g.voff : g.vend])),
        ("overlong varint tx.header.ts", at(hdr + (3,), overlong)),
        ("oversized length", enc_varint((f0.num << 3) | 2) + enc_varint(1 << 31) + b[f0.voff :]),
        ("wire type 1", b + enc_varint((1 << 3) | 1) + b"\x00" * 8),
        ("unknown field in TxHeader", at(hdr + (1,), lambda g: raw(g) + enc_varint(10 << 3) + b"\x01")),
        ("unknown field in TxEntry", at(vt + (2,), lambda g: grow(b, g, enc_varint(9 << 3) + b"\x00"), first)),
        ("duplicate TxEntry.hValue", at(vt + (2,), lambda g: grow(b, g, raw(get(g.sub, 2))), first)),
    ]


def grow(b, g, extra):
    """Length-delimited field g of b with extra bytes appended to its content."""
    content = b[g.voff : g.vend] + extra
    return enc_varint((g.num << 3) | 2) + enc_varint(len(content)) + content


# ------------------------------------------------------------ C emission --


def c_bytes(bs):
    return ",".join(str(x) for x in bs)


def c_str(bs):
    return '"' + "".join("\\%03o" % x for x in bs) + '"'


def c_double(x):
    if x != x:  # C99 NAN is the quiet NaN 0x7ff8000000000000; so must be the bytes
        assert struct.pack(">d", x) == bytes.fromhex("7ff8000000000000")
        return "(double)NAN"
    return float(x).hex()


def c_int64(v):
    return "(-INT64_C(9223372036854775807) - 1)" if v == -(1 << 63) else "INT64_C(%d)" % v


class Out:
    def __init__(self):
        self.blob = bytearray()
        self.msgs = []
        self.flips = []
        self.tops = []
        self.structs = []  # (msg index, name, bytes)
        self.exp_code = []
        self.n_exp = 0

    def add_blob(self, b):
        off = len(self.blob)
        self.blob += b
        return off


def value_c(t, v):
    """immu_value initializer from (type, python value)."""
    if t == "NULL":
        return "{IMMU_V_NULL, 0, 0.0, NULL, 0}"
    if t == "INTEGER":
        return "{IMMU_V_INTEGER, %s, 0.0, NULL, 0}" % c_int64(v)
    if t == "FLOAT":
        return "{IMMU_V_FLOAT, 0, %s, NULL, 0}" % c_double(v)
    bs = v.encode() if isinstance(v, str) else v
    kind = "IMMU_V_VARCHAR" if t == "VARCHAR" else "IMMU_V_BLOB"
    return "{%s, 0, 0.0, (const uint8_t *)%s, %d}" % (kind, c_str(bs), len(bs))


def emit_expect(o, table_id, pkcols, pkvals, row, deleted):
    """pkcols: [(col_id, type, max_len)], pkvals: [(type, v)],
    row: [(col_id, type, v)]."""
    k = o.n_exp
    o.n_exp += 1
    o.exp_code.append(
        "static const immu_key_column tv_pkc_%d[] = {%s};" % (k, ", ".join(
            "{%d, IMMU_V_%s, %d}" % c for c in pkcols)))
    o.exp_code.append("static const immu_value tv_pk_%d[] = {%s};" % (k, ", ".join(value_c(*p) for p in pkvals)))
    o.exp_code.append("static const immu_column_value tv_row_%d[] = {%s};" % (k, ", ".join(
        "{%d, %s}" % (c, value_c(t, v)) for c, t, v in row)))
    o.exp_code.append(
        "#define TV_EXP_%d {%d, tv_pkc_%d, tv_pk_%d, %d, tv_row_%d, %d, %d}" % (
            k, table_id, k, k, len(pkcols), k, len(row), 1 if deleted else 0))
    return k


def add_message(o, set_idx, kind, b, tx_id, trusted_id, trusted_alh, next_id, next_alh, exp, structural_too,
                want=1):
    """want 0: a message that must fail as it is (no tampers derived)."""
    msg = "VerifiableSQLEntry" if kind == "sql" else "VerifiableTx"
    fields = parse(b, msg)
    t = Tampers()
    if kind == "sql":
        vtx = get(fields, 2).sub
        prefix = "verifiableTx."
        se = get(fields, 1).sub
        t.byte(get(se, 3), "sqlEntry.value[last]", last=True)
        t.byte(get(se, 3), "sqlEntry.value[0]")
        t.varint_low(get(se, 1), "sqlEntry.tx")
        t.byte(get(se, 2), "sqlEntry.key (ignored)", IGNORED, last=True)
        md = get(se, 4)
        if md is not None:
            t.varint_low(get(md.sub, 1), "sqlEntry.metadata.deleted")
        ip = get(fields, 3)
        t.varint_low(get(ip.sub, 1), "inclusionProof.leaf")
        t.varint_low(get(ip.sub, 2), "inclusionProof.width")
        t.digest_list(ip.sub, 3, "inclusionProof.terms")
        t.varint_low(get(fields, 4), "DatabaseId")
        t.varint_low(get(fields, 5), "TableId")
        t.varint_low(get(fields, 12), "MaxColId (ignored)", IGNORED)
        t.byte(get(fields, 16), "PKIDs", last=True)
        tops = top_ranges(fields, (1, 2, 3, 4, 5))
    else:
        vtx = fields
        prefix = ""
        tops = top_ranges(fields, (1, 2, 3))
    tgt = get(get(vtx, 2).sub, 2).sub
    tgt_bl = get(tgt, 6).value if get(tgt, 6) else 0
    vtx_tampers(t, vtx, prefix, trusted_id > tx_id, tgt_bl)
    if not want:
        t.items, tops, structural_too = [], [], False
    # structural rewrites
    m = len(o.msgs)
    if structural_too:
        for name, nb in structural(b, kind):
            assert nb != b, name
            o.structs.append((m, name, nb))
    off = o.add_blob(b)
    o.msgs.append(dict(set=set_idx, kind=kind, off=off, len=len(b), tx=tx_id, tid=trusted_id, talh=trusted_alh,
                       nid=next_id, nalh=next_alh, flip0=len(o.flips), nflip=len(t.items), top0=len(o.tops),
                       ntop=len(tops), exp=exp, want=want))
    o.flips += t.items
    o.tops += tops


def sql_tx_of(b):
    return get(get(parse(b, "VerifiableSQLEntry"), 1).sub, 1).value


# immudb vector script (tests/vectors/transactions.json `sql`): expected rows
# of the three SQL proofs. orders: id(1) INTEGER, customer/client(2) VARCHAR,
# total(3) FLOAT, note(4) VARCHAR added in step 8 and dropped in step 11.
IMMUDB_ROWS = {
    "sql_orders_1_since_1": (1, [(1, "INTEGER", 1), (2, "VARCHAR", "acme"), (3, "FLOAT", 130.25)]),
    # written in step 9, before the drop: keeps the dropped column 4
    "sql_orders_3_since_5": (3, [(1, "INTEGER", 3), (2, "VARCHAR", "initech"), (3, "FLOAT", -0.5),
                                 (4, "VARCHAR", "hi")]),
    "sql_orders_neg5_since_last": (-5, [(1, "INTEGER", -5), (2, "VARCHAR", "neg"), (3, "FLOAT", 0.0)]),
}

# producer tables (tests/test_proofs.c): table id, {name: (col id, type, max_len)}
PRODUCER_TABLES = {
    "orders": (1, {"id": (1, "INTEGER", 8), "customer": (2, "VARCHAR", 0), "total": (3, "FLOAT", 8)}),
    "tags": (2, {"name": (1, "VARCHAR", 32), "note": (2, "VARCHAR", 0), "data": (3, "BLOB", 0)}),
}
PK = {"orders": ["id"], "tags": ["name"]}


# --------------------------------------------------------------- synthetic --
#
# Set 2, unsigned, database "synthetic", built here. Not pinned by immudb:
# it exercises verifier paths no immudb-made input reaches.
#  - A chain of SYN_N transactions whose BlTxID lags behind id - 1, so dual
#    proofs need linear advance proofs. Proofs are built the way immudb's
#    store.DualProof / LinearProof / LinearAdvanceProof build them, with
#    RFC 6962 audit paths and consistency proofs that keep their first term.
#  - Single-transaction SQL entries with crafted row encodings and keys
#    (trusted state 0), some valid, some that must fail.

import hashlib

SYN_DB = "synthetic"
SYN_N = 12
SYN_TABLE = 7
SYN_TS = 1763164800


def sha(b):
    return hashlib.sha256(b).digest()


def leafh(x):
    return sha(b"\x00" + x)


def nodeh(l, r):
    return sha(b"\x01" + l + r)


def kpow(n):
    k = 1
    while k * 2 < n:
        k *= 2
    return k


def mth(items):
    if len(items) == 1:
        return leafh(items[0])
    k = kpow(len(items))
    return nodeh(mth(items[:k]), mth(items[k:]))


def audit_path(m, items):
    """RFC 6962 PATH(m, D[n]), m 0-based."""
    n = len(items)
    if n == 1:
        return []
    k = kpow(n)
    if m < k:
        return audit_path(m, items[:k]) + [mth(items[k:])]
    return audit_path(m - k, items[k:]) + [mth(items[:k])]


def subproof(m, items, b):
    n = len(items)
    if m == n:
        return [] if b else [mth(items)]
    k = kpow(n)
    if m <= k:
        return subproof(m, items[:k], b) + [mth(items[k:])]
    return subproof(m - k, items[k:], False) + [mth(items[:k])]


def u16(v):
    return struct.pack(">H", v)


def u32(v):
    return struct.pack(">I", v)


def u64(v):
    return struct.pack(">Q", v & 0xFFFFFFFFFFFFFFFF)


def fv(num, v):
    return b"" if v == 0 else enc_varint(num << 3) + enc_varint(v)


def fb(num, b):
    return enc_varint((num << 3) | 2) + enc_varint(len(b)) + b


def row_key(table, pks):
    """pks: [(type, value, max_len)]"""
    k = b"\x02R." + u32(1) + u32(table) + u32(0)
    for t, v, ml in pks:
        if t == "INTEGER":
            k += b"\x80" + u64(v ^ (1 << 63))
        else:
            k += b"\x80" + v + b"\x00" * (ml - len(v)) + u32(len(v))
    return k


def row_value(cols):
    """cols: [(col_id, raw bytes)]"""
    return u32(len(cols)) + b"".join(u32(c) + u32(len(v)) + v for c, v in cols)


def enc_col(t, v):
    if t == "INTEGER":
        return u64(v)
    if t == "FLOAT":
        return struct.pack(">d", v)
    return v.encode() if isinstance(v, str) else v


class SynTx:
    def __init__(self, tid, prev_alh, key, value, deleted, bl, bl_root):
        self.id, self.prev, self.key, self.value, self.deleted = tid, prev_alh, key, value, deleted
        self.bl, self.bl_root = bl, bl_root
        md = b"\x00" if deleted else b""
        self.digest = sha(u16(len(md)) + md + u16(len(key)) + key + sha(value))
        self.eh = leafh(self.digest)  # one entry
        self.inner = sha(u64(SYN_TS) + u16(1) + u16(0) + u32(1) + self.eh + u64(bl) + bl_root)
        self.alh = sha(u64(tid) + prev_alh + self.inner)

    def header_pb(self):
        return (fv(1, self.id) + fb(2, self.prev) + fv(3, SYN_TS) + fv(4, 1) + fb(5, self.eh) + fv(6, self.bl)
                + fb(7, self.bl_root) + fv(8, 1))

    def tx_pb(self):
        md = fb(4, fv(1, 1)) if self.deleted else b""
        entry = fb(1, self.key) + fb(2, sha(self.value)) + fv(3, len(self.value)) + md
        return fb(1, self.header_pb()) + fb(2, entry)


def syn_chain():
    txs = [None]
    alhs = []  # alh of tx 1..k
    prev = sha(b"")
    for k in range(1, SYN_N + 1):
        bl = max(0, k - 1 - (k % 4))  # lags by 0..3, never decreases
        root = mth(alhs[:bl]) if bl else b"\x00" * 32
        key = row_key(SYN_TABLE, [("INTEGER", k, 8)])
        value = row_value([(1, enc_col("INTEGER", k)), (2, enc_col("VARCHAR", "v%d" % k))])
        t = SynTx(k, prev, key, value, k == 9, bl, root)
        txs.append(t)
        alhs.append(t.alh)
        prev = t.alh
    return txs, alhs


def syn_dual(txs, alhs, s, t, extra_lap=False):
    """immudb's DualProof(source s, target t) as protobuf; s 0 = target only."""
    tg = txs[t]
    if s == 0:
        return fb(2, tg.header_pb())
    sr = txs[s]
    out = fb(1, sr.header_pb()) + fb(2, tg.header_pb())
    if s < tg.bl:
        out += b"".join(fb(3, x) for x in audit_path(s - 1, alhs[: tg.bl]))
    if sr.bl > 0 and sr.bl < tg.bl:
        out += b"".join(fb(4, x) for x in subproof(sr.bl, alhs[: tg.bl], False))
    elif sr.bl > 0 and sr.bl > 1:  # equal sizes: immudb sends the root's children, right first
        k = kpow(sr.bl)
        out += fb(4, mth(alhs[k : sr.bl])) + fb(4, mth(alhs[:k]))
    if tg.bl > 0:
        out += fb(5, alhs[tg.bl - 1])
        out += b"".join(fb(6, x) for x in audit_path(tg.bl - 1, alhs[: tg.bl]))
    lsrc = max(s, tg.bl)
    lp = fv(1, lsrc) + fv(2, t) + fb(3, alhs[lsrc - 1]) + b"".join(fb(3, txs[k].inner) for k in range(lsrc + 1, t + 1))
    out += fb(7, lp)
    start, end = sr.bl, min(s, tg.bl)
    if end > start + 1:
        lap = fb(1, alhs[start])  # alh of start + 1
        for k in range(start + 1, end):
            lap += fb(1, txs[k + 1].inner)
        for k in range(start + 1, end):
            lap += fb(2, b"".join(fb(3, x) for x in audit_path(k - 1, alhs[: tg.bl])))
        out += fb(8, lap)
    elif extra_lap:
        out += fb(8, b"")
    return out


def syn_sql(vtx_pb, tx, value, deleted, table, pkids, leaf=0, width=1):
    se = fv(1, tx) + fb(2, b"\x02M.ignored") + fb(3, value) + (fb(4, fv(1, 1)) if deleted else b"")
    pk = b"".join(enc_varint(i) for i in pkids)
    return (fb(1, se) + fb(2, vtx_pb) + fb(3, fv(1, leaf) + fv(2, width)) + fv(4, 1) + fv(5, table)
            + fv(12, 4) + fb(16, pk))


def synthetic(o):
    zero = b"\x00" * 32
    txs, alhs = syn_chain()
    nlap = 0
    for tx in range(1, SYN_N + 1):
        for since in range(0, SYN_N + 1):
            s, t = (since, tx) if since <= tx else (tx, since)
            dp = syn_dual(txs, alhs, s, t)
            has_lap = get(parse(dp, "DualProof"), 8) is not None
            nlap += has_lap
            pb = fb(1, txs[tx].tx_pb()) + fb(2, dp)
            nid = max(tx, since)
            talh = alhs[since - 1] if since else zero
            add_message(o, 2, "vtx", pb, tx, since, talh, nid, alhs[nid - 1], -1, (tx * 13 + since) % 17 == 0)
            if since and not has_lap:
                bad = fb(1, txs[tx].tx_pb()) + fb(2, syn_dual(txs, alhs, s, t, extra_lap=True))
                o.structs.append((len(o.msgs) - 1, "unneeded LinearAdvanceProof", bad))
            # SQL entries of the chain (row of tx `tx`)
            if since in (0, tx - 1, tx, SYN_N):
                row = [(1, "INTEGER", tx), (2, "VARCHAR", "v%d" % tx)]
                exp = emit_expect(o, SYN_TABLE, [(1, "INTEGER", 8)], [("INTEGER", tx)], row, tx == 9)
                spb = syn_sql(pb, tx, txs[tx].value, tx == 9, SYN_TABLE, [1])
                add_message(o, 2, "sql", spb, tx, since, talh, nid, alhs[nid - 1], exp, tx % 5 == 0)
    assert nlap > 0, "synthetic chain produced no linear advance proof"

    # single-transaction SQL entries with crafted rows and keys (trusted 0)
    names = []

    def one(name, pks, value, exp_row, want, deleted=False, exp_pks=None, pkids=None):
        key = row_key(SYN_TABLE, [(t, v.encode() if isinstance(v, str) else v, ml) for t, v, ml in pks])
        t = SynTx(1, sha(b""), key, value, deleted, 0, zero)
        pb = fb(1, t.tx_pb()) + fb(2, fb(2, t.header_pb()))
        spb = syn_sql(pb, 1, value, deleted, SYN_TABLE, pkids or [c for c, _ in enumerate(pks, 1)])
        epks = exp_pks or pks
        exp = emit_expect(o, SYN_TABLE, [(i + 1, t_, ml) for i, (t_, v, ml) in enumerate(epks)],
                          [(t_, v) for t_, v, ml in epks], exp_row, deleted)
        add_message(o, 2, "sql", spb, 1, 0, zero, 1, t.alh, exp, False, want)
        names.append(name)

    I, V, F, B = "INTEGER", "VARCHAR", "FLOAT", "BLOB"
    base = [(1, I, 1), (2, V, "a")]
    enc = lambda cols: row_value([(c, enc_col(t, v)) for c, t, v in cols])
    one("row ok", [(I, 1, 8)], enc(base), base, 1)
    one("row trailing byte", [(I, 1, 8)], enc(base) + b"\x00", base, 0)
    one("row column repeated", [(I, 1, 8)], row_value([(1, u64(1)), (2, b"a"), (2, b"a")]),
        base + [(3, V, "a")], 0)
    one("row count above columns", [(I, 1, 8)], u32(3) + enc(base)[4:], base + [(3, V, "a")], 0)
    one("row INTEGER of 4 bytes", [(I, 1, 8)], row_value([(1, u64(1)), (2, b"a"), (3, u32(0))]),
        base + [(3, I, 0)], 0)
    one("row column not expected", [(I, 1, 8)], enc(base + [(3, V, "x")]), base, 0)
    one("row dropped column listed", [(I, 1, 8)], enc(base + [(4, V, "hi")]), base + [(4, V, "hi")], 1)
    one("row NULL column listed as absent", [(I, 1, 8)], enc(base), base + [(3, "NULL", None)], 1)
    one("row FLOAT NaN bits", [(I, 1, 8)], enc(base + [(3, F, float("nan"))]), base + [(3, F, float("nan"))], 1)
    one("row FLOAT -0.0 expected 0.0", [(I, 1, 8)], enc(base + [(3, F, -0.0)]), base + [(3, F, 0.0)], 0)
    one("row empty BLOB and VARCHAR", [(I, 1, 8)], enc([(1, I, 1), (2, V, ""), (3, B, b"")]),
        [(1, I, 1), (2, V, ""), (3, B, b"")], 1)
    lo = -(1 << 63)
    one("key INTEGER minimum", [(I, lo, 8)], enc([(1, I, lo)]), [(1, I, lo)], 1)
    one("key VARCHAR at max_len", [(V, "abcdefgh", 8)], enc([(1, V, "abcdefgh")]), [(1, V, "abcdefgh")], 1)
    one("key VARCHAR over max_len", [(V, "abcdefgh", 8)], enc([(1, V, "abcdefgh")]), [(1, V, "abcdefgh")], 0,
        exp_pks=[(V, "abcdefgh", 7)])
    one("key composite INTEGER, VARCHAR[8]", [(I, 5, 8), (V, "k", 8)], enc([(1, I, 5), (2, V, "k")]),
        [(1, I, 5), (2, V, "k")], 1)
    one("key composite, message PKIDs reversed", [(I, 5, 8), (V, "k", 8)], enc([(1, I, 5), (2, V, "k")]),
        [(1, I, 5), (2, V, "k")], 0, pkids=[2, 1])
    one("key composite, message PKIDs short", [(I, 5, 8), (V, "k", 8)], enc([(1, I, 5), (2, V, "k")]),
        [(1, I, 5), (2, V, "k")], 0, pkids=[1])
    one("deleted entry", [(I, 1, 8)], enc(base), base, 1, deleted=True)
    return names


def state_alh(pb):
    f = get(parse(pb, "ImmutableState"), 3)
    return bytes(f.value)


def main():
    out_h, vec_dir, proofs_json = sys.argv[1:4]
    o = Out()
    zero = b"\x00" * 32

    # ---- set 0: immudb's own messages
    txs = json.load(open(vec_dir + "/transactions.json"))
    alh0 = {t["id"]: bytes.fromhex(t["alh"]) for t in txs["transactions"]}
    pv = json.load(open(vec_dir + "/proofs.json"))
    names0 = []
    for p in pv["proofs"]:
        b = bytes.fromhex(p["protobuf"])
        since = p["prove_since_tx"]
        talh = alh0[since] if since else zero
        if p["message"].endswith("VerifiableSQLEntry"):
            tx = sql_tx_of(b)
            assert tx == p["tx_id"], p["name"]
            pkv, row = IMMUDB_ROWS[p["name"]]
            exp = emit_expect(o, 1, [(1, "INTEGER", 8)], [("INTEGER", pkv)], row, False)
            kind = "sql"
        else:
            tx = p["tx_id"]
            exp = -1
            kind = "vtx"
        nid = max(tx, since)
        add_message(o, 0, kind, b, tx, since, talh, nid, alh0[nid], exp, True)
        names0.append(p["name"])

    # ---- set 1: our producer
    pj = json.load(open(proofs_json))
    alh1 = {}
    for s in pj["states"]:
        alh1[s["tx_id"]] = state_alh(bytes.fromhex(s["pb"]))
    ntx = max(alh1)
    vtx_index = {}
    for k, v in enumerate(pj["vtx"]):
        b = bytes.fromhex(v["pb"])
        tx, since = v["tx_id"], v["prove_since_tx"]
        talh = alh1[since] if since else zero
        nid = max(tx, since)
        vtx_index[(tx, since)] = len(o.msgs)
        add_message(o, 1, "vtx", b, tx, since, talh, nid, alh1[nid], -1, k % 47 == 0)
    for k, s in enumerate(pj["sql"]):
        b = bytes.fromhex(s["pb"])
        table_id, cols = PRODUCER_TABLES[s["table"]]
        pkcols = [(cols[c][0], cols[c][1], cols[c][2]) for c in PK[s["table"]]]
        pkvals = []
        for c, pk in zip(PK[s["table"]], s["pk"]):
            assert pk["type"] == cols[c][1]
            pkvals.append((pk["type"], pk["int"] if pk["type"] == "INTEGER" else pk["str"]))
        row = []
        for name, val in s["expect"].items():
            cid, typ, _ = cols[name]
            if val.get("null"):
                row.append((cid, "NULL", None))
            elif typ == "INTEGER":
                row.append((cid, typ, val["int"]))
            elif typ == "FLOAT":
                row.append((cid, typ, val["float"]))
            elif typ == "VARCHAR":
                row.append((cid, typ, val["str"]))
            else:
                row.append((cid, typ, bytes.fromhex(val["blob_hex"])))
        exp = emit_expect(o, table_id, pkcols, pkvals, row, s["deleted"])
        since = s["prove_since_tx"]
        tx = sql_tx_of(b)
        talh = alh1[since] if since else zero
        nid = max(tx, since)
        add_message(o, 1, "sql", b, tx, since, talh, nid, alh1[nid], exp, k % 8 == 0)

    pub = bytes.fromhex(pj["public_key"]) if pj.get("public_key") else None

    # ---- set 2: synthetic (see synthetic())
    syn_names = synthetic(o)

    w = []
    w.append("/* SPDX-License-Identifier: AGPL-3.0-only */")
    w.append("/* Generated by tests/gen_proof_vectors.py from %s and %s. Do not edit. */" % (vec_dir, proofs_json))
    w.append("#include <math.h>")
    w.append("#include <stdint.h>")
    w.append("#include \"immu_verify.h\"")
    w.append("typedef struct { uint32_t off; uint8_t mask; uint8_t flags; const char *name; } tv_flip;")
    w.append("typedef struct { uint32_t start, end; } tv_range;")
    w.append("typedef struct { uint32_t table_id; const immu_key_column *pk_cols; const immu_value *pk; size_t pk_count;"
             " const immu_column_value *row; size_t row_count; int deleted; } tv_exp;")
    w.append("typedef struct { int set; int sql; uint32_t off, len; uint64_t tx; uint64_t trusted_id;"
             " uint8_t trusted_alh[32]; uint64_t next_id; uint8_t next_alh[32]; uint32_t flip0, nflip, top0, ntop;"
             " int exp; int want; } tv_msg;")
    w.append("typedef struct { uint32_t msg; const char *name; uint32_t off, len; } tv_struct;")
    w.append("#define TV_FLIP_DUAL %d" % DUAL)
    w.append("#define TV_FLIP_IGNORED %d" % IGNORED)
    w.append("static const char *const tv_set_db[3] = {%s, %s, %s};" % (
        json.dumps(txs["db_name"]), json.dumps(pj["db_name"]), json.dumps(SYN_DB)))
    if pub:
        w.append("static const uint8_t tv_pub1[65] = {%s};" % c_bytes(pub))
        w.append("static const uint8_t *const tv_set_pub[3] = {NULL, tv_pub1, NULL};")
    else:
        w.append("static const uint8_t *const tv_set_pub[3] = {NULL, NULL, NULL};")
    w.append("static const char *const tv_syn_names[] = {%s};" % ", ".join(json.dumps(n) for n in syn_names))
    w.append("#define TV_NSYN_EDGE %d" % len(syn_names))
    w.append("static const char *const tv_names0[] = {%s};" % ", ".join(json.dumps(n) for n in names0))
    w.extend(o.exp_code)
    w.append("static const tv_exp tv_exps[] = {%s};" % ", ".join("TV_EXP_%d" % k for k in range(o.n_exp)))
    # structural rewrites go into the blob too
    srows = []
    for m, name, nb in o.structs:
        srows.append("{%d, %s, %d, %d}" % (m, json.dumps(name), o.add_blob(nb), len(nb)))
    w.append("static const uint8_t tv_blob[%d] = {" % len(o.blob))
    for i in range(0, len(o.blob), 4096):
        w.append(c_bytes(o.blob[i : i + 4096]) + ",")
    w.append("};")
    w.append("static const tv_msg tv_msgs[] = {")
    for m in o.msgs:
        w.append("{%d, %d, %d, %d, UINT64_C(%d), UINT64_C(%d), {%s}, UINT64_C(%d), {%s}, %d, %d, %d, %d, %d, %d}," % (
            m["set"], 1 if m["kind"] == "sql" else 0, m["off"], m["len"], m["tx"], m["tid"], c_bytes(m["talh"]),
            m["nid"], c_bytes(m["nalh"]), m["flip0"], m["nflip"], m["top0"], m["ntop"], m["exp"], m["want"]))
    w.append("};")
    w.append("static const tv_flip tv_flips[] = {")
    for off, mask, flags, name in o.flips:
        w.append("{%d, %d, %d, %s}," % (off, mask, flags, json.dumps(name)))
    w.append("};")
    w.append("static const tv_range tv_tops[] = {%s};" % ", ".join("{%d, %d}" % r for r in o.tops))
    w.append("static const tv_struct tv_structs[] = {%s};" % ", ".join(srows))
    w.append("#define TV_NMSGS %d" % len(o.msgs))
    w.append("#define TV_NSTRUCTS %d" % len(o.structs))
    w.append("#define TV_NTX1 %d" % ntx)
    w.append("static const uint8_t tv_alh1[%d][32] = {%s};" % (ntx + 1, ", ".join(
        "{%s}" % c_bytes(alh1.get(i, zero)) for i in range(ntx + 1))))
    w.append("static const int tv_vtx1[%d][%d] = {%s};" % (ntx + 1, ntx + 1, ", ".join(
        "{%s}" % ", ".join(str(vtx_index.get((t, s), -1)) for s in range(ntx + 1)) for t in range(ntx + 1))))
    with open(out_h, "w") as f:
        f.write("\n".join(w) + "\n")
    print("%s: %d messages, %d flips, %d structural, %d bytes" % (
        out_h, len(o.msgs), len(o.flips), len(o.structs), len(o.blob)))


if __name__ == "__main__":
    main()
