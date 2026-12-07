<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# immu-sqlite

A SQLite extension that makes selected tables tamper-evident. Every
committed transaction on a ledgered table becomes one immudb-compatible
ledger entry with cryptographic proofs, in the same database file, with
unchanged SQL.

Wheels contain the prebuilt extension for macOS on Apple silicon (11 or
later) and Linux (x86_64, aarch64; glibc 2.28 or later). Other platforms:
build from source and pass the path.

```sh
pip install immu-sqlite
```

```python
import sqlite3
import immu_sqlite

db = sqlite3.connect("app.db", isolation_level=None)
immu_sqlite.load(db)  # sets PRAGMA synchronous = FULL and recursive_triggers = ON

db.execute("CREATE TABLE IF NOT EXISTS orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT")
db.execute("SELECT immu_init('appdb')")      # once per file
db.execute("SELECT immu_enable('orders')")   # once per table
db.execute("INSERT OR IGNORE INTO orders VALUES (1, 'acme', 120.0)")

print(db.execute("SELECT count(*) FROM immu_audit").fetchone())  # (0,): no tampering found
```

Your Python's `sqlite3` must support loadable extensions. python.org,
Homebrew, uv and most Linux builds do; macOS `/usr/bin/python3` does not.
`immu_sqlite.load(db, path)` or `$IMMU_SQLITE_EXT` loads a binary you built
yourself.

## More

Proofs, verification, schema changes, limits and performance:
https://github.com/codenotary/immu-sqlite. Licence: AGPL-3.0-only.
