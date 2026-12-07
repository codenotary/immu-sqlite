# SPDX-License-Identifier: AGPL-3.0-only
# W3: Python sqlite3 + loadable extension, through bindings/python (immu_sqlite.load).
# usage: python3 -I harness.py EXT WRAPPERS_DIR WORK_DIR OUT_FILE
import os
import sqlite3
import sys

ext, wdir, work, out = sys.argv[1:5]
sys.path.insert(0, os.path.join(wdir, "..", "..", "bindings", "python"))
import immu_sqlite  # noqa: E402

def read(name):
    with open(os.path.join(wdir, name), encoding="utf-8") as f:
        return f.read()

db = os.path.join(work, "w3.db")
for suffix in ("", "-wal", "-shm", "-journal"):
    if os.path.exists(db + suffix):
        os.remove(db + suffix)

def connect(load):
    c = sqlite3.connect(db, isolation_level=None)
    if load:
        immu_sqlite.load(c, ext)
        c.executescript(read("connect.sql"))
    return c

c = connect(True)
c.executescript(read("scenario.sql"))
c.close()

failed = 0
checks = [l.split("\t", 2) for l in read("checks.tsv").splitlines() if l and not l.startswith("#")]
for conn, expect, sql in checks:
    c = connect(conn == "ext")
    want = expect[len("error:"):]
    try:
        c.executescript(sql)
        print("CHECK FAIL (no error):", sql)
        failed += 1
    except sqlite3.Error as e:
        if want in str(e):
            print("check ok:", sql, "->", e)
        else:
            print("CHECK FAIL (wrong error):", sql, "->", e)
            failed += 1
    c.close()

c = connect(True)
rows = c.execute(read("report.sql")).fetchall()
with open(out, "w", encoding="utf-8") as f:
    f.write("wrapper=python %s sqlite3\n" % sys.version.split()[0])
    f.write("checks=%d/%d\n" % (len(checks) - failed, len(checks)))
    for k, v in rows:
        f.write("%s=%s\n" % (k, v))
sys.exit(1 if failed else 0)
