#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Run the benchmark: SQLite and immu-sqlite (C driver, fullfsync on and off)
# and immudb (embedded and server), REPS times each, then a Markdown report
# with the median of the repetitions. Usage (from the repository root):
#   bench/run.sh OUT_DIR REPS [driver flags passed to both drivers...]
# Both drivers take the same flags, including -workloads and -proofs (the
# proof workloads state, prove_row, verify_row run after the data workloads;
# the SQLite driver skips them for plain SQLite, the immudb server reports
# verify_row as prove_verify_row), -legacy-rows and -alters (Phase 2:
# alter_add_column, enable_existing and audit run last; plain SQLite has
# alter_add_column only, immudb skips audit). Phase 4: the SQLite driver also
# runs immu-sqlite-idx-wal/-delete (current-value index on) and the workloads
# prove_latest, verify_latest, prove_absent; immudb has no counterpart and skips
# them. The SQLite driver prints each engine's file size after a final
# wal_checkpoint(TRUNCATE) on stderr.
set -eu
out=$1; reps=$2; shift 2
mkdir -p "$out"
res="$out/results.jsonl"
: > "$res"
i=1
while [ "$i" -le "$reps" ]; do
  echo "== repetition $i of $reps" >&2
  build/bench_sqlite -dir "$out/sqlite-data" -fullfsync 1 "$@" >> "$res"
  build/bench_sqlite -dir "$out/sqlite-data" -fullfsync 0 "$@" >> "$res"
  build/bench/immudb-bench -mode embedded -data "$out" "$@" >> "$res"
  build/bench/immudb-bench -mode server -data "$out" "$@" >> "$res"
  i=$((i + 1))
done
python3 -I bench/report.py --reps "$reps" "$res" > "$out/report.md"
echo "results: $res" >&2
echo "report:  $out/report.md" >&2
