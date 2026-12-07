#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# build.sh VARIANT_DIR OUT
cd /path/to/immu-sqlite
R=build/perf-research/ledger
cc -std=c99 -O2 -g -w -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -DSQLITE_CORE -I$R/$1 -Ibuild/sqlite-amalgamation-3540100 $R/$1/immu.c $R/$1/immu_verify.c $R/measure.c build/sqlite3.o -o $R/$2
