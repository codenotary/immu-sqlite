# SPDX-License-Identifier: AGPL-3.0-only
# Negative case N1 (phase5.md §2): macOS /usr/bin/python3 cannot load
# extensions. Passes when the attempt fails with a clear AttributeError.
import sqlite3
import sys

try:
    sqlite3.connect(":memory:").enable_load_extension(True)
except AttributeError as e:
    print("expected failure:", e)
    sys.exit(0)
print("UNEXPECTED: this Python can load extensions (python %s); update the docs" % sys.version.split()[0])
sys.exit(1)
