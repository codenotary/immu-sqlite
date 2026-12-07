<!-- SPDX-License-Identifier: AGPL-3.0-only -->
# Corner Pharmacy: plain and ledgered tables in one SQLite file

An example of an application where only part of the data needs to be
verifiable. Each kind of record is stored where its requirement puts it,
all in one SQLite file (`app.db`), on one connection, in the same
transactions:

| Data | Requirement | Stored in |
| --- | --- | --- |
| Shelf stock, counter sales | None: changes all day, nobody needs a proof | plain SQLite tables |
| Prescriptions | Tamper-evident; prove the current fill count | immu-sqlite, `versioned` |
| Dispensing records | Never changed; prove any record to an inspector | immu-sqlite, `append_only` |

Controlled drugs (CD) take the same path. Their dispenses are in the
append-only dispensing log, so that log is the controlled-drug register:
each entry can be proven to an inspector, and none can be changed or
deleted without `immu_audit` finding it.

The page is split in two:
- **Left:** the pharmacy app (prescriptions, dispensing log, counter and shelf, inspector).
- **Right**, with a **Live / List** switch:
  - **Live** (default) animates each call on a map of where it goes (app, SQLite, immu-sqlite, inspector), labelled with the time the server measured.
    - The ledger's transactions appear as a chain: id, Alh and what the app did.
    - The inspector's state shows as verified, not verified, or tamper detected.
    - **tamper with the file** edits `app.db` from a second connection without the extension, the way anyone with file access could: it drops the triggers, changes a prescription's `fills_left` to 99, then puts the triggers back. After that, **Prove current** fails, and **run immu_audit** marks the transaction red, naming the row and column. **restore the file** puts the old value back.
    - **Counters** (below the engine tiles): the pharmacy's two counters, with a lamp while the counter is in a transaction, customers served and average database time per customer. After a rush, customers per second.
    - The engine tiles show commits per second over the last 5 s, besides calls and median time.
    - **rush: 200 customers** runs a rush from the live view (see below), 10 customers per transaction.
  - **List** shows every call with its exact Node.js code and the time of each statement.
  - A **Benchmark** tab runs reads, writes and proofs on a plain and a ledgered table.

**How it works** (header button) opens `docs/how-it-works.svg` in a modal:
the write path through SQLite, the triggers and the shadow tables, and where
proofs go. The server serves the file from `docs/`, so there is one copy.
Opening it pauses a running day.

## Simulate a day: one pharmacy, two counters

**☀ Simulate a day** (in the header, or in the live view) opens a scene of
the pharmacy. It has **two counters**, and each counter is its own database
writer: its own SQLite connection to `app.db`, extension loaded, in its own
worker thread (`counter.mjs`).

Comic customers arrive from 08:00 to 20:00 on a simulated clock (12 hours
in 2 minutes at 1×). There is one queue; a free counter calls the next
customer.
- Quiet hours: about one customer every 3.2 s at 1×.
- Two peaks, 11:00–13:30 and 16:30–18:30: about one every 1.5 s.
- Counter 1 is always open. Counter 2 opens when 3 customers are waiting,
  and closes when nobody is. The stats show how long it was open.

Each customer is one real visit:
- counter sales;
- refills;
- new prescriptions, ordinary and controlled;
- a morning delivery;
- an inspector at 11:30 and an auditor at 16:30 (proofs, not writes; they
  run on the app's own connection).

How a visit runs:
1. The server plans it (`POST /api/visit`): product, patient, quantities
   and the new rows' ids. It keeps its own model of stock and fills, so
   every planned visit is valid in whatever order the two counters serve
   them.
2. When a counter takes the customer, it serves that visit on its own
   writer (`POST /api/serve`).
3. The customer stands at the counter for that counter's measured database
   time × 60. The chip on the counter shows the real value. Walking and
   talking take fixed times.

**Lunch rush at 12:30:** 200 customers arrive at once. The clock stops,
both counters open and serve them in real time (`POST /api/rush`), not
scaled. Each counter serves up to 10 waiting customers per transaction
(group commit, `batch: 10`; see "Rushes"). The day's own customers stay one
per transaction. A card shows progress and customers per second, and the
live view shows the same.

The header button pauses and resumes the day; speed is 1×, 2× or 4×.

One day at 4× on 16 Nov 2026 (Apple M4 Max, macOS, Node 24.15, local disk,
load average about 2.5 from other jobs): 53 customers, 28 dispenses (9
controlled), 2 proof visits, 358 ms of database time (6.7 ms per customer),
counter 2 open 3 h 51, closed 20:16, and the rush took 0.16 s. `immu_audit`
reported 0 findings afterwards.

## Rushes

`POST /api/rush` serves n customers (default 200, the usual mix of sales,
refills, new and controlled prescriptions) as fast as the database allows:
- **Durable.** Every counter uses `synchronous = FULL`, WAL and, on macOS,
  `fullfsync`, as the app does. No delay is added; times are measured
  around each database call in the counter's worker.
- **Two writers.** Each counter opens its transaction with
  `BEGIN IMMEDIATE` and waits for the write lock (`busy_timeout`).
  `counters: 1` serves with one counter, to measure what the second adds.
- **Group commit.** `batch: k` lets each counter take up to k waiting
  customers and serve them in one SQLite transaction, which is one
  immudb-format transaction. A new prescription and its dispense go into
  that same transaction. A customer then waits for its batch, and a batch
  commits or fails as a whole.
- **Not timed:** before a rush, stock is topped up so it does not run out.

Medians of three 200-customer rushes per cell, 16 Nov 2026, same machine
and load as the day above. Every rush finished without errors, and
`immu_audit` reported 0 findings afterwards.

| Customers per transaction | 1 counter | 2 counters |
| ---: | ---: | ---: |
| 1 | 1.48 s (135/s) | 1.53 s (131/s) |
| 10 | 0.145 s (1,380/s) | 0.177 s (1,130/s) |
| 25 | 0.070 s (2,860/s) | 0.072 s (2,780/s) |

- **The second counter does not add throughput.** SQLite lets one
  transaction write to a file at a time, and each commit waits for the
  disk, so the two counters take turns.
- **The disk is the limit.** At one customer per transaction, a rush makes
  about 260 durable commits (a new prescription and its dispense are two),
  about 5.7 ms each. On macOS every commit's `F_FULLFSYNC` flushes the
  drive's cache, so commits are bounded by how many flushes per second the
  disk can do; a second writer cannot add flushes. A durable one-row commit
  alone takes about 4.3 ms (`docs/bench-results.md`).
- **Group commit is what helps:** fewer commits per customer. At 25 per
  transaction a rush is 8 commits, so those cells are short and noisy.

Earlier measurements, taken when this example also wrote a controlled-drug
register to an immudb server (see the git history of this README), found
no clear difference from a separate checkpointer (`CHECKPOINT_MS=1000`), a
writer queue (`WRITER_QUEUE=1`) or turning off the current-value index
(`IMMU_INDEX=0`) at one customer per transaction; the commit's flush hides
them. Turning off the index saved 10–25% at 10 per transaction. These were
not re-measured for this version.

## Run it

```sh
make example          # builds build/dist/immu.dylib (or .so) if needed
```

or, once it is built:

```sh
examples/pharmacy/run.sh            # keeps data in build/example-pharmacy/
examples/pharmacy/run.sh --reset    # starts from the seed data
```

Open http://127.0.0.1:5180.

**From another computer on your network:**
`examples/pharmacy/run.sh --lan` (or `make example LAN=1`) serves the web UI
on all interfaces and prints the LAN addresses. The Node server is the
middleware between the browser and the database:
- the SQLite file is opened only by this process;
- a guard admits private-network clients only (127/8, 10/8, 172.16/12,
  192.168/16, link-local, IPv6 ULA) and logs each new client.
- It has no login. Use it on a trusted network: anyone there can write
  data and run the tamper demo.
- macOS may ask once whether to accept incoming connections for `node`.

**Watch the database live:** `examples/pharmacy/run.sh --monitor` also
starts immu-monitor on http://127.0.0.1:7070 (`monitor/README.md`), watching
`app.db`, and turns on the probe (`IMMU_MONITOR=1`) on the app's connection,
the two counters and the checkpointer. The map then shows transactions,
lock wait, commit time, the WAL and the ledger while the day or a rush
runs. The probe adds a few microseconds per statement, so it is off for the
measurements in this README.
- In a test run (200 customers, one per transaction, `CHECKPOINT_MS=1000`,
  16 Nov 2026), it showed the lock wait at p50 0 ms and p99 676 ms: SQLite's
  busy-handler back-off between the two counters (P6-2, finding 1), which
  `WRITER_QUEUE=1` replaces with a queue.

Requirements:
- Node 22.13 or later (`node:sqlite`). Run here with Node 24.15, which bundles SQLite 3.51.3.
- No npm packages, no other server.

## What happens on a dispense

**One SQLite transaction**, on one connection, covering:
- stock (plain table);
- the dispensing record and the prescription's fill count (ledgered);
- a label for the live view's chain (plain table `ledger_notes`).

It commits or rolls back as a whole, and the ledgered part becomes exactly
one immudb-format transaction. A counter runs the same transaction on its
own connection.

## Proofs

The inspector keeps one trusted state and moves it forward with every proof (consistency proofs):
- **Prove** (dispensing log): `immu_verifiable_sql_get` and then `immu_verify_sql_entry`, checked against the row the inspector expects.
- **Prove current** (prescriptions): `immu_verifiable_latest` and then `immu_verify_latest` with `IMMU_REQUIRE_PROOF`. The fill count is proven to be the latest value; this needs the current-value index (`immu_init('pharmacy', '{"index": true}')`).
- **Inspector → Run immu_audit:** the whole file.

## One benchmark run

The **Benchmark** tab, 200 operations per test, run on 16 Nov 2026:
- Machine: macOS arm64 (Apple M4 Max), Node 24.15.0, SQLite 3.51.3 (Node's own), immu-sqlite 0.1.0, load average about 2.3 from other jobs.
- Each figure is the median per call, measured in Node around the call.

| Workload | SQLite | immu-sqlite |
| --- | ---: | ---: |
| Write: one durable single-row commit | 4.27 ms | 5.13 ms |
| Read: point read by key | 7.9 µs | 5.8 µs |
| Prove + verify a transaction | – | 37 µs |
| Prove + verify a row | – | 78 µs |

How to read it:
- **Writes are durable.** On macOS the app sets `PRAGMA fullfsync = ON`. Without it, SQLite's `fsync` does not reach the disk and its writes look about 100× faster.
- **Reads do not touch the ledger.** A ledgered table is an ordinary table; the difference between the two read figures is noise.
- **Proofs are local:** made and verified in the same process, no server.

The numbers are in line with the C benchmark in `docs/bench-results.md`. They are one run; re-run it in the app.

Not tested:
- Linux (`immu.so`) was not run.
- Dark mode was not viewed.
- Two browser tabs running a day at once were not tried.
- The day and the rushes were run on macOS only, with other jobs on the machine.

## Files

- `server.mjs`: the app, the trace of every call, the visit plan, the rush and the benchmark.
- `counter.mjs`: one counter, run as a worker thread: its own connection, the visit's transactions, traced; and the optional checkpointer.
- `public/`: the page (no build step); `live.js` draws the live view from the server's events, `day.js` the day.
- `run.sh`: starts the app (and, with `--monitor`, immu-monitor).

Labels in the chain come from a plain table, `ledger_notes`, written in the
same commit. After the first ledgered write, `max(tx_id)` in `_immu_tx` is
the open transaction's id.

Note on `node:sqlite`: it binds every JS number as REAL. The extension's functions take integer keys and transaction ids, so the app passes those as `BigInt` (`BigInt(id)`).
