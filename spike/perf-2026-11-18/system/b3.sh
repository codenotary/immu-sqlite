#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# Batch 3: WAL bound under nonstop OLTP, immu-idx, 4 workers, 2 reps interleaved
D=/path/to/immu-sqlite/build/perf-research/system
C="-workers 4 -seconds 45 -warmup 5"
for rep in 1 2; do
  $D/r2.sh b3-retry immu-idx -- $C -mode retry
  $D/r2.sh b3-retry-ck2000 immu-idx -- $C -mode retry -ckms 2000
  $D/r2.sh b3-ticket-fair immu-idx -- $C -mode ticket -ckfair 1
  $D/r2.sh b3-ticket-fair-trunc immu-idx -- $C -mode ticket -ckfair 1 -cktrunc 1
  $D/r2.sh b3-queue-fair immu-idx -- $C -mode queue -ckfair 1
done
