#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# Plan-change 59 in the Linux container: SHA-256 builds A/B.
cd /w3
B=build/l59; mkdir -p $B
SQ=build/sqlite-amalgamation-3540100
build() { cc -std=c11 -O2 -g -D_GNU_SOURCE -DSQLITE_CORE $2 -Isrc -I$SQ src/immu.c src/immu_verify.c spike/perf-2026-11-18/system/tpcc_sys.c build/pc52/bin/sqlite3.o -o $B/tpcc-$1 -lm -lpthread -ldl || exit 2; }
build portable -DIMMU_PORTABLE_SHA256
build runtime ""
build static -march=armv8-a+crypto
# hash speed: 64-byte messages (one tree node) and 1 MiB
cat > $B/hspeed.c <<'C'
#include "immu_verify.h"
#include <stdio.h>
#include <time.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
int main(void){static unsigned char b[1<<20]; unsigned char o[32]; int i; double t;
 for(i=0;i<(int)sizeof b;i++) b[i]=(unsigned char)i;
 t=now(); for(i=0;i<5000000;i++){immu_sha256(b+(i&63),65,o); b[i&1023]^=o[0];} t=now()-t;
 printf("%s: 65-byte messages %.0f ns each;", immu_sha256_impl(), t/5e6*1e9);
 t=now(); for(i=0;i<200;i++) immu_sha256(b,sizeof b,o); t=now()-t;
 printf(" 1 MiB %.0f MB/s\n", 200.0/t*1.048576);}
C
for v in "portable -DIMMU_PORTABLE_SHA256" "runtime " "static -march=armv8-a+crypto"; do set -- $v
  cc -std=c99 -O2 -D_GNU_SOURCE $2 -Isrc src/immu_verify.c $B/hspeed.c -o $B/hspeed-$1 && echo -n "$1 build, " && $B/hspeed-$1; done
cat > $B/ab.txt <<'L'
idx-ckfn2       immu-idx 4 4096 -ckfn 2 -cksync 3 -ckbound 256 -cachekib 65536
L
cat > $B/ab2.txt <<'L'
imm-ckfn2       immu     4 4096 -ckfn 2 -cksync 3 -ckbound 256 -cachekib 262144
L
for rep in 1 2 3; do for v in portable runtime static; do
  REPS=1 SECS=120 TPCC=$B/tpcc-$v spike/group-commit/sweep.sh $B/ab.txt $B/ab-$v-$rep > /dev/null 2>&1 || echo "ab $v $rep failed"; done; done
for rep in 1 2; do for v in portable runtime static; do
  REPS=1 SECS=120 TPCC=$B/tpcc-$v spike/group-commit/sweep.sh $B/ab2.txt $B/ab2-$v-$rep > /dev/null 2>&1 || echo "ab2 $v $rep failed"; done; done
for k in ab ab2; do for v in portable runtime static; do cat $B/$k-$v-*/results.jsonl | python3 -c "
import json,sys
x=[json.loads(l)['r'] for l in sys.stdin]
print('$k $v', '/'.join('%.0f'%a['nopm'] for a in x), 'mean %.0f'%(sum(a['nopm'] for a in x)/len(x)), 'p99', '/'.join('%.1f'%a['w_p99'] for a in x), 'ok', all(a['ok'] for a in x))"; done; done
echo "== done"
