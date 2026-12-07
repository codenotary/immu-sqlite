#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# TPC-C-style matrix: load each engine once (4 warehouses), then copy the
# loaded file for every run; engines interleaved within each repetition.
set -u
cd "$(dirname "$0")/../.."
OUT=${OUT:-build/tpcc-$(date +%F)}; mkdir -p $OUT/tpl $OUT/run
R=$OUT/results.jsonl; : > $R
for e in sqlite immu immu-idx; do build/bench_tpcc -db $OUT/tpl/$e.db -engine $e -warehouses 4 -loadonly >> $OUT/load.jsonl 2>>$OUT/log.txt; done
for rep in 1 2; do
  for fs in 1 0; do
    for w in 1 4 8; do
      [ $fs = 0 ] && [ $w != 4 ] && continue
      for e in sqlite immu immu-idx; do
        rm -f $OUT/run/x.db $OUT/run/x.db-wal $OUT/run/x.db-shm
        cp $OUT/tpl/$e.db $OUT/run/x.db
        printf '%s rep %s fullfsync %s workers %s %s\n' "$(date +%T)" $rep $fs $w $e >> $OUT/log.txt
        build/bench_tpcc -db $OUT/run/x.db -engine $e -warehouses 4 -workers $w -seconds 120 -warmup 15 -fullfsync $fs -reuse >> $R 2>>$OUT/log.txt || echo "FAILED $e $w $fs" >> $OUT/log.txt
      done
    done
  done
done
rm -f $OUT/run/x.db*
echo done >> $OUT/log.txt
