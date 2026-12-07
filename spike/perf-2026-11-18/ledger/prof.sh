#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# prof.sh BIN ENGINE TEMPLATE OUT [args]: fresh copy, warm 20 s with a 1 GB page cache, sample 15 s
cd "$(dirname "$0")"; B=$1; E=$2; T=$3; O=$4; shift 4
rm -f run-$E.db run-$E.db-wal run-$E.db-shm
cp ../../tpcc-2026-11-18/tpl/$T run-$E.db
cat run-$E.db > /dev/null
./$B -db run-$E.db -engine $E -n 1000000 -ckpt 2000 -cache 1000000 "$@" > $O.out 2>&1 &
P=$!
sleep 20
sample $P 15 -file $O.txt >/dev/null 2>&1
kill $P 2>/dev/null; wait
python3 fold.py $O.txt > $O.fold
