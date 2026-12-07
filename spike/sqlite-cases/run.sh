#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Gate E runner. Usage: run.sh <sqlite3-cli> <output-dir>
# Runs each case file in an in-memory database, keeps the full output, and
# counts ok / DIFF / OBS lines. Exits 1 if any DIFF is not listed in
# known-differences.txt, or if a case file produced no result lines.
set -u
cli=$1; out=$2
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$out"
status=0; tok=0; tdiff=0; tobs=0
"$cli" -version | sed 's/^/SQLite /'
for f in e1_replace e2_foreign_keys e3_alter e4_default; do
  (cd "$here" && "$cli" :memory: < "$f.sql" > "$out/$f.out" 2>&1)
  ok=$(grep -c '^ok  |' "$out/$f.out"); diff=$(grep -c '^DIFF|' "$out/$f.out"); obs=$(grep -c '^OBS |' "$out/$f.out")
  echo "== $f: $ok ok, $diff DIFF, $obs OBS"
  cat "$out/$f.out"
  tok=$((tok + ok)); tdiff=$((tdiff + diff)); tobs=$((tobs + obs))
  if [ $((ok + diff + obs)) -eq 0 ]; then echo "   no result lines: case file broken"; status=1; fi
  grep '^DIFF|' "$out/$f.out" | cut -d'|' -f2 | cut -d' ' -f1 | while read -r label; do
    grep -qx "$label" "$here/known-differences.txt" 2>/dev/null || { echo "   unlisted DIFF: $label"; exit 1; }
  done || status=1
done
echo
echo "gate E: $tok ok, $tdiff DIFF, $tobs OBS"
exit $status
