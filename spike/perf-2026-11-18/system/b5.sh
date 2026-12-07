#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# Batch 5: group commit variants, immu and immu-idx, fullfsync full, interleaved
D=/path/to/immu-sqlite/build/perf-research/system
C="-seconds 45 -warmup 5"
for rep in 1 2; do
  for e in immu immu-idx; do
    $D/r2.sh b5-$e-w8-queue $e -- $C -workers 8 -mode queue
    $D/r2.sh b5-$e-w8-queue-g8 $e -- $C -workers 8 -mode queue -group 8
    $D/r2.sh b5-$e-w8-queue-g8-plainfsync $e -- $C -workers 8 -mode queue -group 8 -gplain 1
    $D/r2.sh b5-$e-w16-queue-g16 $e -- $C -workers 16 -mode queue -group 16
  done
done
