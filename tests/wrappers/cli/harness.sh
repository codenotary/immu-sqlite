#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# W7: sqlite3 CLI with .load (a CLI built from the pinned amalgamation without
# SQLITE_OMIT_LOAD_EXTENSION). Every invocation is one fresh connection.
# usage: harness.sh CLI EXT WRAPPERS_DIR WORK_DIR OUT_FILE
set -u
CLI=$1 EXT=$2 W=$3 WORK=$4 OUT=$5
DB=$WORK/w7.db
rm -f "$DB" "$DB-wal" "$DB-shm" "$DB-journal"
"$CLI" -bail "$DB" ".load $EXT" ".read $W/connect.sql" ".read $W/scenario.sql" >/dev/null || exit 1

total=0 failed=0
TAB=$(printf '\t')
grep -v '^#' "$W/checks.tsv" | grep -v '^$' > "$WORK/w7.checks"
while IFS="$TAB" read -r conn expect sql; do
  total=$((total + 1))
  want=${expect#error:}
  if [ "$conn" = ext ]; then
    err=$("$CLI" -bail "$DB" ".load $EXT" ".read $W/connect.sql" "$sql" 2>&1 >/dev/null); rc=$?
  else
    err=$("$CLI" -bail "$DB" "$sql" 2>&1 >/dev/null); rc=$?
  fi
  if [ $rc -eq 0 ]; then
    echo "CHECK FAIL (no error): $sql"; failed=$((failed + 1))
  else
    case $err in
      *"$want"*) echo "check ok: $sql -> $err" ;;
      *) echo "CHECK FAIL (wrong error): $sql -> $err"; failed=$((failed + 1)) ;;
    esac
  fi
done < "$WORK/w7.checks"

{
  echo "wrapper=sqlite3 CLI .load"
  echo "checks=$((total - failed))/$total"
  "$CLI" -bail "$DB" ".load $EXT" ".read $W/connect.sql" ".mode list" ".separator =" ".headers off" ".read $W/report.sql"
} > "$OUT" || exit 1
[ $failed -eq 0 ]
