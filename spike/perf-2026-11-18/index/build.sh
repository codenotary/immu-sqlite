#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# usage: build.sh out [extra cflags]; builds trace driver against ./src
out=$1; shift
cc -std=c99 -O2 -g -Wall -Wextra -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -DSQLITE_CORE "$@" -Isrc -I../../../build/sqlite-amalgamation-3540100 -I. src/immu.c src/immu_verify.c trace.c ../../../build/sqlite3.o -o $out -lm
