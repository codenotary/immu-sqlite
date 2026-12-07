#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
D=/path/to/immu-sqlite/build/perf-research/system
for spec in "8192 immu" "16384 immu" "16384 immu-idx" "16384 sqlite" "8192 immu-idx" "4096 immu"; do
  set -- $spec
  $D/tpcc_sys -db $D/tpl/p$1/$2.db -engine $2 -warehouses 4 -pagesize $1 -loadonly 2>>$D/stderr.log | tee -a $D/loads.jsonl
done
