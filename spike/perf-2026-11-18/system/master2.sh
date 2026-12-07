#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
D=/path/to/immu-sqlite/build/perf-research/system
while pgrep -f master.sh >/dev/null; do sleep 5; done
$D/b3.sh; $D/b5.sh; $D/b4.sh; $D/b6.sh
echo MASTER2-DONE
