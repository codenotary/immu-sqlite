#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Plan-change 52, step 1 (docs/decisions/group-commit.md): what does a flush
# cost on this machine, and what does sharing it give?
#
#   spike/group-commit/measure.sh [DIR]
#
# DIR is where the database files go: put it on the disk to be measured
# (default build/pc52/measure). Needs cc, make, curl or the SQLite source
# already fetched, about 8 GiB free in DIR and about 30 minutes.
#
# 1. probe: commits per second with a flush per commit, per 8 and per 16
#    (plain SQLite, through the mechanism the design proposes).
# 2. TPC-C-style, 8 workers feeding one writer, immu and immu with the
#    index: a flush per commit against one flush per batch of up to 8.
#    The batch run skips the sync in a VFS shim, as in plan-changes 52:
#    it is a measurement, not something an application may do.
#
# Output: DIR/machine.txt, DIR/probe.out, DIR/results.jsonl, DIR/summary.txt.
set -eu
cd "$(dirname "$0")/../.."
ROOT=$(pwd)
W=${1:-build/pc52/measure}
SECONDS_RUN=${SECONDS_RUN:-120}; WARMUP=${WARMUP:-15}; REPS=${REPS:-2}; WH=${WH:-4}
mkdir -p "$W/tpl" "$W/run"
W=$(cd "$W" && pwd)
B=$ROOT/build/pc52/bin; mkdir -p "$B"
SQ=$(ls -d "$ROOT"/build/sqlite-amalgamation-* 2>/dev/null | head -1 || true)
if [ -z "$SQ" ]; then make sqlite; SQ=$(ls -d "$ROOT"/build/sqlite-amalgamation-* | head -1); fi
case $(uname -s) in Darwin) LIBS=""; DEFS="-D_DARWIN_C_SOURCE";; *) LIBS="-lm -lpthread -ldl"; DEFS="-D_GNU_SOURCE";; esac
CC=${CC:-cc}

{
  date; uname -a
  echo "directory: $W"; df -h "$W" | tail -1
  if [ "$(uname -s)" = Linux ]; then
    grep -m1 "model name" /proc/cpuinfo || true; nproc
    findmnt -no SOURCE,FSTYPE,OPTIONS -T "$W" 2>/dev/null || true
    lsblk -o NAME,MODEL,ROTA,SIZE,TYPE 2>/dev/null || true
    dev=$(findmnt -no SOURCE -T "$W" 2>/dev/null | sed 's|/dev/||; s|p\{0,1\}[0-9]*$||') || true
    [ -n "${dev:-}" ] && [ -r "/sys/block/$dev/queue/write_cache" ] && echo "write cache of $dev: $(cat /sys/block/$dev/queue/write_cache)"
  else
    sysctl -n machdep.cpu.brand_string hw.ncpu 2>/dev/null || true
  fi
} > "$W/machine.txt" 2>&1

echo "building"
$CC -O2 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -c "$SQ/sqlite3.c" -o "$B/sqlite3.o"
$CC -O1 -I"$SQ" spike/group-commit/probe.c "$B/sqlite3.o" -o "$B/probe" $LIBS
$CC -std=c11 -O2 -g $DEFS -DSQLITE_CORE -Isrc -I"$SQ" src/immu.c src/immu_verify.c \
  spike/perf-2026-11-18/system/tpcc_sys.c "$B/sqlite3.o" -o "$B/tpcc_sys" $LIBS

echo "probe"
(cd "$W" && "$B/probe") | tee "$W/probe.out"

R=$W/results.jsonl; : > "$R"; : > "$W/log.txt"
for e in immu immu-idx; do
  echo "loading $e"
  rm -f "$W/tpl/$e.db" "$W/tpl/$e.db-wal" "$W/tpl/$e.db-shm"
  "$B/tpcc_sys" -db "$W/tpl/$e.db" -engine $e -warehouses $WH -loadonly >> "$W/load.jsonl" 2>> "$W/log.txt"
done
rep=1
while [ $rep -le $REPS ]; do
  for e in immu immu-idx; do
    for g in 1 8; do
      rm -f "$W/run/x.db" "$W/run/x.db-wal" "$W/run/x.db-shm"
      cp "$W/tpl/$e.db" "$W/run/x.db"
      echo "$(date +%T) rep $rep $e group $g" | tee -a "$W/log.txt"
      out=$("$B/tpcc_sys" -db "$W/run/x.db" -engine $e -warehouses $WH -reuse -workers 8 -mode queue -group $g \
              -seconds $SECONDS_RUN -warmup $WARMUP 2>> "$W/log.txt") || out=null
      printf '{"engine":"%s","group":%s,"rep":%s,"r":%s}\n' $e $g $rep "$(printf '%s' "$out" | tr -d '\n')" >> "$R"
    done
  done
  rep=$((rep + 1))
done
rm -f "$W/run/x.db" "$W/run/x.db-wal" "$W/run/x.db-shm"

python3 - "$R" > "$W/summary.txt" <<'PY' || echo "no python3: read results.jsonl" > "$W/summary.txt"
import json, sys
rows = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
for e in ("immu", "immu-idx"):
    v = {g: [r["r"]["nopm"] for r in rows if r["engine"] == e and r["group"] == g and r["r"]] for g in (1, 8)}
    if v[1] and v[8]:
        print("%-9s flush per commit: %s   batches of up to 8: %s   ratio of means: %.2f" % (
            e, " / ".join("%.0f" % x for x in v[1]), " / ".join("%.0f" % x for x in v[8]),
            (sum(v[8]) / len(v[8])) / (sum(v[1]) / len(v[1]))))
    else:
        print("%-9s incomplete: %s" % (e, v))
PY
cat "$W/summary.txt"
