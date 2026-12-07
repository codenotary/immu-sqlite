#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Phase 4b before/after benchmark: the same subset of workloads on the
# Phase 4 code (commit 108792e, BEFORE_BIN) and the Phase 4b code
# (build/bench_sqlite), interleaved per repetition, plus immudb-embedded.
# Build BEFORE_BIN from `git show 108792e:src/<file>` for the six src files
# and bench/sqlite/bench.c, with the bench_sqlite command line in the
# Makefile. Usage (repo root): bench/p4b.sh OUT REPS BEFORE_BIN
# Medians: python3 -I bench/p4b_compare.py OUT
set -eu
out=$1; reps=$2; before=$3
mkdir -p "$out"
W=insert_single,insert_batch,update_single,prove_latest,verify_latest,prove_absent,enable_existing,audit
E=immu-sqlite-wal,immu-sqlite-idx-wal,immu-sqlite-delete,immu-sqlite-idx-delete
: > "$out/before.jsonl"; : > "$out/after.jsonl"; : > "$out/immudb.jsonl"; : > "$out/load.txt"
i=1
while [ "$i" -le "$reps" ]; do
  echo "== repetition $i of $reps $(date +%T)" >&2
  for ff in 1 0; do
    uptime >> "$out/load.txt"
    "$before" -dir "$out/data-before" -engines "$E" -workloads "$W" -fullfsync $ff >> "$out/before.jsonl" 2>> "$out/stderr.txt"
    uptime >> "$out/load.txt"
    build/bench_sqlite -dir "$out/data-after" -engines "$E" -workloads "$W" -fullfsync $ff >> "$out/after.jsonl" 2>> "$out/stderr.txt"
  done
  uptime >> "$out/load.txt"
  ps -Ao pcpu,comm -r | head -6 >> "$out/load.txt"
  build/bench/immudb-bench -mode embedded -data "$out" -workloads insert_single,insert_batch,update_single,enable_existing >> "$out/immudb.jsonl" 2>> "$out/stderr.txt"
  i=$((i + 1))
done
echo "done $(date +%T)" >&2
