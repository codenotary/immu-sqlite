#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
cd "$(dirname "$0")"
for r in 1 2 3; do
  echo "R$r sqlite $(./run.sh measure_base sqlite sqlite.db 6000 2>/dev/null | sed -n '1p;8p' | tr '\n' ' ')"
  echo "R$r base $(./run.sh measure_base immu immu.db 6000 2>/dev/null | sed -n '1p;8p' | tr '\n' ' ')"
  echo "R$r v2 $(./run.sh measure_v2 immu immu.db 6000 2>/dev/null | sed -n '1p;8p' | tr '\n' ' ')"
  echo "R$r v3 $(./run.sh measure_v3 immu immu.db 6000 -nodes 2>/dev/null | sed -n '1p;8p' | tr '\n' ' ')"
  echo "R$r v4 $(./run.sh measure_v3 immu immu.db 6000 -prep 'DROP INDEX _immu_entries_key' -nodes 2>/dev/null | sed -n '1p;8p' | tr '\n' ' ')"
done
