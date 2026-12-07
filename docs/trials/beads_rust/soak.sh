#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# Overnight soak: W concurrent br writers (rusqlite build, immu.c compiled in)
# on one ledgered workspace for DURATION seconds. Every AUDIT_EVERY seconds:
# immu_audit, immu_check, integrity_check and the contract count. At the end:
# ledger head == enable tx + committed SQLite transactions that changed a
# ledgered table (from the BR_TRIAL_TXLOG commit log).
# usage: soak.sh BR IMMU_SQL EXT ENABLE_TSV WORKDIR DURATION [W] [AUDIT_EVERY]
set -u
BR=$1; ISQL=$2; EXT=$3; ENABLE=$4; W=$5; DURATION=$6; NW=${7:-4}; AUDIT_EVERY=${8:-600}
mkdir -p "$W" && cd "$W" || exit 2
git init -q
export BR_TRIAL_TXLOG="$W/txlog.tsv"; : > "$BR_TRIAL_TXLOG"
LEDGERED='issues|dependencies|labels|comments|events'
DB=.beads/beads.db
"$BR" init >/dev/null 2>&1 || { echo "init failed"; exit 2; }
"$ISQL" "$EXT" "$DB" "SELECT immu_init('beads')" >/dev/null
grep -v '^#' "$ENABLE" | while IFS=$'\t' read -r t mode opts; do
  "$ISQL" "$EXT" "$DB" "SELECT immu_enable('$t', '$mode', '$opts')" >/dev/null
done
BASE=$("$ISQL" "$EXT" "$DB" "SELECT count(*) FROM _immu_tx")
: > "$BR_TRIAL_TXLOG"
END=$(( $(date +%s) + DURATION ))
LOG="$W/soak.log"; : > "$LOG"

writer() {
  local w=$1 n=0 ok=0 busy=0 other=0 ids=() out rc id
  local words=(ledger trial audit replica proof schema index wal export ship)
  while [ "$(date +%s)" -lt "$END" ]; do
    n=$((n + 1))
    if [ ${#ids[@]} -lt 5 ] || [ $((RANDOM % 4)) -eq 0 ]; then
      out=$("$BR" q "w$w issue $n ${words[$((RANDOM % 10))]}" -p $((RANDOM % 5)) 2>&1); rc=$?
      id=$(echo "$out" | grep -oE '^[a-z0-9-]+-[a-z0-9]+$' | tail -1); [ $rc -eq 0 ] && [ -n "$id" ] && ids+=("$id")
    else
      id=${ids[$((RANDOM % ${#ids[@]}))]}; local other_id=${ids[$((RANDOM % ${#ids[@]}))]}
      case $((RANDOM % 10)) in
        0) out=$("$BR" update "$id" --status in_progress 2>&1) ;;
        1) out=$("$BR" close "$id" --reason soak 2>&1) ;;
        2) out=$("$BR" reopen "$id" 2>&1) ;;
        3) out=$("$BR" label add "$id" "${words[$((RANDOM % 10))]}" 2>&1) ;;
        4) out=$("$BR" label remove "$id" "${words[$((RANDOM % 10))]}" 2>&1) ;;
        5) out=$("$BR" comments add "$id" "note $n from w$w" 2>&1) ;;
        6) out=$("$BR" dep add "$id" "$other_id" 2>&1) ;;
        7) out=$("$BR" dep remove "$id" "$other_id" 2>&1) ;;
        8) out=$("$BR" update "$id" --priority $((RANDOM % 5)) --title "w$w retitled $n" 2>&1) ;;
        9) out=$("$BR" list --json 2>&1 >/dev/null) ;;
      esac
      rc=$?
    fi
    if [ $rc -eq 0 ]; then ok=$((ok + 1))
    elif echo "$out" | grep -qiE 'busy|locked|lock timeout|contention'; then busy=$((busy + 1)); echo "$(date +%T) w$w BUSY rc=$rc $(echo "$out" | grep -iE 'busy|locked|lock timeout|contention' | head -1 | cut -c1-200)" >> "$W/errors.log"
    else other=$((other + 1)); echo "$(date +%T) w$w rc=$rc $(echo "$out" | tail -1 | cut -c1-200)" >> "$W/errors.log"; fi
  done
  echo "writer $w: ops=$n ok=$ok busy=$busy other=$other" >> "$LOG"
}

check() {
  local label=$1 head led audit chk ic
  head=$("$ISQL" "$EXT" "$DB" "SELECT count(*) FROM _immu_tx" 2>&1)
  led=$(cut -f3 "$BR_TRIAL_TXLOG" | grep -cE "(^|,)($LEDGERED)(,|$)")
  audit=$("$ISQL" "$EXT" "$DB" "SELECT count(*) FROM immu_audit" 2>&1)
  chk=$("$ISQL" "$EXT" "$DB" "SELECT count(*) FROM immu_check" 2>&1)
  ic=$("$ISQL" "$EXT" "$DB" "PRAGMA integrity_check" 2>&1 | head -1)
  echo "$(date +%T) $label head=$head expected=$((BASE + led)) audit_rows=$audit check_rows=$chk integrity=$ic issues=$("$ISQL" "$EXT" "$DB" "SELECT count(*) FROM issues")" >> "$LOG"
}

for w in $(seq 1 "$NW"); do writer "$w" & done
( while [ "$(date +%s)" -lt "$END" ]; do sleep "$AUDIT_EVERY"; check "periodic(approx)"; done ) &
wait
check final
"$ISQL" "$EXT" "$DB" "SELECT 'audit', * FROM immu_audit LIMIT 20" "SELECT 'check', * FROM immu_check" >> "$LOG" 2>&1
cat "$LOG"
tail -1 "$LOG" >/dev/null
