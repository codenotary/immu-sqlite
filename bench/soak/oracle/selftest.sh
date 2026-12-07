#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
#
# Self-test of the oracle checker (docs/phase6-soak.md, section 10): one
# positive run and four negative runs, each on its own copy of the fixture
# build/soak/fixture (which is never modified). Exit 0 only when every
# expectation holds. Needs no immudb server: the replica check is not run.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
bin="$root/build/soak/oracle"
fix="$root/build/soak/fixture"
work="$root/build/soak"
fail=0

if [ ! -d "$fix" ]; then
	echo "selftest: $fix is missing; the fixture is built by the soak harness" >&2
	exit 2
fi
(cd "$here" && GOPROXY=off go build -o "$bin" .)

ok() { echo "ok   $*"; }
bad() { echo "FAIL $*"; fail=1; }

# run DIR CK: runs the checker; sets rc to its exit status.
run() {
	rc=0
	"$bin" -dir "$1" -checkpoint "$2" >"$1/selftest-$2.out" 2>&1 || rc=$?
}

# expect_json DIR CK PYTHON-EXPRESSION: asserts the expression on the JSON.
expect_json() {
	if python3 -I -c '
import json, sys
d = json.load(open(sys.argv[1]))
sys.exit(0 if eval(sys.argv[2]) else 1)' "$1/checkpoints/$2.json" "$3"; then
	ok "$4"
else
	bad "$4 ($3)"
fi
}

fresh() {
	rm -rf "$work/$1"
	cp -R "$fix" "$work/$1"
}

# ---- positive: the fixture is clean -------------------------------------
fresh b-test
run "$work/b-test" 1
if [ "$rc" -eq 0 ]; then ok "positive: exit 0"; else bad "positive: exit $rc, see $work/b-test/selftest-1.out"; fi
expect_json "$work/b-test" 1 \
	'd["violation_count"] == 0 and d["exit"] == 0 and d["immudb_txs"] == 2401 and d["catalog_txs"] == 3 and d["writer_txs"] == 2398 and d["oracle_lines"] == 2398 and len(d["writers"]) == 4 and all(w["matched"] == w["oracle_lines"] for w in d["writers"].values())' \
	"positive: 2,398 lines matched one to one across 4 writers, 3 catalog txs skipped"

# ---- (a) a line deleted from the middle of a writer's file -------------
fresh b-neg-a
sed '300d' "$work/b-neg-a/oracle-1.jsonl" >"$work/b-neg-a/o.tmp" && mv "$work/b-neg-a/o.tmp" "$work/b-neg-a/oracle-1.jsonl"
run "$work/b-neg-a" 1
if [ "$rc" -eq 1 ]; then ok "(a) deleted line: exit 1"; else bad "(a) deleted line: exit $rc"; fi
expect_json "$work/b-neg-a" 1 \
	'sorted({v["kind"] for v in d["violations"]}) == ["seq_gap", "unlogged_tx"]' \
	"(a) deleted line: reported as unlogged_tx (immudb tx without a line) and seq_gap"

# ---- (b) one hash changed in an oracle line ----------------------------
fresh b-neg-b
python3 -I -c '
import re, sys
p = sys.argv[1]
lines = open(p).read().split("\n")
l = lines[99]
h = re.findall(r"\"([0-9a-f]{64})\"", l)[0]
new = ("1" if h[0] == "0" else "0") + h[1:]
lines[99] = l.replace(h, new, 1)
open(p, "w").write("\n".join(lines))' "$work/b-neg-b/oracle-2.jsonl"
run "$work/b-neg-b" 1
if [ "$rc" -eq 1 ]; then ok "(b) changed hash: exit 1"; else bad "(b) changed hash: exit $rc"; fi
expect_json "$work/b-neg-b" 1 \
	'sorted({v["kind"] for v in d["violations"]}) == ["row_hash"]' \
	"(b) changed hash: reported as row_hash"

# ---- (c) last line of a writer, without and then with a restart --------
fresh b-neg-c
sed '$d' "$work/b-neg-c/oracle-3.jsonl" >"$work/b-neg-c/o.tmp" && mv "$work/b-neg-c/o.tmp" "$work/b-neg-c/oracle-3.jsonl"
run "$work/b-neg-c" 1
if [ "$rc" -eq 1 ]; then ok "(c) last line, no events.jsonl: exit 1"; else bad "(c) last line, no events.jsonl: exit $rc"; fi
expect_json "$work/b-neg-c" 1 \
	'sorted({v["kind"] for v in d["violations"]}) == ["unlogged_tx"] and d["events"].startswith("absent")' \
	"(c) last line, no events.jsonl: reported as unlogged_tx"
python3 -I -c '
import json, sys, time
ev = {"t": time.time_ns(), "event": "restart", "target": "soakd", "detail": {"note": "selftest (c)"}}
open(sys.argv[1], "w").write(json.dumps(ev, separators=(",", ":")) + "\n")' "$work/b-neg-c/events.jsonl"
run "$work/b-neg-c" 2
if [ "$rc" -eq 0 ]; then ok "(c) same copy with a restart after the commit: exit 0"; else bad "(c) with restart: exit $rc"; fi
expect_json "$work/b-neg-c" 2 \
	'd["violation_count"] == 0 and d["writers"]["3"]["unlogged_allowed"] == 1' \
	"(c) with restart: the unlogged commit is charged to that restart"

# ---- (d) ledger bypassed with plain SQL on the copy ---------------------
fresh b-neg-d
python3 -I -c '
import sqlite3, sys
c = sqlite3.connect(sys.argv[1])
c.execute("DROP TRIGGER \"_immu_au_orders\"")
c.execute("UPDATE orders SET total = total + 1 WHERE id = 1099511627777")
c.commit()
c.close()' "$work/b-neg-d/immu.db"
run "$work/b-neg-d" 1
if [ "$rc" -eq 1 ]; then ok "(d) trigger dropped and row updated by SQL: exit 1"; else bad "(d) bypass: exit $rc"; fi
expect_json "$work/b-neg-d" 1 \
	'any(v["kind"] == "audit" for v in d["violations"]) and len(d["audit"]) > 0' \
	"(d) bypass: caught by immu_audit"

if [ "$fail" -eq 0 ]; then
	echo "selftest: all expectations hold"
else
	echo "selftest: FAILED" >&2
fi
exit "$fail"
