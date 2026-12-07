#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# Plan-change 52, step 4: normal_path.c against src/ of commit OLD and of the
# working tree, alternating, REPS times each. Prints the median of wall and
# CPU time per transaction and the ratio new/old.
#   spike/group-commit/normal_path.sh [DIR]     (default build/pc52/normal-path)
set -u
cd "$(dirname "$0")/../.."
W=${1:-build/pc52/normal-path}; OLD=${OLD:-21eb376}; REPS=${REPS:-9}; N=${N:-30000}
SQ=$(ls -d build/sqlite-amalgamation-* | head -1)
mkdir -p "$W/old"; rm -rf "$W/old/src"; git archive "$OLD" src | tar -x -C "$W/old" || exit 2
for v in old new; do
  if [ $v = old ]; then S=$W/old/src; else S=src; fi
  cc -std=c99 -O2 -DSQLITE_CORE -I$S -I"$SQ" $S/immu.c $S/immu_verify.c spike/group-commit/normal_path.c build/sqlite3.o -o "$W/np_$v" || exit 2
done
: > "$W/runs.txt"
for idx in 0 1; do
  for rep in $(seq 1 "$REPS"); do
    if [ $((rep % 2)) = 1 ]; then order="old new"; else order="new old"; fi
    for v in $order; do echo "$idx $v $("$W/np_$v" "$W/np.db" "$N" $idx)" >> "$W/runs.txt"; done
  done
done
rm -f "$W/np.db" "$W/np.db-wal" "$W/np.db-shm"
python3 - "$W/runs.txt" <<'PY'
import sys, statistics as st
rows = [l.split() for l in open(sys.argv[1])]
for idx in "01":
    m = {}
    for v in ("old", "new"):
        w = [float(r[2]) for r in rows if r[0] == idx and r[1] == v]; c = [float(r[3]) for r in rows if r[0] == idx and r[1] == v]
        m[v] = (st.median(w), st.median(c), min(c), max(c), len(c))
        print("index %s  %s  runs %d  wall median %.1f us  cpu median %.2f us (min %.2f, max %.2f)" % (("off", "on")[int(idx)], v, m[v][4], m[v][0], m[v][1], m[v][2], m[v][3]))
    print("index %s  new/old: wall %+.1f %%, cpu %+.1f %%, cpu by minimum %+.1f %%" % (("off", "on")[int(idx)], 100 * (m["new"][0] / m["old"][0] - 1), 100 * (m["new"][1] / m["old"][1] - 1), 100 * (m["new"][2] / m["old"][2] - 1)))
PY
