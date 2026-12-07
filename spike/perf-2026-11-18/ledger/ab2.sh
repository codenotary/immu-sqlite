#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
cd "$(dirname "$0")"
f() { sed -n '1p;8p' | awk '{print $3, $4, $5, $12, $13, $14, $15, $16}'; }
for r in 1 2 3; do
  echo "R$r sqlite   $(./run.sh measure_base sqlite sqlite.db 6000 2>/dev/null | f)"
  echo "R$r base     $(./run.sh measure_base immu immu.db 6000 2>/dev/null | f)"
  echo "R$r v5       $(./run.sh measure_v5 immu immu.db 6000 -nodes 2>/dev/null | f)"
  echo "R$r v5-noidx $(./run.sh measure_v5 immu immu.db 6000 -prep 'DROP INDEX _immu_entries_key' -nodes 2>/dev/null | f)"
done
