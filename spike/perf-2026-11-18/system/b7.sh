#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# Batch 7: single writer (warm page cache) with cheaper flushes; and fair-RESTART repeat at 4 workers
D=/path/to/immu-sqlite/build/perf-research/system
C="-seconds 45 -warmup 5"
for rep in 1 2; do
  for e in immu immu-idx; do
    $D/r2.sh b7-$e-w4-retry-barrier $e -- $C -workers 4 -fsync barrier
    $D/r2.sh b7-$e-w4-queue-barrier $e -- $C -workers 4 -mode queue -fsync barrier
    $D/r2.sh b7-$e-w8-queue-g8-barrier $e -- $C -workers 8 -mode queue -group 8 -fsync barrier
  done
  $D/r2.sh b7-immu-w4-retry immu -- $C -workers 4
  $D/r2.sh b7-immu-w4-ticket immu -- $C -workers 4 -mode ticket
  $D/r2.sh b7-immu-w4-ticket-fair immu -- $C -workers 4 -mode ticket -ckfair 1
done
