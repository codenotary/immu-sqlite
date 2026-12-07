<!-- SPDX-License-Identifier: AGPL-3.0-only -->

# immu-monitor

A live flow map of one SQLite or immu-sqlite database while your app runs,
for troubleshooting SQLite and the extension. It shows the path of a write
from the application, through transactions and the WAL, to the database
file and the extension's ledger, and it flags the settings and states that
`docs/operating-notes.md` warns about. immudb servers (replicas, the CD
register) are out of scope: they get their own monitor.

The page is dark by default (`?theme=light`, `?theme=auto`). A mascot shows
the overall mood (chill, uneasy, on fire, asleep) and says the most
important finding in one sentence. Particles flow along the pipes at the
current rates. The **Troubleshooting** cards list every finding with what
it means and the fix.

SQLite has no server to ask for statistics, so the monitor has two
sources:

| Source | What it sees | Needs |
| --- | --- | --- |
| **The file**, read by the monitor | Database and WAL size, WAL in use against the 64 MiB bound, frames waiting for a checkpoint, checkpoints and WAL restarts (from the `-shm` header), and for a ledger: ledger transactions, entries and bytes per second, the index, the last signed state, frozen, and the extension's own `immu_check` findings (every 10 s, when the monitor finds the extension) | Nothing in the app |
| **The probe**, inside the app | Per connection: reads, writes, rows, commits, rollbacks, lock wait (`BEGIN`), commit time, transaction time, checkpoints the app runs, `SQLITE_BUSY` errors, the longest open transaction, and the connection's settings | Two lines in the app |

Without the probe the map shows the file side only.

## Start it

```bash
node monitor/immu-monitor.mjs --db path/to/app.sqlite
```

Open http://127.0.0.1:7070/. The options:

| Option | Default | Meaning |
| --- | --- | --- |
| `--port` | 7070 | Dashboard and `GET /api/flow` (the snapshot, JSON) |
| `--udp` | 7071 | Where probes send (localhost only) |
| `--host` | 127.0.0.1 | Dashboard address; set `0.0.0.0` to reach it from the network |
| `--wal-bound-mib` | 64 | The WAL bound of the operating notes |
| `--ext` | `$IMMU_SQLITE_EXT` or `build/dist/immu.*` | The extension, loaded on the monitor's read-only connection to run `immu_check` |
| `--demo` | | Synthetic data and "poke it" buttons (lock pile-up, checkpoints in commits, WAL runaway, busy storm, frozen ledger), no database needed |

`?theme=light` or `?theme=dark` forces a theme; `?api=URL` reads the
snapshot from another monitor.

Node 22.13 or later (`node:sqlite`). The monitor does not need the
extension: it reads the shadow tables directly.

## Add the probe to your app

```js
import { DatabaseSync } from "node:sqlite";
import { load } from "immu-sqlite";
import { monitor } from "immu-sqlite/monitor";

const db = new DatabaseSync("app.sqlite", { allowExtension: true });
load(db);
monitor(db, { name: "api" });  // once per connection; name shows in the table
```

`monitor()` wraps the connection's `exec()` and `prepare()`. Once a second
it sends one UDP datagram to `127.0.0.1:7071` (`IMMU_MONITOR_HOST`,
`IMMU_MONITOR_PORT` or the `host` and `port` options) and never waits for
an answer. If the monitor is not running, the datagram is dropped and the
app carries on unchanged. `monitor(db).stop()` unwraps the connection.

What it does not do: it writes nothing to the database, holds no read
transaction, and changes no setting. It reads the connection's pragmas at
start and every 30 s to report them. The cost is two `performance.now()`
calls and a regular expression per statement.

Statements are classified by their first keyword: `BEGIN` (its time is the
lock wait), `COMMIT`/`END`, `ROLLBACK`, writes, reads, `PRAGMA
wal_checkpoint`, and publication calls (`immu_verifiable_*`, `immu_state`).
A write outside a transaction counts as one autocommit transaction.

Works with `node:sqlite`; better-sqlite3 should work (same method names) but
is untested. There is no Python probe yet.

## Try it

```bash
node monitor/demo-load.mjs --db /tmp/demo.sqlite --writers 4 --rate 20 --setup default
node monitor/immu-monitor.mjs --db /tmp/demo.sqlite
```

`--setup default` leaves SQLite's automatic checkpoints in the writers'
commits, and the monitor warns about it. `--setup note` applies the
operating notes: no auto-checkpoint on the writers, a separate checkpointer
(PASSIVE every second, RESTART above 64 MiB of WAL) and `temp_store =
MEMORY`. `--plain` runs the same load on plain SQLite.

## What the map shows

- **Application:** connections with a probe, how many of them write,
  statements and rows per second, read and write p99, `synchronous`.
- **Transactions:** commits, autocommit writes, rollbacks, lock wait p50
  and p99, commit p50 and p99, transaction duration, `SQLITE_BUSY`, the
  longest open transaction.
- **WAL:** bytes written and checkpointed per second, the WAL in use against
  the bound (the bar), frames waiting, the file on disk, restarts, the
  app's checkpoints, `wal_autocheckpoint`.
- **Database file:** size, page size, growth, pages.
- **Ledger (extension):** head transaction, transactions, entries and bytes
  per second, tables, last signed state; the index, `immu_check` and the
  freeze guard.
- **WAL pages written per commit:** the write amplification; the
  current-value index adds about five pages per changed row.

Passive checkpoints copy frames to the database but never reset the WAL
while writes continue, so the WAL in use grows even when few frames wait.
That is why the bound applies to the WAL in use: above it the checkpointer
runs `RESTART`, and the KPI shows a sawtooth.

Health rules (levels: info, warn, crit) follow `docs/operating-notes.md`:
`synchronous` below `FULL` on a ledger, several writers with automatic
checkpoints, the WAL above the bound, no checkpoint for 30 s while frames
wait, lock wait p99 above 100 ms or 1 s, `SQLITE_BUSY` errors, a
transaction open for more than 5 s, the index on with statement journals on
disk, a frozen ledger, and every `immu_check` finding. `immu_check` runs on
the monitor's own connection, so the connection settings it reports are the
monitor's; the probe reports the app's.

## Not covered yet

- **Page-cache hits and misses.** `node:sqlite` does not expose
  `sqlite3_db_status`. A read-only `immu_stats()` SQL function in the
  extension would give every language these counters with one query
  (plan-changes 46, awaiting the owner).
- A Python probe, and history beyond the last 120 seconds.
- Several database files in one monitor: run one monitor per file, each
  with its own `--port` and `--udp`.
