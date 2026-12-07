#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
#
# Negative tests for the external verifier (bench/soak/verifier.c, phase 6
# soak section 10). Each case works on its own copy of build/soak/fixture,
# which is never written to. Every tampering must be recorded by the verifier
# as a rejection, a violation or a backwards event; a case passes only if it is.
#
#   a. the trusted state's Alh has one byte flipped: the proofs must fail;
#   b. the state's tx id is above the head: backwards;
#   c. the oracle hash of every op of writer 0 is changed: expectation
#      violations (the live rows and their proofs are fine);
#   d. one value byte of one _immu_entries row is changed (the protection
#      trigger is dropped in the copy): the transaction proof for that
#      transaction must fail. The transaction is the one the verifier checks
#      first with a fixed seed, found by a clean run with the same seed.
#
# Usage: bench/soak/verifier_selftest.sh   (after make soak-build and a fixture)
# Needs python3 (standard library, run with -I) and build/soak/verifier.

set -u
root=$(cd "$(dirname "$0")/../.." && pwd) || exit 2
cd "$root" || exit 2

V=build/soak/verifier
FIX=build/soak/fixture
W=build/soak/selftest
SEED=4

if [ ! -x "$V" ] || [ ! -d "$FIX" ]; then
  echo "selftest: need $V and $FIX (make soak-build, then build the fixture)" >&2
  exit 2
fi

rm -rf "$W"
mkdir -p "$W"
fails=0

pass() { echo "PASS $1"; }
fail() { echo "FAIL $1"; fails=$((fails + 1)); }

# summary FILE: totals of the verifier's jsonl, then one line per detail item.
summary() {
  python3 -I -c '
import json, sys
rows = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
tot = {k: sum(r[k] for r in rows) for k in ("checked", "rejected", "violations", "backwards")}
print("cycles=%d checked=%d rejected=%d violations=%d backwards=%d" %
      (len(rows), tot["checked"], tot["rejected"], tot["violations"], tot["backwards"]))
for r in rows:
    for d in r["detail"]:
        print("  detail:", d.get("class"), d.get("check"), d.get("table", ""), d.get("pk", ""), d.get("tx", ""), d.get("reason", ""))
' "$1"
}

# count FILE PATTERN: how many detail items contain PATTERN.
count_detail() {
  python3 -I -c '
import json, sys
rows = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
print(sum(1 for r in rows for d in r["detail"] if sys.argv[2] in json.dumps(d)))
' "$1" "$2"
}

# state_tx DIR and state_alh DIR read the trusted state.
state_tx() { python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1]))["tx_id"])' "$1/verifier.state"; }
state_alh() { python3 -I -c 'import json,sys; print(json.load(open(sys.argv[1]))["alh"])' "$1/verifier.state"; }

# head_tx DIR: the head the last verifier line saw.
head_tx() {
  python3 -I -c '
import json, sys
rows = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
print(rows[-1]["head_tx"])' "$1/verifier.jsonl"
}

# clean_run DIR: a short clean run that establishes a trusted state at the head.
clean_run() {
  "$V" -dir "$1" -interval 1 -duration 3 -seed 1 >"$1.log" 2>&1
  if [ $? -ne 0 ]; then
    echo "  verifier failed on the clean copy, see $1.log"
    return 1
  fi
  rm -f "$1/verifier.jsonl"
  return 0
}

# ---- a: flipped Alh in the trusted state ------------------------------------
echo "== a: trusted Alh with one flipped byte"
d=$W/a
cp -R "$FIX" "$d"
if clean_run "$d"; then
  before_tx=$(state_tx "$d")
  python3 -I -c '
import json, sys
p = sys.argv[1]
s = json.load(open(p))
a = s["alh"]
flip = "0" if a[5] != "0" else "1"
s["alh"] = a[:5] + flip + a[6:]
open(p, "w").write(json.dumps(s, separators=(",", ":")) + "\n")
' "$d/verifier.state"
  flipped=$(state_alh "$d")
  rm -f "$d/verifier.jsonl"
  "$V" -dir "$d" -interval 1 -duration 2 -seed 2 >"$d.log" 2>&1
  echo "  clean head tx $before_tx; flipped state:"
  summary "$d/verifier.jsonl" | head -8
  rej=$(python3 -I -c 'import json,sys; print(sum(json.loads(l)["rejected"] for l in open(sys.argv[1]) if l.strip()))' "$d/verifier.jsonl")
  if [ "$rej" -gt 0 ] && [ "$(state_alh "$d")" = "$flipped" ] && [ "$(state_tx "$d")" = "$before_tx" ]; then
    pass "a: $rej rejections, state not advanced"
  else
    fail "a: expected rejections and an unchanged state"
  fi
else
  fail "a: clean run"
fi

# ---- b: trusted tx above the head --------------------------------------------
echo "== b: trusted tx above the head"
d=$W/b
cp -R "$FIX" "$d"
if clean_run "$d"; then
  head=$(state_tx "$d")
  python3 -I -c '
import json, sys
p = sys.argv[1]
s = json.load(open(p))
s["tx_id"] = int(sys.argv[2]) + 5
open(p, "w").write(json.dumps(s, separators=(",", ":")) + "\n")
' "$d/verifier.state" "$head"
  above=$(state_tx "$d")
  "$V" -dir "$d" -interval 1 -duration 2 -seed 2 >"$d.log" 2>&1
  summary "$d/verifier.jsonl" | head -6
  back=$(python3 -I -c 'import json,sys; print(sum(json.loads(l)["backwards"] for l in open(sys.argv[1]) if l.strip()))' "$d/verifier.jsonl")
  if [ "$back" -gt 0 ] && [ "$(state_tx "$d")" = "$above" ]; then
    pass "b: backwards in $back cycles, state not advanced"
  else
    fail "b: expected backwards and an unchanged state"
  fi
else
  fail "b: clean run"
fi

# ---- c: oracle hashes of writer 0 changed -------------------------------------
echo "== c: oracle hash of every op of writer 0 changed"
d=$W/c
cp -R "$FIX" "$d"
python3 -I -c '
import re, sys
p = sys.argv[1]
t = open(p).read()
t, n = re.subn(r"\"[0-9a-f]{64}\"\]", "\"" + "0" * 64 + "\"]", t)
open(p, "w").write(t)
print("  changed %d hashes in %s" % (n, p))
' "$d/oracle-0.jsonl"
"$V" -dir "$d" -interval 1 -duration 15 -seed 3 >"$d.log" 2>&1
summary "$d/verifier.jsonl" | head -6
viol=$(python3 -I -c 'import json,sys; print(sum(json.loads(l)["violations"] for l in open(sys.argv[1]) if l.strip()))' "$d/verifier.jsonl")
exp=$(count_detail "$d/verifier.jsonl" "expectation")
rej=$(python3 -I -c 'import json,sys; print(sum(json.loads(l)["rejected"] for l in open(sys.argv[1]) if l.strip()))' "$d/verifier.jsonl")
if [ "$viol" -gt 0 ] && [ "$exp" -gt 0 ] && [ "$rej" -eq 0 ]; then
  pass "c: $viol expectation violations, no rejections"
else
  fail "c: expected expectation violations only (violations=$viol rejected=$rej)"
fi

# ---- d: one changed value byte of a live key's latest entry -------------------
# A value byte is covered by row proofs, not by the transaction proof (the
# transaction carries the stored hvalue), so the tampered row must be one the
# verifier samples. The first live key sampled by a pristine run with a fixed
# seed is the target; the tampered copy with the same seed samples it again.
echo "== d: one changed _immu_entries value byte of a sampled live key"
p=$W/d-pristine
cp -R "$FIX" "$p"
"$V" -dir "$p" -interval 1 -duration 1 -seed $SEED >"$p.log" 2>&1
target=$(python3 -I -c '
import json, sys
rows = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
for k in rows[0]["sampled"]:
    if k["op"] in ("i", "u"):
        print(k["table"], k["pk"])
        break
' "$p/verifier.jsonl")
if [ -z "$target" ]; then
  fail "d: the pristine run sampled no live key"
else
  set -- $target
  table=$1
  pk=$2
  d=$W/d
  cp -R "$FIX" "$d"
  python3 -I -c '
import sqlite3, struct, sys
db, table, pk = sys.argv[1], sys.argv[2], int(sys.argv[3])
c = sqlite3.connect(db)
tid = c.execute("SELECT table_id FROM _immu_tables WHERE name = ? AND disabled_tx IS NULL", (table,)).fetchone()[0]
# R. key of an INTEGER primary key: 0x02 "R." dbID tableID indexID(0) 0x80 (pk ^ 2^63), big-endian.
key = b"\x02R." + struct.pack(">III", 1, tid, 0) + b"\x80" + struct.pack(">Q", (pk ^ (1 << 63)) & 0xFFFFFFFFFFFFFFFF)
tx, value = c.execute("SELECT tx_id, value FROM _immu_entries WHERE key = ? ORDER BY tx_id DESC LIMIT 1", (key,)).fetchone()
c.execute("DROP TRIGGER _immu_entries_bu")
value = bytearray(value)
value[-1] ^= 0x01
c.execute("UPDATE _immu_entries SET value = ? WHERE key = ? AND tx_id = ?", (bytes(value), key, tx))
c.commit()
c.close()
print("  changed the last value byte of the latest entry of %s pk %d (tx %d)" % (table, pk, tx))
' "$d/immu.db" "$table" "$pk"
  "$V" -dir "$d" -interval 1 -duration 1 -seed $SEED >"$d.log" 2>&1
  summary "$d/verifier.jsonl" | head -6
  same=$(python3 -I -c '
import json, sys
a = [json.loads(l) for l in open(sys.argv[1]) if l.strip()][0]["sampled"]
b = [json.loads(l) for l in open(sys.argv[2]) if l.strip()][0]["sampled"]
print("yes" if a == b else "no")' "$p/verifier.jsonl" "$d/verifier.jsonl")
  hit=$(python3 -I -c '
import json, sys
rows = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
print(sum(1 for r in rows for x in r["detail"] if x.get("class") == "rejected" and x.get("table") == sys.argv[2] and x.get("pk") == int(sys.argv[3])))
' "$d/verifier.jsonl" "$table" "$pk")
  if [ "$same" = "yes" ] && [ "$hit" -gt 0 ]; then
    pass "d: $table pk $pk rejected ($hit rejections naming the row)"
  else
    fail "d: expected a rejection of $table pk $pk (same sample: $same, rejections naming it: $hit)"
  fi
fi

echo
if [ "$fails" -eq 0 ]; then
  echo "selftest: all four cases recorded their tampering"
  exit 0
fi
echo "selftest: $fails case(s) failed"
exit 1
