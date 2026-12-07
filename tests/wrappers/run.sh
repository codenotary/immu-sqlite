#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-only
# Wrapper exit-test matrix W1-W7 and negative cases N1-N4
# (docs/decisions/phase5.md §2). Called by `make wrappers`, which builds the
# binaries first. Offline: nothing is downloaded; an environment that is not
# installed prints SKIP with the reason and never counts as a pass.
#
# usage: run.sh BIN_DIR LOADABLE
#   BIN_DIR   build/wrappers (harness-c, harness-c-system, wrapcheck,
#             sqlite3-load, libsqlite3.*)
#   LOADABLE  build/dist/immu.dylib or immu.so
# Environment: PYTHON313 (default: `uv python find 3.13`, no download),
#   NODE (node), BUN (bun), CARGO (cargo).
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
W=$ROOT/tests/wrappers
BIN=$(cd "$1" && pwd)
EXT=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
OUT=$BIN/out
rm -rf "$OUT" && mkdir -p "$OUT"
SUMMARY=$OUT/summary.txt
: > "$SUMMARY"
OS=$(uname -s)
fails=0

row() { # STATUS NAME DETAIL
  printf '%-5s %-4s %s\n' "$1" "$2" "$3" | tee -a "$SUMMARY"
  case $1 in FAIL) fails=$((fails + 1)) ;; esac
}

# Harness run + per-file wrapcheck. NAME DESCRIPTION CMD...
wrapper() {
  name=$1 desc=$2
  shift 2
  if "$@" > "$OUT/$name.log" 2>&1; then
    if "$BIN/wrapcheck" "$OUT/$name.out" >> "$OUT/$name.log" 2>&1; then
      row PASS "$name" "$desc | $(grep '^ok' "$OUT/$name.log" | tail -1 | sed 's/^ok *//')"
      return
    fi
  fi
  row FAIL "$name" "$desc | see $OUT/$name.log: $(grep -E 'FAIL|rror|panicked' "$OUT/$name.log" | head -1)"
}

negative() { # NAME DESCRIPTION CMD...
  name=$1 desc=$2
  shift 2
  if "$@" > "$OUT/$name.log" 2>&1; then
    row PASS "$name" "$desc | $(head -1 "$OUT/$name.log")"
  else
    row FAIL "$name" "$desc | $(head -3 "$OUT/$name.log" | tr '\n' ' ')"
  fi
}

echo "== wrapper matrix (loadable: $EXT)"

# W1: C, static, pinned amalgamation: immu_register, and sqlite3_auto_extension.
wrapper W1 "C static, pinned SQLite, immu_register" "$BIN/harness-c" register "$W" "$OUT" "$OUT/W1.out" w1
wrapper W1b "C static, pinned SQLite, sqlite3_auto_extension" "$BIN/harness-c" auto "$W" "$OUT" "$OUT/W1b.out" w1b

# W2: Apple system libsqlite3. It is built without loadable-extension support,
# so the extension can only be linked in statically (phase5.md §2).
if [ "$OS" = Darwin ] && [ -x "$BIN/harness-c-system" ]; then
  wrapper W2 "C static, Apple system libsqlite3, immu_register" "$BIN/harness-c-system" register "$W" "$OUT" "$OUT/W2.out" w2
  negative N4 "Apple sqlite3_auto_extension is ignored; ledgered writes fail closed" \
    "$BIN/harness-c-system" apple-auto "$W" "$OUT" /dev/null w2
  # W2b: the same, built for a macOS 15 deployment target with every newer
  # API an error. Failed before P3 (sqlite3_set_clientdata is macOS 26+ in
  # Apple's SDK, phase5.md E7).
  if [ -x "$BIN/harness-c-system15" ]; then
    wrapper W2b "C static, Apple system libsqlite3, deployment target macOS 15" "$BIN/harness-c-system15" register "$W" "$OUT" "$OUT/W2b.out" w2b
  else
    row FAIL W2b "harness-c-system15 missing in $BIN (does it compile for macOS 15?)"
  fi
  # Swift through the same C entry point was tested in the design review
  # (phase5.md E6) and is not repeated here.
else
  row SKIP W2 "not macOS: Apple system SQLite not present"
  row SKIP N4 "not macOS"
fi

# W3: Python 3.13 (uv-managed), loadable, through bindings/python.
PY=${PYTHON313:-$(UV_PYTHON_DOWNLOADS=never UV_OFFLINE=1 uv --no-cache python find 3.13 2>/dev/null)}
[ -n "$PY" ] || PY=$(ls "${UV_PYTHON_INSTALL_DIR:-$HOME/.local/share/uv/python}"/cpython-3.13*/bin/python3.13 2>/dev/null | head -1)
if [ -n "$PY" ] && [ -x "$PY" ] && "$PY" -I -c 'import sqlite3; sqlite3.connect(":memory:").enable_load_extension' 2>/dev/null; then
  wrapper W3 "Python $("$PY" -I -c 'import sys;print(sys.version.split()[0])') sqlite3, loadable" \
    "$PY" -I -B "$W/python/harness.py" "$EXT" "$W" "$OUT" "$OUT/W3.out"
else
  row SKIP W3 "no Python 3.13 with enable_load_extension found (uv python find 3.13, no download; set PYTHON313)"
fi
if [ "$OS" = Darwin ] && [ -x /usr/bin/python3 ]; then
  negative N1 "macOS /usr/bin/python3 cannot load extensions" /usr/bin/python3 -I "$W/python/no_load_check.py"
else
  row SKIP N1 "no macOS /usr/bin/python3"
fi

# W4: node:sqlite, loadable, through bindings/node.
NODE=${NODE:-node}
if command -v "$NODE" >/dev/null 2>&1 && "$NODE" -e 'require("node:sqlite")' >/dev/null 2>&1; then
  wrapper W4 "Node $("$NODE" --version) node:sqlite, loadable" "$NODE" "$W/node/harness.mjs" "$EXT" "$W" "$OUT" "$OUT/W4.out"
else
  row SKIP W4 "no node with node:sqlite"
fi

# W5: Bun, loadable, with setCustomSQLite (pinned amalgamation as a shared library).
BUN=${BUN:-bun}
LIBSQLITE=$(ls "$BIN"/libsqlite3.dylib "$BIN"/libsqlite3.so 2>/dev/null | head -1)
if command -v "$BUN" >/dev/null 2>&1; then
  if [ -n "$LIBSQLITE" ]; then
    wrapper W5 "Bun $("$BUN" --version) bun:sqlite + setCustomSQLite, loadable" \
      "$BUN" "$W/bun/harness.ts" "$EXT" "$W" "$OUT" "$OUT/W5.out" "$LIBSQLITE"
  else
    row FAIL W5 "libsqlite3 shared library missing in $BIN"
  fi
  if [ "$OS" = Darwin ]; then
    # From a directory without libsqlite3.dylib (Bun loads one from the cwd).
    negative N2 "Bun default SQLite (Apple) cannot load extensions" sh -c "cd '$W/bun' && '$BUN' no_load_check.ts '$EXT'"
  else
    row SKIP N2 "not macOS"
  fi
else
  row SKIP W5 "bun not installed"
  row SKIP N2 "bun not installed"
fi

# W6: rusqlite (bundled SQLite), loadable; only from crates already cached.
CARGO=${CARGO:-cargo}
MAN=$W/rust/Cargo.toml
if ! command -v "$CARGO" >/dev/null 2>&1; then
  row SKIP W6 "cargo not installed"
elif ! "$CARGO" fetch --offline --locked --manifest-path "$MAN" > "$OUT/W6-fetch.log" 2>&1; then
  row SKIP W6 "crates in tests/wrappers/rust/Cargo.lock not cached offline: $(grep -m1 -i error "$OUT/W6-fetch.log")"
elif ! "$CARGO" build --offline --locked -q --manifest-path "$MAN" --target-dir "$BIN/rust-target" > "$OUT/W6-build.log" 2>&1; then
  row FAIL W6 "rusqlite harness does not build, see $OUT/W6-build.log"
else
  wrapper W6 "Rust rusqlite 0.32.1 (bundled), loadable" \
    "$BIN/rust-target/debug/immu-wrapper-rusqlite" "$EXT" "$W" "$OUT" "$OUT/W6.out"
fi

# W7: sqlite3 CLI with .load (pinned amalgamation, load extension enabled).
if [ -x "$BIN/sqlite3-load" ]; then
  wrapper W7 "sqlite3 CLI $("$BIN/sqlite3-load" -version | cut -d' ' -f1) .load" \
    sh "$W/cli/harness.sh" "$BIN/sqlite3-load" "$EXT" "$W" "$OUT" "$OUT/W7.out"
else
  row FAIL W7 "CLI with .load missing in $BIN"
fi
if [ "$OS" = Darwin ] && [ -x /usr/bin/sqlite3 ]; then
  negative N3 "macOS /usr/bin/sqlite3 has no .load" sh "$W/cli/no_load_check.sh" /usr/bin/sqlite3 "$EXT"
else
  row SKIP N3 "no macOS /usr/bin/sqlite3"
fi

# Cross-wrapper: every produced output together (same tx count, same entries).
outs=$(ls "$OUT"/W*.out 2>/dev/null | sort)
if [ -n "$outs" ]; then
  # shellcheck disable=SC2086
  if "$BIN/wrapcheck" $outs > "$OUT/cross.log" 2>&1; then
    row PASS ALL "$(tail -1 "$OUT/cross.log")"
  else
    row FAIL ALL "outputs differ, see $OUT/cross.log"
  fi
fi

echo "== summary ($SUMMARY)"
cat "$SUMMARY"
pass=$(grep -c '^PASS' "$SUMMARY"); skip=$(grep -c '^SKIP' "$SUMMARY")
echo "wrappers: $pass passed, $fails failed, $skip skipped (a skip is not a pass)"
[ $fails -eq 0 ]
