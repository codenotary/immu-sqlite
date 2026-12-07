#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
#
# Plan-change 52, step 2: the crash test against the prototype
# (docs/decisions/group-commit.md, "The crash test").
#
# Builds the prototype source (make_prototype.py, a patched copy of src/)
# and two test programs from it: the design, and the negative control
# without the publication sync. Then runs
#   - the functions and their refusals,
#   - the design, index off and on, writer checkpointing off and on:
#     no violation allowed,
#   - the model's control (no deferral): no violation, nothing lost,
#   - both negative controls: each must show its violation.
#
# Usage: spike/group-commit/crashtest.sh [DIR]     (default build/pc52/crash)
#   TXNS   transactions per recorded run (default 150)
#   SEEDS  images per crash point (default 6)
#   RUNS   recorded runs per configuration, with different workloads (default 1)
#   PROGS  directory with test_crash_gc and test_crash_gc_nosync built from
#          src/ (make group-commit): test src/ instead of the prototype. The
#          prototype applies only to src/ at 75028aa.
set -u
cd "$(dirname "$0")/../.."
DIR=${1:-build/pc52/crash}
TXNS=${TXNS:-150}
SEEDS=${SEEDS:-6}
RUNS=${RUNS:-1}
SQLITE_DIR=$(ls -d build/sqlite-amalgamation-* | head -1)
PROTO=build/pc52/proto/src
CFLAGS="-std=c99 -pedantic -O1 -g -Wall -Wextra -Werror -DSQLITE_CORE -I$PROTO -Itests -I$SQLITE_DIR"

mkdir -p "$DIR"
if [ -n "${PROGS:-}" ]; then
  # Step 4: the same runs against src/, with the programs "make group-commit" builds.
  cp "$PROGS/test_crash_gc" "$DIR/test_crash_gc" || exit 2
  cp "$PROGS/test_crash_gc_nosync" "$DIR/test_crash_gc_nopubsync" || exit 2
else
  [ -f build/sqlite3.o ] || make build/sqlite3.o || exit 2
  python3 spike/group-commit/make_prototype.py "$PROTO" || exit 2
  SRCS="$PROTO/immu.c $PROTO/immu_verify.c tests/crash_vfs.c tests/test_crash_gc.c build/sqlite3.o"
  cc $CFLAGS $SRCS -o "$DIR/test_crash_gc" || exit 2
  cc $CFLAGS -DIMMU_PC52_NO_PUB_SYNC $SRCS -o "$DIR/test_crash_gc_nopubsync" || exit 2
fi

fail=0
run() { # name, program, arguments
  local name=$1 prog=$2
  shift 2
  echo "== $name"
  if "$DIR/$prog" "$DIR/work" "$@"; then :; else
    fail=1
    echo "== $name: FAILED"
  fi
  echo
}

run "functions and refusals" test_crash_gc --basic --txns 1 --seeds 1
for seed in $(seq 1 "$RUNS"); do
  for idx in "" "--index"; do
    for ck in 0 40; do
      run "design: run $seed, index ${idx:-off}, writer autocheckpoint $ck" test_crash_gc \
        --mode defer --txns "$TXNS" --seeds "$SEEDS" --autockpt "$ck" --run-seed "$seed" $idx
    done
  done
  run "model control (no deferral): run $seed" test_crash_gc --mode full --txns "$TXNS" --seeds "$SEEDS" --autockpt 40 --run-seed "$seed"
  run "negative control: acknowledged before the flush, run $seed" test_crash_gc \
    --mode ackfirst --expect flush --txns "$TXNS" --seeds "$SEEDS" --autockpt 40 --run-seed "$seed"
  run "negative control: publication without the sync, run $seed" test_crash_gc_nopubsync \
    --mode defer --expect pub --txns "$TXNS" --seeds "$SEEDS" --autockpt 40 --run-seed "$seed"
done

if [ $fail = 0 ]; then echo "crashtest: ALL PASSED"; else echo "crashtest: FAILED"; fi
exit $fail
