#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Phase 5 measurements: static vs loadable, amalgamation vs src/, registration
# cost, SQL vs C verify, first publication after a schema change. Usage (from
# the repository root, after make amalgamation loadable sqlite):
#   bench/p5/run.sh OUT_DIR [REPS]
# Builds three drivers from bench/p5/p5bench.c against one pinned SQLite object
# compiled with extension loading on, runs them interleaved (the order rotates
# per repetition), and writes OUT_DIR/results.jsonl and OUT_DIR/report.md
# (medians over repetitions, bench/p5/report.py).
set -eu
out=$1; reps=${2:-5}
SQLITE_DIR=${SQLITE_DIR:-build/sqlite-amalgamation-3540100}
DIST=${DIST:-build/dist}
CC=${CC:-cc}
case "$(uname -s)" in Darwin) dylib=$DIST/immu.dylib; libs="" ;; *) dylib=$DIST/immu.so; libs="-ldl -lm -lpthread" ;; esac
CFLAGS="-std=c99 -O2 -g -Wall -Wextra -Werror"
mkdir -p "$out/bin" "$out/data"
res="$out/results.jsonl"
: > "$res"

# The pinned SQLite as build/sqlite3.o is built (-O2, THREADSAFE=0), but with
# extension loading left on, so that all three drivers share one SQLite.
$CC -O2 -DSQLITE_THREADSAFE=0 -c "$SQLITE_DIR/sqlite3.c" -o "$out/bin/sqlite3-p5.o"
$CC $CFLAGS -DSQLITE_CORE -Isrc -I"$SQLITE_DIR" src/immu.c src/immu_verify.c bench/p5/p5bench.c \
  "$out/bin/sqlite3-p5.o" $libs -o "$out/bin/p5-src"
$CC $CFLAGS -DSQLITE_CORE -I"$DIST" -I"$SQLITE_DIR" "$DIST/immu.c" bench/p5/p5bench.c \
  "$out/bin/sqlite3-p5.o" $libs -o "$out/bin/p5-amalg"
$CC $CFLAGS -DP5_LOADABLE -I"$DIST" -I"$SQLITE_DIR" "$DIST/immu_verify.c" bench/p5/p5bench.c \
  "$out/bin/sqlite3-p5.o" $libs -o "$out/bin/p5-load"
ls -l "$out/bin" "$dylib" >&2

run() { v=$1; shift; "$out/bin/$v" -variant "$v" "$@" >> "$res"; }

order="p5-src p5-amalg p5-load"
i=1
while [ "$i" -le "$reps" ]; do
  echo "== workloads, repetition $i of $reps: $order" >&2
  for v in $order; do run "$v" -mode workloads -dir "$out/data" -dylib "$dylib"; done
  set -- $order; order="$2 $3 $1"
  i=$((i + 1))
done

db="$out/data/p5-src.db"   # 11,000 rows, as the main bench after update_single
i=1
while [ "$i" -le 3 ]; do
  echo "== register, schema, verify: repetition $i of 3" >&2
  for v in p5-src p5-amalg p5-load; do run "$v" -mode register -db "$db" -dylib "$dylib" -iters 300; done
  run p5-src -mode schema -db "$db" -iters 300
  run p5-src -mode verify -db "$db" -proofs 2000 -rounds 3
  i=$((i + 1))
done
python3 -I bench/p5/report.py "$res" > "$out/report.md"
echo "results: $res" >&2
echo "report:  $out/report.md" >&2
