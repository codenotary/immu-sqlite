#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Negative case N3 (phase5.md §2): macOS /usr/bin/sqlite3 has no .load.
# Passes when .load fails with a clear message.
# usage: no_load_check.sh SQLITE3 EXT
out=$("$1" :memory: ".load $2" 2>&1); rc=$?
case $out in
  *"unknown command"*)
    [ $rc -ne 0 ] || { echo "UNEXPECTED: exit status 0: $out"; exit 1; }
    echo "expected failure (rc $rc): $out"; exit 0 ;;
esac
echo "UNEXPECTED (rc $rc): $out"
exit 1
