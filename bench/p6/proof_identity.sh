#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Proof bytes of two commits on the same ledgers: builds bench/p6/proofdump.c
# against src/ of BASE (git archive) and of the working tree, creates two
# ledgers (index off, on) with the BASE build, dumps every proof with both
# builds and compares. Usage (repository root): bench/p6/proof_identity.sh BASE OUT
set -eu
base=$1; out=$2
SQ=build/sqlite-amalgamation-3540100
rm -rf "$out" && mkdir -p "$out/base"
git archive "$base" src | tar -x -C "$out/base"
for v in base new; do
  if [ $v = base ]; then s="$out/base/src"; else s=src; fi
  cc -std=c99 -O2 -DSQLITE_CORE -I"$s" -I$SQ "$s/immu.c" "$s/immu_verify.c" bench/p6/proofdump.c build/sqlite3.o -o "$out/pd-$v"
done
for idx in "" index; do
  db="$out/ledger${idx:+-$idx}.db"
  "$out/pd-base" create "$db" $idx > "$out/base${idx:+-$idx}.txt"
  "$out/pd-new" dump "$db" > "$out/new${idx:+-$idx}.txt"
  n=$(wc -l < "$out/base${idx:+-$idx}.txt" | tr -d ' ')
  e=$(grep -c ' error: ' "$out/base${idx:+-$idx}.txt" || true)
  if cmp -s "$out/base${idx:+-$idx}.txt" "$out/new${idx:+-$idx}.txt"; then
    echo "proof identity (${idx:-index off}): $n results ($e error results) identical"
  else
    echo "proof identity (${idx:-index off}): DIFFERENT"; exit 1
  fi
done
