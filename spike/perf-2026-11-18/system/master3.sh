#!/bin/bash
# SPDX-License-Identifier: AGPL-3.0-only
D=/path/to/immu-sqlite/build/perf-research/system
while pgrep -f master2.sh >/dev/null; do sleep 5; done
$D/b7.sh
echo MASTER3-DONE
