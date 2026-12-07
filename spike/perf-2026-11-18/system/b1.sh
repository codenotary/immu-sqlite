#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# Batch 1: starvation and group commit, immu, 8 workers, fullfsync on, interleaved, 2 reps
D=/path/to/immu-sqlite/build/perf-research/system
C="-workers 8 -seconds 45 -warmup 5"
for rep in 1 2; do
  $D/r.sh b1-retry immu -- $C -mode retry
  $D/r.sh b1-ticket immu -- $C -mode ticket
  $D/r.sh b1-flock immu -- $C -mode flock
  $D/r.sh b1-queue immu -- $C -mode queue
  $D/r.sh b1-queue-g8 immu -- $C -mode queue -group 8
  $D/r.sh b1-ticket-fair immu -- $C -mode ticket -ckfair 1
done
