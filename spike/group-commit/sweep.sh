#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
#
# Plan-change 52, tuning sweep: runs a list of configurations of the TPC-C-style
# driver, REPS repetitions each, interleaved by repetition, and prints one
# summary line per configuration.
#
#   spike/group-commit/sweep.sh LIST DIR
#
# LIST: one configuration per line, "name engine warehouses pagesize args...",
# '#' starts a comment. Templates are loaded on first use into $TPLDIR
# (default build/pc52/sweep-tpl). Every run: 8 workers unless args say
# otherwise, queue mode, fsync full, batches of 8, group commit on for immu
# engines (the shim for engine sqlite).
#   REPS (2)  SECS (60)  WARM (15)
#   SRC (src): the extension's source directory, for an A/B against another version
#   TPCC: a driver binary built before, used instead of building one
set -u
cd "$(dirname "$0")/../.."
LIST=$1; W=$2
REPS=${REPS:-2}; SECS=${SECS:-60}; WARM=${WARM:-15}
TPLDIR=${TPLDIR:-build/pc52/sweep-tpl}
SQ=$(ls -d build/sqlite-amalgamation-* | head -1)
case $(uname -s) in Darwin) LIBS=""; DEFS="-D_DARWIN_C_SOURCE";; *) LIBS="-lm -lpthread -ldl"; DEFS="-D_GNU_SOURCE";; esac
mkdir -p "$W/run" "$TPLDIR" build/pc52/bin
[ -f build/pc52/bin/sqlite3.o ] || cc -O2 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -c "$SQ/sqlite3.c" -o build/pc52/bin/sqlite3.o || exit 2
SRC=${SRC:-src}
if [ -n "${TPCC:-}" ]; then cp "$TPCC" "$W/tpcc" || exit 2; else
cc -std=c11 -O2 -g $DEFS -DSQLITE_CORE -I"$SRC" -I"$SQ" "$SRC/immu.c" "$SRC/immu_verify.c" \
  spike/perf-2026-11-18/system/tpcc_sys.c build/pc52/bin/sqlite3.o -o "$W/tpcc" $LIBS || exit 2; fi
{ date; uname -a; if [ "$(uname -s)" = Linux ]; then nproc; findmnt -no SOURCE,FSTYPE,OPTIONS -T "$W"; else sysctl -n machdep.cpu.brand_string hw.ncpu; fi; git rev-parse --short HEAD; uptime; } > "$W/machine.txt" 2>&1
cp "$LIST" "$W/list.txt"
R=$W/results.jsonl; [ -f "$R" ] || : > "$R"
for rep in $(seq 1 "$REPS"); do
  grep -v '^[[:space:]]*#' "$LIST" | grep -v '^[[:space:]]*$' | while read -r name e wh ps args; do
    grep -q "\"name\":\"$name\",\"rep\":$rep," "$R" && continue        # resume: already done
    tpl=$TPLDIR/$e-$wh-$ps.db
    if [ ! -f "$tpl" ]; then
      echo "$(date +%T) loading $e $wh warehouses page $ps" | tee -a "$W/log.txt"
      "$W/tpcc" -db "$tpl" -engine $e -warehouses $wh -pagesize $ps -loadonly >> "$W/log.txt" 2>&1 || { echo "load failed"; exit 2; }
    fi
    gc="-gc 1"; [ $e = sqlite ] && gc=""
    rm -f "$W/run/x.db" "$W/run/x.db-wal" "$W/run/x.db-shm"; cp "$tpl" "$W/run/x.db" || exit 2
    echo "$(date +%T) rep $rep $name" | tee -a "$W/log.txt"
    out=$("$W/tpcc" -db "$W/run/x.db" -engine $e -warehouses $wh -reuse -workers 8 -mode queue -fsync full -group 8 $gc \
            -seconds "$SECS" -warmup "$WARM" $args 2>> "$W/log.txt") || { echo "  run failed" | tee -a "$W/log.txt"; [ -n "$out" ] || out=null; }
    printf '{"name":"%s","rep":%s,"args":"%s","r":%s}\n' "$name" $rep "$e $wh $ps $args" "$(printf '%s' "$out" | tr -d '\n')" >> "$R"
  done
done
rm -f "$W/run/x.db" "$W/run/x.db-wal" "$W/run/x.db-shm"
python3 - "$R" <<'PY' | tee "$W/summary.txt"
import json, sys
rows = [json.loads(l) for l in open(sys.argv[1]) if l.strip()]
bad = [r for r in rows if not r["r"] or not r["r"].get("ok")]
print("runs: %d, failed or not ok: %d %s" % (len(rows), len(bad), " ".join("%s/%d" % (r["name"], r["rep"]) for r in bad)))
print("%-14s %-15s %-8s %-11s %-13s %-11s %-11s %-9s %-9s %s" % ("name", "NOPM", "mean", "p50 ms", "p99 ms", "p99.9 ms", "max ms", "restarts", "WAL MiB", "settings"))
seen = []
for r in rows:
    if r["name"] in seen: continue
    seen.append(r["name"])
    v = [x["r"] for x in rows if x["name"] == r["name"] and x["r"]]
    if not v: print("%-14s failed" % r["name"]); continue
    f = lambda key, fmt="%.0f": "/".join(fmt % x.get(key, 0) for x in v)
    print("%-14s %-15s %-8.0f %-11s %-13s %-11s %-11s %-9s %-9s %s" % (r["name"], f("nopm"), sum(x["nopm"] for x in v) / len(v), f("w_p50", "%.1f"), f("w_p99", "%.1f"), f("w_p999"), f("w_max"), f("restarts", "%d"), f("wal_used_max_mib"), r["args"]))
PY
