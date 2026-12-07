#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# IDX_CHUNK variants: build the index on the no-index template, then the trace mix
T=../../tpcc-2026-11-18/tpl
for C in 4 6 7 5; do
  ./build.sh trace_c$C -DIDX_CHUNK=$C 2>/dev/null
  cp -c $T/immu.db db/c$C.db; rm -f db/c$C.db-wal db/c$C.db-shm
  echo "== C=$C"; ./trace_c$C -db db/c$C.db -engine immu-idx -warehouses 4 -enable
  ls -la db/c$C.db | awk '{print "size", $2}'
  ./trace_c$C -db db/c$C.db -engine immu-idx -warehouses 4 -n 3000 | grep -v "order_status\|stock_level"
done
