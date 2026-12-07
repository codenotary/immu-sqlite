#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# run.sh BIN ENGINE TEMPLATE N [-prep SQL] [-nodes] [extra args]: fresh copy, optional setup, measure
cd "$(dirname "$0")"; B=$1; E=$2; T=$3; N=$4; shift 4
D=run-$E$TAG.db
rm -f $D $D-wal $D-shm
if [ -f "$T" ]; then cp "$T" $D; else cp ../../tpcc-2026-11-18/tpl/$T $D; fi
if [ "$1" = "-prep" ]; then ./sqlite3-dbstat $D "$2" >/dev/null; shift 2; fi
if [ "$1" = "-nodes" ]; then python3 nodes_prep.py $D; shift 1; fi
./$B -db $D -engine $E -n $N -ckpt 2000 "$@"
