#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# Batch 4: page size, cache, mmap. 4 workers, retry. fsync full and plain. 2 reps interleaved.
D=/path/to/immu-sqlite/build/perf-research/system
C="-workers 4 -seconds 45 -warmup 5"
for rep in 1 2; do
 for f in full plain; do
  for e in immu immu-idx; do
   $D/r2.sh b4-$e-$f-p4096 $e -- $C -fsync $f
   $D/r2.sh b4-$e-$f-p16384 $e $D/tpl/p16384 -- $C -fsync $f
   $D/r2.sh b4-$e-$f-cache64 $e -- $C -fsync $f -cachekib 65536
   $D/r2.sh b4-$e-$f-mmap $e -- $C -fsync $f -mmap 4294967296
  done
  $D/r2.sh b4-immu-$f-p8192 immu $D/tpl/p8192 -- $C -fsync $f
 done
done
