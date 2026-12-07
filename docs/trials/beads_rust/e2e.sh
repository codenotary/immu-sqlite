#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# End-to-end: br (rusqlite build, immu.c compiled in) on a fresh workspace.
# usage: e2e.sh BR IMMU_SQL EXT ENABLE_TSV WORKDIR
# For every br command: exit code, ledger head before/after, and the number
# of committed SQLite transactions that changed a ledgered table (from the
# BR_TRIAL_TXLOG commit log). The contract holds when the two numbers match.
set -u
BR=$1; ISQL=$2; EXT=$3; ENABLE=$4; W=$5
mkdir -p "$W" && cd "$W" || exit 2
git init -q
export BR_TRIAL_TXLOG="$W/txlog.tsv"
: > "$BR_TRIAL_TXLOG"
LEDGERED='issues|dependencies|labels|comments|events'
DB=.beads/beads.db
head_of() { local h; h=$("$ISQL" "$EXT" "$DB" "SELECT hex(substr(immu_head(),1,8))" 2>/dev/null); [ -n "$h" ] && echo $((16#$h)) || echo 0; }
fails=0; n=0
run() {
  local before after lines ledg out rc
  before=$(head_of); lines=$(wc -l < "$BR_TRIAL_TXLOG")
  out=$("$BR" "$@" 2>&1); rc=$?; LAST_OUT=$out
  after=$(head_of)
  ledg=$(tail -n +$((lines + 1)) "$BR_TRIAL_TXLOG" | cut -f3 | grep -cE "(^|,)($LEDGERED)(,|$)")
  n=$((n + 1))
  local verdict=ok; [ $((after - before)) -eq "$ledg" ] || { verdict=MISMATCH; fails=$((fails + 1)); }
  printf '%-8s rc=%-2s head %3s -> %-3s ledgered-commits=%-2s br %s\n' "$verdict" "$rc" "$before" "$after" "$ledg" "$*"
  [ "$rc" -eq 0 ] || echo "         output: $(echo "$out" | tail -2 | tr '\n' ' ')"
}
first() { echo "$1" | grep -oE '[a-z0-9]+-[a-z0-9]+' | head -1; }

"$BR" init >/dev/null 2>&1 || { echo "br init failed"; exit 2; }
"$BR" create "Pre-existing issue (backfilled at enable)" -p 2 >/dev/null 2>&1
echo "== enable (immu-sql, loadable extension, on the br-created file)"
"$ISQL" "$EXT" "$DB" "SELECT 'immu_init', immu_init('beads')"
grep -v '^#' "$ENABLE" | while IFS=$'\t' read -r t mode opts; do
  "$ISQL" "$EXT" "$DB" "SELECT 'enable $t', immu_enable('$t', '$mode', '$opts')"
done
: > "$BR_TRIAL_TXLOG"

echo "== br workflow"
run q "Ledger the tracker" -p 1; A=$(first "$LAST_OUT")
run create "Blocked follow-up" -p 2 -t feature -d "needs the ledger first"; B=$(first "$LAST_OUT")
run create "Epic parent" -t epic -p 1; E=$(first "$LAST_OUT")
echo "         ids: A=$A B=$B E=$E"
run create "Child of epic" --parent "$E"
run dep add "$B" "$A"
run label add "$A" ledger
run label add "$A" trial
run comments add "$A" "Starting on this."
run update "$A" --status in_progress --assignee trial
run update "$B" --priority 0 --title "Blocked follow-up (renamed)"
run label remove "$A" trial
run defer "$B" --until 2026-12-01
run undefer "$B"
run close "$A" --reason "done"
run reopen "$A"
run close "$A" --reason "done again"
run dep remove "$B" "$A"
run delete "$B" --reason "no longer needed" --force
run sync --flush-only
run list
run ready
run show "$A"
run blocked
run stats
run search ledger
run doctor

echo "== checks"
"$ISQL" "$EXT" "$DB" "SELECT 'immu_audit rows', count(*) FROM immu_audit" "SELECT 'audit', * FROM immu_audit" \
  "SELECT 'immu_check rows', count(*) FROM immu_check" "SELECT 'check', * FROM immu_check" \
  "PRAGMA integrity_check" "SELECT 'head', $(head_of), 'tx rows', count(*) FROM _immu_tx"
echo "commands: $n, contract mismatches: $fails"
echo "commit log (pid, command, tables) is in $BR_TRIAL_TXLOG"
exit $((fails > 0))
