#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Start the Corner Pharmacy example on http://127.0.0.1:5180. Ctrl-C stops
# it. --reset wipes the example data (build/example-pharmacy).
# --lan also serves the web UI on the local network (private addresses only);
# the SQLite file stays on this machine either way.
# --monitor also starts immu-monitor on http://HOST:7070 (monitor/README.md),
# watching app.db, and turns on the probe in the app (IMMU_MONITOR=1).
# Needs: make loadable (build/dist/immu.dylib or .so), Node 22.13+.
set -eu
cd "$(dirname "$0")/../.."
DATA=build/example-pharmacy
HOST=127.0.0.1
MONITOR=0
for arg in "$@"; do
  case "$arg" in
    --reset) rm -rf "$DATA" ;;
    --lan) HOST=0.0.0.0 ;;
    --monitor) MONITOR=1 ;;
    *) echo "usage: $0 [--reset] [--lan] [--monitor]" >&2; exit 2 ;;
  esac
done
mkdir -p "$DATA"
[ -e build/dist/immu.dylib ] || [ -e build/dist/immu.so ] || { echo "missing build/dist/immu.*: run make loadable" >&2; exit 1; }
MONITOR_PID=
trap '[ -z "$MONITOR_PID" ] || kill $MONITOR_PID 2>/dev/null' EXIT INT TERM
if [ "$MONITOR" = 1 ]; then
  node monitor/immu-monitor.mjs --db "$DATA/app.db" --host "$HOST" > "$DATA/monitor.log" 2>&1 &
  MONITOR_PID=$!
  echo "immu-monitor: http://$HOST:7070/ (log: $DATA/monitor.log)"
fi
IMMU_MONITOR=$MONITOR HOST="$HOST" DATA_DIR="$DATA" node examples/pharmacy/server.mjs
