#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Plan-change 52, step 2: build the prototype source.

Copies src/ to OUT (default build/pc52/proto/src) and applies the group-commit
prototype to the copy of immu.c. src/ is not changed. Every edit has an
anchor in the current source; a missing anchor stops the script.

Usage: spike/group-commit/make_prototype.py [OUT]
"""
import pathlib
import re
import shutil
import sys

ROOT = pathlib.Path(__file__).resolve().parents[2]
OUT = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / "build/pc52/proto/src"
INC = pathlib.Path(__file__).with_name("gc_proto.inc.c")


def replace_once(text, old, new, what):
    if text.count(old) != 1:
        sys.exit(f"make_prototype: anchor for '{what}' found {text.count(old)} times, expected 1")
    return text.replace(old, new)


if OUT.exists():
    shutil.rmtree(OUT)
shutil.copytree(ROOT / "src", OUT)
p = OUT / "immu.c"
s = p.read_text()

# 1. The connection mark.
s = replace_once(
    s,
    "  int anchored;             /* _immu_stmt_cache is connected */\n",
    "  int anchored;             /* _immu_stmt_cache is connected */\n"
    "  int defer;                /* pc52: immu_defer_flush(1) was called on this connection */\n",
    "connection mark",
)

# 2. The _immu_meta update trigger allows the new key.
s = replace_once(
    s,
    "OLD.key IN ('frozen', 'frozen_reason', 'frozen_at', 'catalog_version')) BEGIN",
    "OLD.key IN ('frozen', 'frozen_reason', 'frozen_at', 'catalog_version', 'deferred_flush')) BEGIN",
    "meta trigger",
)

# 3. Ledgered writes: NORMAL is accepted on a marked connection while the file switch is on.
s = replace_once(
    s,
    '               " (SELECT value FROM main._immu_meta WHERE key = \'frozen\'),"\n'
    '               " (SELECT value FROM main._immu_meta WHERE key = \'catalog_version\')",\n',
    '               " (SELECT value FROM main._immu_meta WHERE key = \'frozen\'),"\n'
    '               " (SELECT value FROM main._immu_meta WHERE key = \'catalog_version\'),"\n'
    '               " (SELECT value FROM main._immu_meta WHERE key = \'deferred_flush\')",\n',
    "settings query",
)
s = replace_once(
    s,
    "      catver = sqlite3_column_int64(st, 3);\n",
    "      catver = sqlite3_column_int64(st, 3);\n      gc_on = sqlite3_column_int64(st, 4);\n",
    "settings read",
)
s = replace_once(
    s,
    "  sqlite3_int64 sync = -1, rec = -1, frozen = 1, catver = 0;\n  int have_cv = 0;\n",
    "  sqlite3_int64 sync = -1, rec = -1, frozen = 1, catver = 0, gc_on = 0;\n  int have_cv = 0;\n",
    "settings variables",
)
s = replace_once(
    s,
    "  if (sync != 2 && sync != 3)\n"
    '    return "immu: ledgered writes require PRAGMA synchronous = FULL or EXTRA (the extension sets FULL when it is"\n',
    "  if (sync == 1 && cs->defer && gc_on != 1)\n"
    '    return "immu: group commit was switched off for this file (immu_group_commit(\'off\')) while this connection"\n'
    '           " defers its flush; run SELECT immu_defer_flush(0)";\n'
    "  if (sync != 2 && sync != 3 && !(sync == 1 && cs->defer && gc_on == 1))\n"
    '    return "immu: ledgered writes require PRAGMA synchronous = FULL or EXTRA (the extension sets FULL when it is"\n',
    "settings check",
)

# 4. Wrap publication and admin functions; add the three new functions.
m = re.search(r"static const struct \{\n  const char \*name;\n  int nargs, flags;\n  immu_sql_fn fn;\n\} FUNCS\[\] = \{\n(.*?)\n    \{0, 0, 0, 0\}\};", s, re.S)
if not m:
    sys.exit("make_prototype: FUNCS table not found")
table = m.group(1)
pub = sorted(set(re.findall(r"F_PUB, (fn_\w+)\}", table)))
adm = sorted(set(re.findall(r"F_ADMIN, (fn_\w+)\}", table)))
if len(pub) < 8 or len(adm) < 8:
    sys.exit(f"make_prototype: unexpected FUNCS table ({len(pub)} publication, {len(adm)} admin functions)")
new_table = re.sub(r"F_PUB, (fn_\w+)\}", r"F_PUB, \1_gc}", table)
new_table = re.sub(r"F_ADMIN, (fn_\w+)\}", r"F_ADMIN, \1_gc}", new_table)
new_table += (
    '\n    {"immu_group_commit", 1, F_ADMIN, fn_group_commit},'
    '\n    {"immu_defer_flush", 1, SQLITE_DIRECTONLY, fn_defer_flush},'
    '\n    {"immu_flush", 0, SQLITE_DIRECTONLY, fn_flush},'
)
s = s.replace(table, new_table)

wrappers = INC.read_text() + "\n"
for f in pub:
    wrappers += f"static void {f}_gc(sqlite3_context *c, int n, sqlite3_value **v) {{ gc_pub_call(c, n, v, {f}); }}\n"
for f in adm:
    wrappers += f"static void {f}_gc(sqlite3_context *c, int n, sqlite3_value **v) {{ gc_admin_call(c, n, v, {f}); }}\n"
s = replace_once(
    s,
    "typedef void (*immu_sql_fn)(sqlite3_context *, int, sqlite3_value **);\n",
    wrappers + "\ntypedef void (*immu_sql_fn)(sqlite3_context *, int, sqlite3_value **);\n",
    "function table typedef",
)

p.write_text(s)
print(f"prototype source in {OUT}: {len(pub)} publication and {len(adm)} admin functions wrapped")
