# SPDX-License-Identifier: AGPL-3.0-only
"""Load the immu-sqlite extension into a sqlite3 connection. Nothing else.

    import sqlite3, immu_sqlite
    db = sqlite3.connect("app.db", isolation_level=None)
    immu_sqlite.load(db)
    # loading sets PRAGMA synchronous = FULL and recursive_triggers = ON itself

The binary is looked up in this order: the path argument, $IMMU_SQLITE_EXT,
then immu.{dylib,so,dll} next to this file (the wheel ships it there). The
Python must be built with loadable-extension support (macOS /usr/bin/python3
is not; python.org, Homebrew, uv and most Linux builds are).
"""
import os
import sys

__all__ = ["load", "path", "__version__"]
__version__ = "0.1.0"


def path():
    """Path of the bundled loadable library (without checking that it exists)."""
    ext = {"darwin": "dylib", "win32": "dll"}.get(sys.platform, "so")
    return os.path.join(os.path.dirname(os.path.abspath(__file__)), "immu." + ext)


def load(conn, ext_path=None):
    """Load the extension into conn; loading is switched off again afterwards."""
    p = ext_path or os.environ.get("IMMU_SQLITE_EXT") or path()
    if not hasattr(conn, "enable_load_extension"):
        raise RuntimeError("this Python's sqlite3 cannot load extensions "
                           "(built without loadable-extension support; macOS "
                           "/usr/bin/python3 is one such build)")
    if not ext_path and not os.environ.get("IMMU_SQLITE_EXT") and not os.path.exists(p):
        raise RuntimeError("immu-sqlite: no binary at %s; this wheel has none for "
                           "this platform. Build it from source (make loadable) and "
                           "pass its path or set IMMU_SQLITE_EXT." % p)
    conn.enable_load_extension(True)
    try:
        conn.load_extension(p)
    finally:
        conn.enable_load_extension(False)
