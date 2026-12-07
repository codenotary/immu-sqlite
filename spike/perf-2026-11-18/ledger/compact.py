# SPDX-License-Identifier: AGPL-3.0-only
import sqlite3, struct, sys, collections
# Estimate a lossless, type-free compaction of immudb row values:
# count, col id and length as varints; 8-byte fields as a tag + zigzag varint when shorter.
def varint(n):
    out = 0
    while True:
        out += 1; n >>= 7
        if not n: return out
def compact_len(v):
    n = struct.unpack('>I', v[:4])[0]; p = 4; L = varint(n)
    for _ in range(n):
        cid, ln = struct.unpack('>II', v[p:p+8]); p += 8
        L += varint(cid) + varint(ln)
        f = v[p:p+ln]; p += ln
        if ln == 8:
            x = struct.unpack('>q', f)[0]; z = (x << 1) ^ (x >> 63)
            L += 1 + min(8, varint(z & 0xffffffffffffffff))
        else:
            L += ln
    assert p == len(v)
    return L
c = sqlite3.connect('file:%s?immutable=1' % sys.argv[1], uri=True)
agg = collections.defaultdict(lambda: [0, 0, 0])
for tid, v in c.execute("SELECT table_id, value FROM _immu_entries WHERE table_id IS NOT NULL AND (rowid % 1) = 0 LIMIT 400000 OFFSET 0") if False else c.execute("SELECT table_id, value FROM _immu_entries WHERE table_id IS NOT NULL AND abs(random()) % 20 = 0"):
    a = agg[tid]; a[0] += 1; a[1] += len(v); a[2] += compact_len(v)
names = dict(c.execute("SELECT table_id, name FROM _immu_tables"))
T = [0, 0]
for tid, (n, raw, cmp) in sorted(agg.items(), key=lambda x: -x[1][1]):
    print('%-12s n=%7d raw %6.1f  compact %6.1f  (%.0f%%)' % (names[tid], n, raw / n, cmp / n, 100.0 * cmp / raw)); T[0] += raw; T[1] += cmp
print('total raw %.1f MiB compact %.1f MiB (sample 1/20)' % (T[0] / 2**20, T[1] / 2**20))
