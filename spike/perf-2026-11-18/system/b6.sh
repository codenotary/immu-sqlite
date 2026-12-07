#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
# Batch 6: load time with and without auto-checkpoints during the load (immu-idx, immu), page 4096
D=/path/to/immu-sqlite/build/perf-research/system
mkdir -p $D/tpl/load
for spec in "immu 0" "immu 1000" "immu-idx 1000" "immu-idx 0"; do set -- $spec
  rm -f $D/tpl/load/x.db*
  /usr/bin/time -l $D/tpcc_sys2 -db $D/tpl/load/x.db -engine $1 -warehouses 4 -loadonly -loadckpt $2 2>$D/tpl/load/time-$1-$2.txt | sed "s/^/{\"loadckpt\": $2, \"r\": /; s/\$/}/" | tee -a $D/loads2.jsonl
done
rm -f $D/tpl/load/x.db*
