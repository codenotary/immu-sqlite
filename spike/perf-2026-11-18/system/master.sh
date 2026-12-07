#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
D=/path/to/immu-sqlite/build/perf-research/system
while pgrep -f loads.sh >/dev/null; do sleep 5; done
$D/b1.sh; $D/b2.sh
echo MASTER-DONE
