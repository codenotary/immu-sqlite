#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
#
# Plan-change 52, step 4 (docs/decisions/group-commit.md): the gain with the
# real mechanism, and the cost of the change on the normal path.
#
#   spike/group-commit/bench4.sh [DIR]        (default build/pc52/bench4)
#
# TPC-C-style driver (spike/perf-2026-11-18/system/tpcc_sys.c), 4 warehouses,
# 8 workers feeding one writer, engines immu and immu-idx. Two builds of the
# same driver: "old" with src/ of commit OLD (before the functions), "new"
# with src/ of the working tree.
#
#   A  old build, a flush per commit                  (the current build)
#   B  new build, a flush per commit, switch never on (the normal path)
#   C  new build, immu_group_commit('on'), the writer defers and calls
#      immu_flush() before it acknowledges a batch of up to 8 commits
#   D  new build, batches of up to 8 with the sync skipped in a VFS shim
#      (the method of step 1, for comparison; not something an application
#      may do)
#
# Part 1: A B C D with fullfsync on, REPS times, order rotated per repetition.
# Part 2: A and B with fullfsync off, where the flush is cheap and the CPU
#         cost of the extension shows.
# Output: DIR/results.jsonl, DIR/summary.txt.
set -u
cd "$(dirname "$0")/../.."
W=${1:-build/pc52/bench4}
OLD=${OLD:-21eb376}
TPL=${TPL:-build/pc50/tpcc/tpl}   # immu.db and immu-idx.db, 4 warehouses, loaded by tpcc_sys -loadonly
REPS=${REPS:-4}; SECS=${SECS:-120}; WARM=${WARM:-15}; SECS2=${SECS2:-60}; REPS2=${REPS2:-4}
SQ=$(ls -d build/sqlite-amalgamation-* | head -1)
case $(uname -s) in Darwin) LIBS=""; DEFS="-D_DARWIN_C_SOURCE";; *) LIBS="-lm -lpthread -ldl"; DEFS="-D_GNU_SOURCE";; esac
mkdir -p "$W/old" "$W/run"
[ -f build/pc52/bin/sqlite3.o ] || { mkdir -p build/pc52/bin; cc -O2 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -c "$SQ/sqlite3.c" -o build/pc52/bin/sqlite3.o || exit 2; }
# OLDSRC: a directory with src/ of commit OLD, where git is not at hand (a container)
rm -rf "$W/old/src"; if [ -n "${OLDSRC:-}" ]; then cp -R "$OLDSRC" "$W/old/src" || exit 2; else git archive "$OLD" src | tar -x -C "$W/old" || exit 2; fi
for v in old new; do
  if [ $v = old ]; then S=$W/old/src; else S=src; fi
  cc -std=c11 -O2 -g $DEFS -DSQLITE_CORE -I$S -I"$SQ" $S/immu.c $S/immu_verify.c \
    spike/perf-2026-11-18/system/tpcc_sys.c build/pc52/bin/sqlite3.o -o "$W/tpcc_$v" $LIBS || exit 2
done
{ date; uname -a; if [ "$(uname -s)" = Linux ]; then nproc; findmnt -no SOURCE,FSTYPE,OPTIONS -T "$W"; else sysctl -n machdep.cpu.brand_string hw.ncpu; fi
  echo "old: $OLD  new: $(git rev-parse --short HEAD)$(git diff --quiet -- src || echo ' + uncommitted src changes')"; uptime; } > "$W/machine.txt" 2>&1
R=$W/results.jsonl; : > "$R"; : > "$W/log.txt"

one() { # part engine config rep seconds fsync
  local part=$1 e=$2 c=$3 rep=$4 secs=$5 fs=$6 prog args out
  case $c in
    A) prog=tpcc_old; args="-group 1";;
    B) prog=tpcc_new; args="-group 1";;
    C) prog=tpcc_new; args="-group 8 -gc 1";;
    D) prog=tpcc_new; args="-group 8";;
  esac
  rm -f "$W/run/x.db" "$W/run/x.db-wal" "$W/run/x.db-shm"
  cp "$TPL/$e.db" "$W/run/x.db" || exit 2
  echo "$(date +%T) part $part rep $rep $e $c" | tee -a "$W/log.txt"
  out=$("$W/$prog" -db "$W/run/x.db" -engine $e -warehouses 4 -reuse -workers 8 -mode queue -fsync $fs $args \
          -seconds $secs -warmup $WARM 2>> "$W/log.txt") || { echo "  run failed" | tee -a "$W/log.txt"; [ -n "$out" ] || out=null; }
  printf '{"part":%s,"engine":"%s","config":"%s","rep":%s,"r":%s}\n' $part $e $c $rep "$(printf '%s' "$out" | tr -d '\n')" >> "$R"
}

ORDERS=("A B C D" "B A D C" "C D A B" "D C B A")
for rep in $(seq 1 "$REPS"); do
  for e in immu immu-idx; do
    for c in ${ORDERS[$(( (rep - 1) % 4 ))]}; do one 1 $e $c $rep "$SECS" full; done
  done
done
ORDERS2=("A B" "B A")
[ "$REPS2" -gt 0 ] && for rep in $(seq 1 "$REPS2"); do
  for e in immu immu-idx; do
    for c in ${ORDERS2[$(( (rep - 1) % 2 ))]}; do one 2 $e $c $rep "$SECS2" plain; done
  done
done
rm -f "$W/run/x.db" "$W/run/x.db-wal" "$W/run/x.db-shm"

python3 - "$R" > "$W/summary.txt" <<'PY'
import json, sys
rows = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
bad = [r for r in rows if not r["r"] or not r["r"].get("ok")]
print("runs: %d, failed or not ok: %d" % (len(rows), len(bad)))
def vals(part, e, c, key="nopm"):
    return [r["r"][key] for r in rows if r["part"] == part and r["engine"] == e and r["config"] == c and r["r"]]
def mean(v): return sum(v) / len(v) if v else float("nan")
names = {"A": "old build, flush per commit", "B": "new build, switch off", "C": "new build, group commit (real)", "D": "new build, shim batches"}
for part, title in ((1, "fullfsync on"), (2, "fullfsync off")):
    print("\n%s (new-orders per minute)" % title)
    for e in ("immu", "immu-idx"):
        a = vals(part, e, "A")
        for c in "ABCD":
            v = vals(part, e, c)
            if not v: continue
            line = "  %-9s %s %-31s %-38s mean %7.0f" % (e, c, names[c], " ".join("%.0f" % x for x in v), mean(v))
            if c != "A" and a: line += "   x%.3f of A" % (mean(v) / mean(a))
            if c == "B" and len(v) == len(a): line += "   per rep: " + " ".join("%+.1f%%" % (100 * (y / x - 1)) for x, y in zip(a, v))
            if c in "CD":
                p50, p99 = vals(part, e, c, "w_p50"), vals(part, e, c, "w_p99")
                cm, sy = vals(part, e, c, "wr_commits"), vals(part, e, c, "wr_syncs")
                line += "   write p50 %.1f ms p99 %.1f ms, %.1f commits per flush" % (mean(p50), mean(p99), sum(cm) / max(1, sum(sy)))
            print(line)
PY
cat "$W/summary.txt"
