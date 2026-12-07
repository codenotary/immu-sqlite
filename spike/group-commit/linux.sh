#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
#
# Plan-change 52 on Linux: the crash test, the step 4 benchmark and the
# write-tail comparison in one run, for a machine or container without git
# and without the templates.
#
#   OLDSRC=/path/to/src-of-21eb376 spike/group-commit/linux.sh [DIR]   (default build/pc52/linux)
#
# Needs bash, cc, make, python3, and the SQLite amalgamation under build/.
# 1. make group-commit (crash test, short form)
# 2. loads the two templates (4 warehouses)
# 3. bench4.sh part 1 (A B C D, REPS repetitions, default 2)
# 4. tail.sh (base sync sync3 bound512 wrsync3)
set -u
cd "$(dirname "$0")/../.."
W=${1:-build/pc52/linux}; mkdir -p "$W/tpl"
SQ=$(ls -d build/sqlite-amalgamation-* | head -1)
case $(uname -s) in Darwin) LIBS=""; DEFS="-D_DARWIN_C_SOURCE";; *) LIBS="-lm -lpthread -ldl"; DEFS="-D_GNU_SOURCE";; esac
echo "== crash test"; mkdir -p build/pc52/lt; make BUILD=build/pc52/lt group-commit > "$W/crash.out" 2>&1; echo "make group-commit: exit $?" | tee -a "$W/crash.out"; tail -2 "$W/crash.out"
mkdir -p build/pc52/bin
[ -f build/pc52/bin/sqlite3.o ] || cc -O2 -DSQLITE_THREADSAFE=0 -DSQLITE_OMIT_LOAD_EXTENSION -c "$SQ/sqlite3.c" -o build/pc52/bin/sqlite3.o || exit 2
cc -std=c11 -O2 -g $DEFS -DSQLITE_CORE -Isrc -I"$SQ" src/immu.c src/immu_verify.c spike/perf-2026-11-18/system/tpcc_sys.c build/pc52/bin/sqlite3.o -o "$W/tpcc_load" $LIBS || exit 2
for e in immu immu-idx; do
  [ -f "$W/tpl/$e.db" ] && continue
  echo "== loading $e"; "$W/tpcc_load" -db "$W/tpl/$e.db" -engine $e -warehouses 4 -loadonly || exit 2
done
echo "== benchmark"; TPL=$W/tpl REPS=${REPS:-2} REPS2=0 spike/group-commit/bench4.sh "$W/bench4" > "$W/bench4.out" 2>&1; echo "bench4: exit $?"
echo "== write tail"; TPL=$W/tpl REPS=${REPS:-2} VARIANTS="base sync sync3 bound512 wrsync3" spike/group-commit/tail.sh "$W/tail" > "$W/tail.out" 2>&1; echo "tail: exit $?"
echo "== done"
