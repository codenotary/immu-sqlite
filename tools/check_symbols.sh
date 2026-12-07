#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Every external symbol defined in the given objects must start with immu_ or
# sqlite3_immu_ (decisions phase5.md §1), so the amalgamation can be linked
# into any program. KNOWN is a space-separated list of known exceptions; each
# must still be present, so the list cannot go stale.
# usage: check_symbols.sh "KNOWN..." OBJECT...
known=$1
shift
bad=0
syms=$(nm -g "$@" | awk 'NF >= 3 && $2 ~ /^[TDSBC]$/ {print $3}' | sed 's/^_//' | sort -u)
for s in $syms; do
  case $s in
    immu_*|sqlite3_immu_*) ;;
    *)
      case " $known " in
        *" $s "*) echo "check_symbols: KNOWN EXCEPTION: $s" ;;
        *) echo "check_symbols: FAIL: unprefixed exported symbol: $s"; bad=1 ;;
      esac ;;
  esac
done
for k in $known; do
  echo "$syms" | grep -qx "$k" || { echo "check_symbols: FAIL: $k is no longer exported; remove it from DIST_KNOWN_LEAKS"; bad=1; }
done
[ $bad -eq 0 ] && echo "check_symbols: ok ($(echo "$syms" | wc -l | tr -d ' ') exported symbols, all prefixed except the known list)"
exit $bad
