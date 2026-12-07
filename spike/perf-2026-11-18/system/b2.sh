#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# Batch 2: flush level, 4 workers, retry (the published policy), interleaved, 2 reps
D=/path/to/immu-sqlite/build/perf-research/system
C="-workers 4 -seconds 45 -warmup 5"
for rep in 1 2; do
  for e in sqlite immu immu-idx; do
    for f in full barrier plain; do $D/r.sh b2-$e-$f $e -- $C -fsync $f; done
  done
  $D/r.sh b2-sqlite-normal sqlite -- $C -sync NORMAL
done
