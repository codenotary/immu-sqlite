#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Interleaved real-driver A/B: 4 workers, fullfsync 0, 60 s + 10 s warm-up, fresh copies.
cd "$(dirname "$0")"
one() { # label bin engine template
  D=tp-$1.db; rm -f $D $D-wal $D-shm $D.tpcc-lock
  if [ -f "$4" ]; then cp "$4" $D; else cp ../../tpcc-2026-11-18/tpl/$4 $D; fi
  ./$2 -db $D -engine $3 -warehouses 4 -workers 4 -seconds 60 -warmup 10 -fullfsync 0 -reuse > tp-$1.json 2>tp-$1.err
  python3 -c "import json,sys; j=json.load(open('tp-$1.json')); print('$1', 'nopm', j['nopm'], 'tpm', j['tpm'], 'ok', j.get('ok'), 'walmax', j.get('wal_used_max_mib'), 'chk', j.get('immu_check_rows'))"
  rm -f $D $D-wal $D-shm $D.tpcc-lock
}
for r in 1 2; do
  one sqlite tpcc_base sqlite sqlite.db
  one base tpcc_base immu immu.db
  one v5 tpcc_v5 immu tpl-nodes.db
  one v5noidx tpcc_v5 immu tpl-nodes-noidx.db
done
