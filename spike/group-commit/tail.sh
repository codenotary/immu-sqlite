#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
#
# Plan-change 52: the write tail under group commit (p99 367 ms with the
# index in step 4), and what removes it. docs/decisions/group-commit.md,
# "The write tail".
#
#   spike/group-commit/tail.sh [DIR]          (default build/pc52/tail)
#
# Same run as configuration C of bench4.sh (8 workers, one writer, group
# commit on, batches of up to 8, fullfsync on), with the checkpointer varied:
#
#   base      PASSIVE every second, RESTART above 64 MiB of WAL (operating notes §2)
#   sync      the checkpointer syncs the database file itself before the RESTART
#   pass      one more PASSIVE before the RESTART (control: less to copy, same sync)
#   bound512  RESTART above 512 MiB instead of 64
#   b512sync  both
#   writer    the writer runs the RESTART between two batches (shared admission)
#   wrsync    the same, after the checkpointer's sync
#   sync2, sync3, b512sync3, wrsync3   two or three rounds of PASSIVE and sync before the RESTART
#   nockfull  checkpoint_fullfsync off (diagnosis only: not safe against power loss)
#
# Every run is traced (tpcc_sys -trace); tail_trace.py reads the trace.
set -u
cd "$(dirname "$0")/../.."
W=${1:-build/pc52/tail}
TPL=${TPL:-build/pc50/tpcc/tpl}
REPS=${REPS:-2}; SECS=${SECS:-120}; WARM=${WARM:-15}
VARIANTS=${VARIANTS:-"base sync sync2 sync3 pass bound512 b512sync b512sync3 writer wrsync wrsync3 nockfull"}
ENGINES=${ENGINES:-"immu-idx immu"}
SQ=$(ls -d build/sqlite-amalgamation-* | head -1)
case $(uname -s) in Darwin) LIBS=""; DEFS="-D_DARWIN_C_SOURCE";; *) LIBS="-lm -lpthread -ldl"; DEFS="-D_GNU_SOURCE";; esac
mkdir -p "$W/run" build/pc52/bin
SQO=build/pc52/bin/sqlite3.o
[ -f $SQO ] || cc -O2 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -c "$SQ/sqlite3.c" -o $SQO || exit 2
# SQOPTS: extra compile options for SQLite (for example -DHAVE_FDATASYNC=1); the object then lives in $W
if [ -n "${SQOPTS:-}" ]; then SQO=$W/sqlite3.o; cc -O2 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION $SQOPTS -c "$SQ/sqlite3.c" -o $SQO || exit 2; fi
cc -std=c11 -O2 -g $DEFS -DSQLITE_CORE -Isrc -I"$SQ" src/immu.c src/immu_verify.c \
  spike/perf-2026-11-18/system/tpcc_sys.c $SQO -o "$W/tpcc" $LIBS || exit 2
{ date; uname -a; if [ "$(uname -s)" = Linux ]; then nproc; findmnt -no SOURCE,FSTYPE,OPTIONS -T "$W"; else sysctl -n machdep.cpu.brand_string hw.ncpu; fi; git rev-parse --short HEAD; uptime; echo "SQOPTS=${SQOPTS:-}"; } > "$W/machine.txt" 2>&1
R=$W/results.jsonl; : > "$R"; : > "$W/log.txt"
for rep in $(seq 1 "$REPS"); do
  for e in $ENGINES; do
    for v in $VARIANTS; do
      case $v in
        base) a="";; sync) a="-cksync 1";; pass) a="-ckpass 1";; bound512) a="-ckbound 512";;
        b512sync) a="-ckbound 512 -cksync 1";; writer) a="-ckfair 1";; wrsync) a="-ckfair 1 -cksync 1";;
        nockfull) a="-ckfull 0";; sync2) a="-cksync 2";; sync3) a="-cksync 3";; b512sync3) a="-ckbound 512 -cksync 3";; wrsync3) a="-ckfair 1 -cksync 3";; p100) a="-ckperiod 100";; p100sync) a="-ckperiod 100 -cksyncp 1";; p25sync) a="-ckperiod 25 -cksyncp 1";; p10sync) a="-ckperiod 10 -cksyncp 1";; p25) a="-ckperiod 25";; *) echo "unknown variant $v"; exit 2;;
      esac
      [ $e = immu ] && case $v in base|sync|wrsync|sync3|wrsync3|p*) ;; *) continue;; esac
      rm -f "$W/run/x.db" "$W/run/x.db-wal" "$W/run/x.db-shm"; cp "$TPL/$e.db" "$W/run/x.db" || exit 2
      T=$W/trace/$e-$v-$rep; rm -rf "$T"; mkdir -p "$T"
      echo "$(date +%T) rep $rep $e $v" | tee -a "$W/log.txt"
      out=$("$W/tpcc" -db "$W/run/x.db" -engine $e -warehouses 4 -reuse -workers 8 -mode queue -fsync full -group 8 -gc 1 \
              -seconds "$SECS" -warmup "$WARM" -trace "$T/t" $a 2>> "$W/log.txt") || { echo "  run failed" | tee -a "$W/log.txt"; [ -n "$out" ] || out=null; }
      printf '{"engine":"%s","variant":"%s","rep":%s,"r":%s}\n' $e $v $rep "$(printf '%s' "$out" | tr -d '\n')" >> "$R"
      python3 spike/group-commit/tail_trace.py "$T/t" "$SECS" > "$T/analysis.txt" 2>&1
    done
  done
done
rm -f "$W/run/x.db" "$W/run/x.db-wal" "$W/run/x.db-shm"
python3 - "$R" <<'PY' | tee "$W/summary.txt"
import json, sys
rows = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
bad = [r for r in rows if not r["r"] or not r["r"].get("ok")]
print("runs: %d, failed or not ok: %d" % (len(rows), len(bad)))
print("%-9s %-9s %-13s %-13s %-13s %-13s %-11s %-9s %s" % ("engine", "variant", "NOPM", "p50 ms", "p99 ms", "p99.9 ms", "max ms", "restarts", "WAL max MiB"))
seen = []
for r in rows:
    k = (r["engine"], r["variant"])
    if k in seen: continue
    seen.append(k)
    v = [x["r"] for x in rows if (x["engine"], x["variant"]) == k and x["r"]]
    f = lambda key, fmt="%.0f": "/".join(fmt % x[key] for x in v)
    print("%-9s %-9s %-13s %-13s %-13s %-13s %-11s %-9s %s" % (k[0], k[1], f("nopm"), f("w_p50", "%.1f"), f("w_p99", "%.1f"), f("w_p999"), f("w_max"), f("restarts", "%d"), f("wal_used_max_mib")))
PY
