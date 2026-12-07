# SPDX-License-Identifier: AGPL-3.0-only
# Before/after medians from bench/p4b.sh output. Usage: bench/p4b_compare.py OUT_DIR
import json, statistics, sys, collections
out = sys.argv[1]
def load(name):
    d = collections.defaultdict(list)
    for line in open(f"{out}/{name}.jsonl"):
        line = line.strip()
        if not line: continue
        r = json.loads(line)
        d[(r["engine"], r.get("fullfsync", True), r["workload"])].append(r)
    return d
B, A, I = load("before"), load("after"), load("immudb")
def med(rs, k): return statistics.median(r[k] for r in rs)
W = ["insert_single", "insert_batch", "update_single", "enable_existing", "prove_latest", "verify_latest", "prove_absent", "audit"]
E = ["immu-sqlite-wal", "immu-sqlite-idx-wal", "immu-sqlite-delete", "immu-sqlite-idx-delete"]
for ff in (True, False):
    print(f"\n### fullfsync={ff}  (p50 ms before -> after; ops/s before -> after; n reps)")
    for w in W:
        for e in E:
            b, a = B.get((e, ff, w)), A.get((e, ff, w))
            if not b or not a: continue
            print(f"{w:16s} {e:24s} p50 {med(b,'p50_ms'):9.3f} -> {med(a,'p50_ms'):9.3f}   ops/s {med(b,'ops_per_sec'):10.0f} -> {med(a,'ops_per_sec'):10.0f}  p99 {med(b,'p99_ms'):8.3f} -> {med(a,'p99_ms'):8.3f} n={len(b)},{len(a)}")
print("\n### immudb-embedded")
for (e, ff, w), rs in sorted(I.items()):
    print(f"{w:16s} {e} p50 {med(rs,'p50_ms'):.3f} ops/s {med(rs,'ops_per_sec'):.0f} n={len(rs)}")
