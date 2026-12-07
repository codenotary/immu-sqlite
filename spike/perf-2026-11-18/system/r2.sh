#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# usage: r.sh LABEL ENGINE [tpl-dir] -- driver args...
# clones the loaded template (APFS clone), runs one tpcc_sys run, appends JSON to results.jsonl
D=/path/to/immu-sqlite/build/perf-research/system
label=$1; eng=$2; shift 2
tpl=/path/to/immu-sqlite/build/tpcc-2026-11-18/tpl
if [ "$1" != "--" ]; then tpl=$1; shift; fi
shift
db=$D/run/$label.$$.db
rm -f $db $db-wal $db-shm
cp -c $tpl/$eng.db $db
out=$($D/${BIN:-tpcc_sys2} -db $db -engine $eng -warehouses 4 -reuse "$@" 2>>$D/stderr.log)
rc=$?
echo "{\"label\": \"$label\", \"rc\": $rc, \"t\": \"$(date +%H:%M:%S)\", \"r\": $out}" | tee -a $D/results.jsonl
rm -f $db $db-wal $db-shm
