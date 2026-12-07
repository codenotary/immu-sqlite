#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
#
# supervisor.sh: runs one Phase 6 soak (docs/phase6-soak.md, sections 3 and 10).
#
#   bench/soak/supervisor.sh RUN_DIR PROFILE HOURS [-replica PORT] [-twin]
#       [-crash-mean-min N] [-ship-crash-mean-min N] [-checkpoint-min N]
#       [-duration-min N] [-seed N]
#
# RUN_DIR is relative to the repository root, or absolute. It must not hold a
# previous run. HOURS may be 0 when -duration-min is given. Integer minutes only.
#
# Starts soakd (and the -plain twin with -twin), the external verifier and, with
# -replica PORT, immudb on 127.0.0.1:PORT and immu-ship following soakd's file.
# Faults come from one seeded schedule, RUN_DIR/schedule.txt, drawn by awk with
# exponential gaps:
#   - kill -9 soakd (mean -crash-mean-min, default 20), restart with -resume;
#   - with -replica: kill -9 immu-ship (mean -ship-crash-mean-min, default 120);
#     restart immudb every 12 h (SIGTERM); stop immudb for 1 h once a day.
# The file rollback of section 3 is not done here.
# Checkpoints: oracle -checkpoint N every -checkpoint-min (default 60), run in
# the background (one at a time; a late one is skipped and logged).
# host.jsonl gets one line per 60 s. The run stops with exit 3 when free disk
# space falls below 20%.
#
# Files in RUN_DIR: soakd.log soakd-plain.log verifier.log immu-ship.log
# immudb.log oracle.log supervisor.log events.jsonl host.jsonl pids
# schedule.txt, plus the databases and oracle files the children write.
#
# events.jsonl: {"t":UNIX_NS,"event":KIND,"target":TARGET,"detail":{...}}
#   KIND: kill (injected), crash_skipped, start, restart, restart_failed,
#         exit (unplanned, or after the duration), stop (teardown), halt,
#         outage_start, outage_end, checkpoint, checkpoint_skipped, note.
#   TARGET: soakd, soakd-plain, verifier, immu-ship, immudb, oracle, supervisor.
#
# Environment overrides (paths are relative to the repository root):
#   SOAKD ORACLE VERIFIER IMMUDB SHIP IMMUADMIN
#   SOAKD_FLAGS (extra soakd flags for soakd and the twin; default
#   "-autockpt 0 -checkpointer 1000", plan-changes 44 step 2)
#   SHIP_SERVER_KEY IMMUDB_SIGNING_KEY IMMUDB_PASSWORD
#   Defaults: build/soak/soakd, build/soak/oracle, build/soak/verifier,
#   build/bin/immudb, build/bin/immu-ship, build/bin/immuadmin,
#   spike/vectors/test-signing-key.pub.pem, spike/vectors/test-signing-key.pem,
#   and password "immudb" (the pinned server's bootstrap password, loopback only).
#
# Replica database: a -replica run creates database "soak" with replica=true on
# the replica server through "$ORACLE -create-replica" (immudb's Go client, as
# tests/ship-conformance/e2e_test.go does) right after immudb listens; the run
# stops with exit 1 if that fails.
#
# Exit codes: 0 finished, or SIGTERM/SIGINT; 1 usage or a missing required binary;
# 2 soakd or the -plain twin exited with code 2 (immu error or corruption);
# 3 stopped for low disk space (no final checkpoint, so the disk is not used further).
#
# Known gaps: no log rotation; the twin is never crashed; outages are placed per
# day, so a short run gets one only by chance.
#
# Shell note: every function uses its own variable prefix (_ev_, _wp_, ...)
# because POSIX sh has no local variables and helpers call each other.

PROG=supervisor.sh
ROOT=$(cd "$(dirname "$0")/../.." && pwd) || exit 1
cd "$ROOT" || exit 1
set -u

usage() {
  echo "usage: $PROG RUN_DIR PROFILE HOURS [-replica PORT] [-twin] [-crash-mean-min N]" >&2
  echo "       [-ship-crash-mean-min N] [-checkpoint-min N] [-duration-min N] [-seed N]" >&2
  exit 1
}

die() {
  echo "$PROG: $*" >&2
  exit 1
}

is_int() {
  case "$1" in
    '' | *[!0-9]*) return 1 ;;
  esac
  return 0
}

[ $# -ge 3 ] || usage
RUN_ARG=$1
PROFILE=$2
HOURS=$3
shift 3

REPLICA=""
TWIN=0
CRASH_MIN=20
SHIP_MIN=120
CKPT_MIN=60
DUR_MIN=""
SEED=1
while [ $# -gt 0 ]; do
  case "$1" in
    -replica) [ $# -ge 2 ] || usage; REPLICA=$2; shift 2 ;;
    -twin) TWIN=1; shift ;;
    -crash-mean-min) [ $# -ge 2 ] || usage; CRASH_MIN=$2; shift 2 ;;
    -ship-crash-mean-min) [ $# -ge 2 ] || usage; SHIP_MIN=$2; shift 2 ;;
    -checkpoint-min) [ $# -ge 2 ] || usage; CKPT_MIN=$2; shift 2 ;;
    -duration-min) [ $# -ge 2 ] || usage; DUR_MIN=$2; shift 2 ;;
    -seed) [ $# -ge 2 ] || usage; SEED=$2; shift 2 ;;
    *) echo "$PROG: unknown argument: $1" >&2; usage ;;
  esac
done

case "$PROFILE" in
  oltp | mixed-16 | bulk | schema) ;;
  *) die "unknown profile: $PROFILE (oltp, mixed-16, bulk, schema)" ;;
esac
is_int "$HOURS" || die "HOURS must be a whole number"
is_int "$CRASH_MIN" && [ "$CRASH_MIN" -ge 1 ] || die "-crash-mean-min must be >= 1"
is_int "$SHIP_MIN" && [ "$SHIP_MIN" -ge 1 ] || die "-ship-crash-mean-min must be >= 1"
is_int "$CKPT_MIN" && [ "$CKPT_MIN" -ge 1 ] || die "-checkpoint-min must be >= 1"
is_int "$SEED" || die "-seed must be a whole number"
if [ -n "$DUR_MIN" ]; then
  is_int "$DUR_MIN" && [ "$DUR_MIN" -ge 1 ] || die "-duration-min must be >= 1"
  DURATION=$((DUR_MIN * 60))
else
  [ "$HOURS" -ge 1 ] || die "HOURS must be >= 1 unless -duration-min is given"
  DURATION=$((HOURS * 3600))
fi
if [ -n "$REPLICA" ]; then
  is_int "$REPLICA" && [ "$REPLICA" -ge 1 ] && [ "$REPLICA" -le 65535 ] || die "-replica needs a port"
fi

SOAKD=${SOAKD:-build/soak/soakd}
# Operating note for the soak (plan-changes 44 step 2, accepted by the owner
# on 2026-11-16): writers do not checkpoint, a separate connection runs
# passive checkpoints every second. Applied to soakd and the twin alike.
# Set SOAKD_FLAGS="" to run with SQLite's default auto-checkpoint instead.
SOAKD_FLAGS=${SOAKD_FLAGS--autockpt 0 -checkpointer 1000}
ORACLE=${ORACLE:-build/soak/oracle}
VERIFIER=${VERIFIER:-build/soak/verifier}
IMMUDB=${IMMUDB:-build/bin/immudb}
SHIP=${SHIP:-build/bin/immu-ship}
IMMUADMIN=${IMMUADMIN:-build/bin/immuadmin}
SHIP_SERVER_KEY=${SHIP_SERVER_KEY:-spike/vectors/test-signing-key.pub.pem}
IMMUDB_SIGNING_KEY=${IMMUDB_SIGNING_KEY:-spike/vectors/test-signing-key.pem}
IMMUDB_PASSWORD=${IMMUDB_PASSWORD:-immudb}

case $RUN_ARG in
  /*) RUN=$RUN_ARG ;;
  *) RUN=$ROOT/$RUN_ARG ;;
esac
if [ -e "$RUN/events.jsonl" ] || [ -e "$RUN/immu.db" ] || [ -e "$RUN/plain.db" ]; then
  die "$RUN already holds a run; choose a new directory"
fi
mkdir -p "$RUN" || die "cannot create $RUN"

[ -x "$SOAKD" ] || die "soakd not found or not executable: $SOAKD (make soak-build, or set SOAKD)"
if [ -n "$REPLICA" ]; then
  [ -x "$IMMUDB" ] || die "immudb not found: $IMMUDB (make immudb, or set IMMUDB)"
  [ -x "$SHIP" ] || die "immu-ship not found: $SHIP (make ship, or set SHIP)"
  [ -r "$SHIP_SERVER_KEY" ] || die "server key not readable: $SHIP_SERVER_KEY"
  [ -r "$IMMUDB_SIGNING_KEY" ] || die "signing key not readable: $IMMUDB_SIGNING_KEY"
  printf '%s\n' "$IMMUDB_PASSWORD" >"$RUN/immudb.pw" || die "cannot write password file"
  chmod 600 "$RUN/immudb.pw"
fi

# ---------------------------------------------------------------- helpers

now_ns() {
  python3 -I -c 'import time; print(time.time_ns())'
}

log() {
  printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >>"$RUN/supervisor.log"
  printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >&2
}

# ev KIND TARGET DETAIL_JSON
ev() {
  _ev_d=${3:-}
  [ -n "$_ev_d" ] || _ev_d='{}'
  printf '{"t":%s,"event":"%s","target":"%s","detail":%s}\n' "$(now_ns)" "$1" "$2" "$_ev_d" \
    >>"$RUN/events.jsonl"
  log "event $1 $2 $_ev_d"
}

# Per-child state variables: PID_n, WANT_n, RETRY_n, SPAWNED_n, SPAWNS_n, NOTED_n
# with n one of soakd twin verifier ship immudb.
getv() {
  eval "printf '%s' \"\${$1-}\""
}
setv() {
  eval "$1=\$2"
}

label_of() {
  case $1 in
    soakd) echo soakd ;;
    twin) echo soakd-plain ;;
    verifier) echo verifier ;;
    ship) echo immu-ship ;;
    immudb) echo immudb ;;
  esac
}

logf_of() {
  case $1 in
    soakd) echo soakd.log ;;
    twin) echo soakd-plain.log ;;
    verifier) echo verifier.log ;;
    ship) echo immu-ship.log ;;
    immudb) echo immudb.log ;;
  esac
}

# alive PID: running and not a zombie (a zombie counts as dead until reaped)
alive() {
  [ -n "${1:-}" ] && [ "$1" != 0 ] || return 1
  kill -0 "$1" 2>/dev/null || return 1
  _al_st=$(ps -o stat= -p "$1" 2>/dev/null | tr -d ' ')
  case "$_al_st" in
    '' | Z*) return 1 ;;
  esac
  return 0
}

write_pids() {
  {
    echo "supervisor $$"
    if [ -n "${CAFF_PID:-}" ]; then echo "caffeinate $CAFF_PID"; fi
    for _wp_n in soakd twin verifier ship immudb; do
      _wp_p=$(getv PID_$_wp_n)
      if alive "$_wp_p"; then echo "$(label_of "$_wp_n") $_wp_p"; fi
    done
  } >"$RUN/pids.tmp" && mv "$RUN/pids.tmp" "$RUN/pids"
}

last_line() {
  tail -n 1 "$RUN/$(logf_of "$1")" 2>/dev/null | tr -d '"\\' | cut -c1-200
}

fsize() {
  stat -f %z "$1" 2>/dev/null || stat -c %s "$1" 2>/dev/null
}

# disk_low: true when free space is below 20%
disk_low() {
  set -- $(df -Pk "$RUN" | awk 'NR == 2 {print $4, $2}')
  [ -n "${1:-}" ] && [ -n "${2:-}" ] || return 1
  awk -v f="$1" -v t="$2" 'BEGIN { exit !(t > 0 && f * 100 / t < 20) }'
}

host_sample() {
  _hs_t=$(now_ns)
  _hs_procs=""
  _hs_sep=""
  for _hs_n in soakd twin verifier ship immudb; do
    _hs_p=$(getv PID_$_hs_n)
    alive "$_hs_p" || continue
    _hs_rss=$(ps -o rss= -p "$_hs_p" | tr -d ' ')
    _hs_fds=$(lsof -p "$_hs_p" 2>/dev/null | awk 'NR > 1 { c++ } END { print c + 0 }')
    _hs_procs="$_hs_procs$_hs_sep{\"name\":\"$(label_of "$_hs_n")\",\"pid\":$_hs_p,\"rss_kb\":${_hs_rss:-0},\"fds\":$_hs_fds}"
    _hs_sep=","
  done
  _hs_files=""
  _hs_sep=""
  for _hs_f in immu.db immu.db-wal plain.db plain.db-wal; do
    [ -e "$RUN/$_hs_f" ] || continue
    _hs_sz=$(fsize "$RUN/$_hs_f")
    _hs_files="$_hs_files$_hs_sep\"$_hs_f\":${_hs_sz:-0}"
    _hs_sep=","
  done
  set -- $(df -Pk "$RUN" | awk 'NR == 2 {print $4, $2}')
  _hs_free=${1:-0}
  _hs_total=${2:-0}
  _hs_pct=$(awk -v f="$_hs_free" -v t="$_hs_total" 'BEGIN { if (t > 0) printf "%.2f", f * 100 / t; else print 0 }')
  printf '{"t":%s,"disk_free_kb":%s,"disk_total_kb":%s,"disk_free_pct":%s,"procs":[%s],"files":{%s}}\n' \
    "$_hs_t" "$_hs_free" "$_hs_total" "$_hs_pct" "$_hs_procs" "$_hs_files" >>"$RUN/host.jsonl"
}

# launch NAME CMD ARGS...: start a child in the background and record it.
# LNOTE, when set, is recorded in the start event and then cleared.
LNOTE=""
launch() {
  _la_n=$1
  shift
  _la_lbl=$(label_of "$_la_n")
  if [ ! -x "$1" ]; then
    if [ "$(getv NOTED_$_la_n)" != 1 ]; then
      ev note "$_la_lbl" "{\"reason\":\"binary not found or not executable: $1\"}"
      setv NOTED_$_la_n 1
    fi
    return 1
  fi
  _la_k=$(getv SPAWNS_$_la_n)
  setv SPAWNS_$_la_n $((_la_k + 1))
  if [ "$_la_k" = 0 ]; then _la_kind=start; else _la_kind=restart; fi
  "$@" >>"$RUN/$(logf_of "$_la_n")" 2>&1 &
  _la_p=$!
  setv PID_$_la_n "$_la_p"
  setv SPAWNED_$_la_n "$(date +%s)"
  ev "$_la_kind" "$_la_lbl" "{\"pid\":$_la_p,\"note\":\"$LNOTE\"}"
  LNOTE=""
  write_pids
  return 0
}

spawn_soakd() {
  # shellcheck disable=SC2086 # SOAKD_FLAGS is a word list
  set -- "$SOAKD" -dir "$RUN" -profile "$PROFILE" -duration $((RUN_END - $(date +%s) + 120)) -seed "$SEED" $SOAKD_FLAGS
  if [ -e "$RUN/immu.db" ]; then
    set -- "$@" -resume
    LNOTE=resume
  fi
  launch soakd "$@"
}

spawn_twin() {
  # shellcheck disable=SC2086 # SOAKD_FLAGS is a word list
  set -- "$SOAKD" -dir "$RUN" -profile "$PROFILE" -duration $((RUN_END - $(date +%s) + 120)) -seed "$SEED" -plain $SOAKD_FLAGS
  if [ -e "$RUN/plain.db" ]; then
    set -- "$@" -resume
    LNOTE=resume
  fi
  launch twin "$@"
}

spawn_verifier() {
  [ -e "$RUN/immu.db" ] || return 1
  launch verifier "$VERIFIER" -dir "$RUN" -interval 10 -duration $((RUN_END - $(date +%s) + 120)) -seed "$SEED"
}

spawn_ship() {
  [ -e "$RUN/immu.db" ] || return 1
  launch ship "$SHIP" --db "$RUN/immu.db" --to "immudb://immudb@127.0.0.1:$REPLICA/soak" \
    --password-file "$RUN/immudb.pw" --server-key "$SHIP_SERVER_KEY" --record-every 10s
}

spawn_immudb() {
  mkdir -p "$RUN/immudb"
  launch immudb "$IMMUDB" --dir "$RUN/immudb" --address 127.0.0.1 --port "$REPLICA" \
    --pgsql-server=false --web-server=false --metrics-server=false --signingKey "$IMMUDB_SIGNING_KEY"
}

# stop_child NAME TIMEOUT_S EVENT REASON: SIGTERM, SIGKILL after the timeout
stop_child() {
  _sc_n=$1
  _sc_lim=$2
  _sc_kind=$3
  _sc_why=$4
  _sc_lbl=$(label_of "$_sc_n")
  _sc_p=$(getv PID_$_sc_n)
  if alive "$_sc_p"; then
    kill -TERM "$_sc_p" 2>/dev/null
    _sc_i=0
    while alive "$_sc_p" && [ "$_sc_i" -lt "$_sc_lim" ]; do
      sleep 1
      _sc_i=$((_sc_i + 1))
    done
    _sc_sig=TERM
    if alive "$_sc_p"; then
      kill -9 "$_sc_p" 2>/dev/null
      _sc_sig=KILL
    fi
    wait "$_sc_p" 2>/dev/null
    _sc_rc=$?
    ev "$_sc_kind" "$_sc_lbl" "{\"signal\":\"$_sc_sig\",\"exit\":$_sc_rc,\"reason\":\"$_sc_why\"}"
  fi
  setv PID_$_sc_n 0
  write_pids
}

# tick_child NAME: detect exits, apply the restart policy, spawn when wanted
tick_child() {
  _tc_n=$1
  _tc_lbl=$(label_of "$_tc_n")
  _tc_p=$(getv PID_$_tc_n)
  if [ "$_tc_p" != 0 ]; then
    alive "$_tc_p" && return 0
    wait "$_tc_p" 2>/dev/null
    _tc_rc=$?
    setv PID_$_tc_n 0
    write_pids
    _tc_now=$(date +%s)
    _tc_since=$((_tc_now - $(getv SPAWNED_$_tc_n)))
    if [ "$_tc_since" -lt 5 ]; then
      ev restart_failed "$_tc_lbl" "{\"exit\":$_tc_rc,\"after_s\":$_tc_since,\"last_log_line\":\"$(last_line "$_tc_n")\"}"
      setv RETRY_$_tc_n $((_tc_now + 30))
      return 0
    fi
    if [ "$_tc_now" -ge $((RUN_END - 10)) ]; then
      ev exit "$_tc_lbl" "{\"exit\":$_tc_rc,\"after_duration\":true}"
      setv WANT_$_tc_n 0
      return 0
    fi
    ev exit "$_tc_lbl" "{\"exit\":$_tc_rc,\"unplanned\":true}"
    if [ "$_tc_rc" = 2 ] && { [ "$_tc_n" = soakd ] || [ "$_tc_n" = twin ]; }; then
      HALT="$_tc_lbl exited with code 2 (see $(logf_of "$_tc_n"))"
      return 0
    fi
    setv RETRY_$_tc_n $((_tc_now + 2))
  fi
  if [ "$(getv WANT_$_tc_n)" = 1 ] && [ "$(date +%s)" -ge "$(getv RETRY_$_tc_n)" ]; then
    if ! spawn_${_tc_n}; then
      setv RETRY_$_tc_n $(($(date +%s) + 60))
    fi
  fi
}

# crash_child NAME: scheduled kill -9; the restart follows 2 s later
crash_child() {
  _cc_n=$1
  _cc_lbl=$(label_of "$_cc_n")
  _cc_p=$(getv PID_$_cc_n)
  if alive "$_cc_p"; then
    kill -9 "$_cc_p" 2>/dev/null
    wait "$_cc_p" 2>/dev/null
    setv PID_$_cc_n 0
    write_pids
    ev kill "$_cc_lbl" "{\"signal\":\"KILL\",\"pid\":$_cc_p,\"reason\":\"schedule\"}"
    setv RETRY_$_cc_n $(($(date +%s) + 2))
  else
    ev crash_skipped "$_cc_lbl" "{\"reason\":\"not running\"}"
  fi
}

# run_checkpoint MODE(async|sync): oracle -checkpoint N, numbered from 1
run_checkpoint() {
  _rc_mode=$1
  CKPT_N=$((CKPT_N + 1))
  _rc_k=$CKPT_N
  if alive "$CKPT_PID"; then
    ev checkpoint_skipped oracle "{\"n\":$_rc_k,\"reason\":\"previous checkpoint still running\"}"
    return 0
  fi
  if [ "$CKPT_PID" != 0 ]; then
    wait "$CKPT_PID" 2>/dev/null
    CKPT_PID=0
  fi
  if [ ! -x "$ORACLE" ]; then
    ev checkpoint_skipped oracle "{\"n\":$_rc_k,\"reason\":\"oracle binary not found or not executable: $ORACLE\"}"
    return 0
  fi
  set -- "$ORACLE" -dir "$RUN" -checkpoint "$_rc_k"
  if [ -n "$REPLICA" ]; then
    set -- "$@" -replica "immudb://immudb@127.0.0.1:$REPLICA/soak" -password-file "$RUN/immudb.pw"
  fi
  if [ "$_rc_mode" = sync ]; then
    "$@" >>"$RUN/oracle.log" 2>&1
    _rc_rc=$?
    [ "$_rc_rc" -eq 0 ] && rm -f "$RUN/checkpoints/$_rc_k.db" "$RUN/checkpoints/$_rc_k.db-wal" "$RUN/checkpoints/$_rc_k.db-shm"
    ev checkpoint oracle "{\"n\":$_rc_k,\"exit\":$_rc_rc,\"mode\":\"final\"}"
  else
    (
      "$@" >>"$RUN/oracle.log" 2>&1
      _rc_sub=$?
      # A clean checkpoint's database copy is not needed; keep it only as
      # evidence of a violation, so multi-day runs do not fill the disk.
      [ "$_rc_sub" -eq 0 ] && rm -f "$RUN/checkpoints/$_rc_k.db" "$RUN/checkpoints/$_rc_k.db-wal" "$RUN/checkpoints/$_rc_k.db-shm"
      ev checkpoint oracle "{\"n\":$_rc_k,\"exit\":$_rc_sub,\"mode\":\"scheduled\"}"
    ) &
    CKPT_PID=$!
  fi
}

# ---------------------------------------------------------------- schedule

make_schedule() {
  if [ -n "$REPLICA" ]; then _ms_rep=1; else _ms_rep=0; fi
  awk -v seed="$SEED" -v dur="$DURATION" -v cmean="$CRASH_MIN" -v smean="$SHIP_MIN" \
    -v ck="$CKPT_MIN" -v rep="$_ms_rep" '
    function expo(mean) { return -log(1 - rand()) * mean }
    BEGIN {
      srand(seed)
      t = 0
      while ((t += expo(cmean * 60)) < dur) printf "%d crash_soakd\n", t
      if (rep) {
        t = 0
        while ((t += expo(smean * 60)) < dur) printf "%d crash_ship\n", t
      }
      for (t = ck * 60; t < dur; t += ck * 60) printf "%d checkpoint\n", t
      if (rep) {
        for (t = 43200; t < dur; t += 43200) printf "%d immudb_restart\n", t
        days = int((dur + 86399) / 86400)
        for (d = 0; d < days; d++) {
          s = d * 86400 + int(rand() * (86400 - 3600))
          if (s < dur) {
            printf "%d outage_start\n", s
            printf "%d outage_end\n", s + 3600
          }
        }
      }
    }' | sort -n -s -k1,1 >"$RUN/schedule.txt"
  SCHED_N=$(wc -l <"$RUN/schedule.txt" | tr -d ' ')
  SCHED_I=1
}

run_schedule() {
  _rs_el=$((NOW - START))
  while [ "$SCHED_I" -le "$SCHED_N" ]; do
    _rs_line=$(sed -n "${SCHED_I}p" "$RUN/schedule.txt")
    _rs_off=${_rs_line%% *}
    _rs_kind=${_rs_line#* }
    [ "$_rs_off" -le "$_rs_el" ] || return 0
    SCHED_I=$((SCHED_I + 1))
    case $_rs_kind in
      crash_soakd) crash_child soakd ;;
      crash_ship) crash_child ship ;;
      checkpoint) run_checkpoint async ;;
      immudb_restart)
        if alive "$(getv PID_immudb)"; then
          stop_child immudb 60 kill planned_12h_restart
          setv RETRY_immudb $(($(date +%s) + 2))
        else
          ev crash_skipped immudb '{"reason":"not running"}'
        fi
        ;;
      outage_start)
        setv WANT_immudb 0
        ev outage_start immudb '{"hours":1}'
        if alive "$(getv PID_immudb)"; then
          stop_child immudb 60 kill replica_outage
        fi
        ;;
      outage_end)
        setv WANT_immudb 1
        setv RETRY_immudb 0
        ev outage_end immudb '{}'
        ;;
    esac
  done
}

# ---------------------------------------------------------------- teardown

# teardown FINAL_CHECKPOINT(yes|no) EXIT_CODE REASON
teardown() {
  _td_final=$1
  _td_code=$2
  _td_why=$3
  log "stopping: $_td_why"
  if [ "$CKPT_PID" != 0 ]; then
    wait "$CKPT_PID" 2>/dev/null
    CKPT_PID=0
  fi
  for _td_n in soakd twin verifier ship; do
    stop_child "$_td_n" 120 stop shutdown
  done
  if [ "$_td_final" = yes ]; then
    run_checkpoint sync
  fi
  stop_child immudb 60 stop shutdown
  if [ -n "${CAFF_PID:-}" ]; then
    kill "$CAFF_PID" 2>/dev/null
  fi
  ev stop supervisor "{\"reason\":\"$_td_why\",\"exit\":$_td_code}"
  : >"$RUN/pids"
  exit "$_td_code"
}

# ---------------------------------------------------------------- main

STOP=""
trap 'STOP=${STOP:-signal}' TERM INT

make_schedule
for _m_n in soakd twin verifier ship immudb; do
  setv PID_$_m_n 0
  setv WANT_$_m_n 0
  setv RETRY_$_m_n 0
  setv SPAWNED_$_m_n 0
  setv SPAWNS_$_m_n 0
  setv NOTED_$_m_n 0
done
setv WANT_soakd 1
setv WANT_verifier 1
if [ "$TWIN" = 1 ]; then setv WANT_twin 1; fi
if [ -n "$REPLICA" ]; then
  setv WANT_ship 1
  setv WANT_immudb 1
fi
CKPT_PID=0
CKPT_N=0
CAFF_PID=""
if command -v caffeinate >/dev/null 2>&1; then
  caffeinate -i -w $$ >/dev/null 2>&1 &
  CAFF_PID=$!
fi

START=$(date +%s)
RUN_END=$((START + DURATION))
HALT=""
if [ "$TWIN" = 1 ]; then _m_twin=true; else _m_twin=false; fi
ev start supervisor "{\"profile\":\"$PROFILE\",\"duration_s\":$DURATION,\"seed\":$SEED,\"replica_port\":${REPLICA:-0},\"twin\":$_m_twin,\"schedule_events\":$SCHED_N}"
log "schedule: $SCHED_N events in $RUN/schedule.txt"
write_pids

if [ -n "$REPLICA" ]; then
  tick_child immudb
  _m_up=0
  _m_i=0
  while [ "$_m_i" -lt 60 ]; do
    if nc -z 127.0.0.1 "$REPLICA" >/dev/null 2>&1; then
      _m_up=1
      break
    fi
    sleep 1
    _m_i=$((_m_i + 1))
  done
  if [ "$_m_up" = 0 ]; then
    log "immudb did not listen on 127.0.0.1:$REPLICA within 60 s (see $RUN/immudb.log)"
    stop_child immudb 20 stop startup_failed
    ev stop supervisor '{"reason":"immudb did not listen","exit":1}'
    exit 1
  fi
  if "$ORACLE" -dir "$RUN" -create-replica -replica "immudb://immudb@127.0.0.1:$REPLICA/soak" \
      -password-file "$RUN/immudb.pw" >>"$RUN/oracle.log" 2>&1; then
    ev note immudb '{"reason":"replica database soak ready (replica=true)"}'
  else
    log "could not create replica database soak (see $RUN/oracle.log)"
    stop_child immudb 20 stop startup_failed
    ev stop supervisor '{"reason":"replica database not created","exit":1}'
    exit 1
  fi
fi

LAST_HOST=0
LAST_DISK=0
FINAL=yes
EXIT_CODE=0
REASON=""
while :; do
  if [ -n "$STOP" ]; then
    REASON=$STOP
    break
  fi
  NOW=$(date +%s)
  if [ "$NOW" -ge "$RUN_END" ]; then
    REASON="duration reached"
    break
  fi
  run_schedule
  tick_child soakd
  tick_child twin
  tick_child verifier
  if [ -n "$REPLICA" ]; then
    tick_child ship
    tick_child immudb
  fi
  if [ -n "$HALT" ]; then
    REASON="halt: $HALT"
    EXIT_CODE=2
    break
  fi
  if [ $((NOW - LAST_HOST)) -ge 60 ]; then
    host_sample
    LAST_HOST=$NOW
  fi
  if [ $((NOW - LAST_DISK)) -ge 10 ]; then
    LAST_DISK=$NOW
    if disk_low; then
      REASON="free disk space below 20%"
      EXIT_CODE=3
      FINAL=no
      break
    fi
  fi
  sleep 1
done
teardown "$FINAL" "$EXIT_CODE" "$REASON"
