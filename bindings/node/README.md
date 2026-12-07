<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# immu-sqlite

A SQLite extension that makes selected tables tamper-evident. Every
committed transaction on a ledgered table becomes one immudb-compatible
ledger entry with cryptographic proofs, in the same database file, with
unchanged SQL.

This package contains the prebuilt extension for macOS on Apple silicon
(11 or later) and Linux (x64, arm64; glibc 2.28 or later), a loader, and
`immu-monitor`. Other platforms: build from source and pass the path.

```sh
npm install immu-sqlite
```

```js
import { DatabaseSync } from "node:sqlite";
import { load } from "immu-sqlite";

const db = new DatabaseSync("app.db", { allowExtension: true });
load(db); // sets PRAGMA synchronous = FULL and recursive_triggers = ON

db.exec("CREATE TABLE IF NOT EXISTS orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT");
db.prepare("SELECT immu_init('appdb')").get();          // once per file
db.prepare("SELECT immu_enable('orders')").get();       // once per table
db.prepare("INSERT OR IGNORE INTO orders VALUES (1, 'acme', 120.0)").run();

console.log(db.prepare("SELECT count(*) AS n FROM immu_audit").get()); // n is 0: no tampering found
```

`node:sqlite` needs Node 22.13 or later. Any wrapper with
`loadExtension(path)` works (better-sqlite3, Bun with
`Database.setCustomSQLite` on macOS). `load(db, path)` or
`$IMMU_SQLITE_EXT` loads a binary you built yourself.

## Watch it live

```sh
npx immu-monitor --db app.db       # http://127.0.0.1:7070
```

Add `monitor(db)` from `immu-sqlite/monitor` to each connection to see lock
wait, commit time and settings from inside the app.

## More

Proofs, verification, schema changes, limits and performance:
https://github.com/codenotary/immu-sqlite. Licence: AGPL-3.0-only.
