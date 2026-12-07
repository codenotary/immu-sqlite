#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Phase 3 (transport) benchmark: immu-ship catch-up and follow lag against
# immudb's own replication, on 127.0.0.1 ports 3330-3333 with the pinned
# immudb server. Slow (about 10 minutes with the defaults), so it is not part
# of make bench or make bench-smoke. Usage (from the repository root):
#   bench/run-replication.sh [OUT_DIR [REPS [driver flags...]]]
# Defaults: OUT_DIR build/bench-p3, REPS 1. Driver flags (bench/replication):
#   -n 2000 -modes wal,delete -rates 20,40 -follow 30s
#   -workloads ship_catchup,replicate_tx_direct,immudb_replication,ship_follow
# Needs build/bin/immudb (make immudb) and build/bin/immu-ship (make ship);
# builds build/bench/replication-bench. No network once Go modules are cached.
set -eu
out=${1:-build/bench-p3}; reps=${2:-1}
[ $# -gt 0 ] && shift; [ $# -gt 0 ] && shift
for b in build/bin/immudb build/bin/immu-ship; do
  [ -x "$b" ] || { echo "missing $b (make immudb ship)" >&2; exit 1; }
done
# Same cgo flags as the Makefile's SHIP_ENV, so the extension sources' hash
# is part of Go's build cache key.
hash=$(cat src/immu.c src/immu_inspect.c src/immu.h src/immu_verify.c src/immu_verify.h | cksum | cut -d' ' -f1)
mkdir -p build/bench
(cd bench/replication && GOPROXY=off CGO_CFLAGS="-O2 -DIMMU_SRC_HASH=$hash" go build -o ../../build/bench/replication-bench .)
mkdir -p "$out"
res="$out/results.jsonl"
: > "$res"
i=1
while [ "$i" -le "$reps" ]; do
  echo "== repetition $i of $reps" >&2
  build/bench/replication-bench -data "$out/data" "$@" >> "$res"
  i=$((i + 1))
done
python3 -I bench/report.py --reps "$reps" "$res" > "$out/report.md"
echo "results: $res" >&2
echo "report:  $out/report.md" >&2
