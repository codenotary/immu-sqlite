/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * soakd: soak workload driver for phase 6 (docs/phase6-soak.md, sections 1, 2,
 * 3 (the restart it needs), 4 and 10). Runs one workload profile on N
 * connections and writes the oracle log and the metrics. The supervisor,
 * immu-ship, the Go oracle checker, the external verifier and metrics.py are
 * separate pieces.
 *
 * Build (make soak-build, from the repository root):
 *
 *   cc -std=c99 -O2 -g -Wall -Wextra -Werror -DSQLITE_CORE -Isrc \
 *      -Ibuild/sqlite-amalgamation-3540100 src/immu.c src/immu_verify.c \
 *      bench/soak/soakd.c build/soak/sqlite3-mt.o -lpthread -o build/soak/soakd
 *
 * The SQLite object is built with SQLITE_THREADSAFE=1 (see the Makefile):
 * build/sqlite3.o is THREADSAFE=0 and must not be shared by threads.
 *
 * Run:
 *
 *   build/soak/soakd -dir DIR -profile PROFILE -duration SECONDS
 *       [-writers N] [-readers N] [-publishers N] [-rate TX_PER_SEC_PER_WRITER]
 *       [-journal wal|delete] [-index 0|1] [-fullfsync 0|1]
 *       [-schema-every SECONDS] [-plain] [-resume] [-seed N]
 *
 * PROFILE is one of:
 *   oltp      4 writers, 2 readers (defaults). The mix of section 2.
 *   mixed-16  16 writers, 4 readers, 8 publishers (defaults). The oltp mix
 *             and, on top of it, 2% INSERT OR REPLACE that collides on the
 *             UNIQUE column of coupons, 3% explicit ROLLBACK, and 5%
 *             transactions with a savepoint whose rows are undone by
 *             ROLLBACK TO. Publishers loop over immu_state, immu_verifiable_tx
 *             and immu_verifiable_latest with a 5 ms pause (immu mode only).
 *   bulk      1 writer. 1,000-entry transactions, and every 50th transaction an
 *             over-limit attempt of 1,025 entries that must fail with an
 *             "immu:" error (counted as expected_refusals). An over-limit
 *             transaction that commits stops the run with exit code 2.
 *   schema    1 writer running the oltp mix at 10 tx/s unless -rate is given.
 *             Every -schema-every seconds (default 3600) a background thread
 *             runs one immu_alter on ledger_aux (a non-hot ledgered table,
 *             cycling add, rename and drop of one column) and one immu_enable
 *             of a new table bf_<n> with {"backfill":"chunked"} holding 50,000
 *             plain rows before it is enabled, followed by immu_backfill in
 *             autocommit until it returns 0. Immu mode only.
 *
 * Files. immu mode (default) writes DIR/immu.db, DIR/oracle-<writer>.jsonl,
 * DIR/metrics.jsonl, DIR/errors.log and, for schema, DIR/schema-events.jsonl.
 * -plain runs the same SQL on plain SQLite (no immu_* calls, no oracle, no
 * publishers) and writes DIR/plain.db, DIR/plain-metrics.jsonl and
 * DIR/plain-errors.log, so both runs can share a directory. bulk and schema
 * need immu mode. A fresh run refuses to start if its database file already
 * exists. Choices come from a seeded PRNG per thread and from committed state
 * only, so a plain and an immu run with the same -seed make the same choices.
 *
 * -index 0|1 (default 1): immu_init('soak', '{"index": true}') when 1, and
 * immu_init('soak') when 0. -fullfsync 0|1 (default 1) sets PRAGMA fullfsync
 * and PRAGMA checkpoint_fullfsync to that value.
 *
 * -resume continues a run in an existing database (immu.db, or plain.db with
 * -plain). Without -resume an existing database is refused; with -resume a
 * missing one is refused. Before any thread starts, each writer w:
 *   - takes its key counter, per table, from max(id) of its own range
 *     [(w+1)<<40, (w+2)<<40) in the database, not from its oracle file, because
 *     the last commit before a crash may have no oracle line;
 *   - rebuilds its live row lists (orders, order_lines, coupons) from the same
 *     range, which the planner uses for updates, deletes and replaces;
 *   - takes its oracle seq from the last complete line of oracle-<w>.jsonl. A
 *     last line with no terminating newline (a line cut by the crash) is
 *     ignored and truncated away before appending, and reported on stderr.
 * Metrics and error logs are appended to. immu mode checks, with
 * immu_init('soak') (same option as this run), that the file is the same
 * ledger; an index mismatch fails there. Without an index option the call
 * accepts either file, as the extension does.
 *
 * Oracle line, one per committed transaction that changed a ledgered table.
 * It is written after COMMIT returned SQLITE_OK, fflushed, and fsynced every
 * 100 lines and at exit:
 *
 *   {"conn":W,"seq":N,"t":UNIX_NS,"ops":[["orders",PK,"i","HEX"],...]}
 *
 * op is i (insert), u (update), d (delete) or p (proof; never logged). seq counts
 * the lines of writer W from 1 and continues across -resume. HEX is SHA-256
 * (immu_sha256) of the row as RETURNING reported it after the statement (for
 * d, the deleted row). The row is rendered column by column in declaration
 * order, one field per column:
 *   integer   "i" decimal ";"
 *   real      "r" 16 lower-case hex digits of the IEEE-754 bits ";"
 *   text      "t" byte length ":" bytes
 *   blob      "b" byte length ":" bytes
 *   NULL      "n;"
 * The table names are orders, order_lines, events and coupons. A transaction
 * that changes only plain tables has no immudb transaction and no oracle line.
 * A transaction rolled back by ROLLBACK, or the part of one undone by ROLLBACK TO,
 * writes no oracle op: the ops are kept per savepoint and cut back on
 * ROLLBACK TO.
 *
 * Oracle checker, how it tells apart the immudb transactions that have no
 * oracle line:
 *   - Catalog-only transactions (immu_init, immu_enable and immu_alter; the
 *     enables and the alter of schema) hold only catalog entries, whose keys
 *     are under the CTL. prefix. The checker skips them.
 *   - Backfill transactions (immu_backfill on the schema profile's bf_<n>
 *     tables) hold only entries of one table named bf_<n>. No writer ever
 *     changes that table after its enable, so the checker classifies them by
 *     table, between the chunked enable and the last backfill call. They have
 *     no oracle line; their rows were written by soakd as plain rows before the
 *     enable, and schema-events.jsonl gives the enable and backfill times.
 *   - Every other immudb transaction touches the keys of exactly one writer
 *     (writer w owns (w+1)<<40 | n in every table, including coupons). It must
 *     match one oracle line, except the last one before a restart of soakd.
 *   The checker also needs the schema events and the table names, which
 *   schema-events.jsonl (below) and the table names above give.
 *
 * schema-events.jsonl (schema profile): one line each for the alter ("alter",
 * n = its tx id), the enable ("enable", n = its tx id), and the end of each
 * backfill ("backfill_done", n = calls that returned without error):
 *   {"t":UNIX_NS,"event":"alter|enable|backfill_done","detail":...,"ms":N,"n":N}.
 *
 * Metrics line, every 10 s per connection and once at exit. Counts and
 * histograms cover that interval only; percentiles are null when n is 0:
 *   {"t":UNIX_NS,"conn":C,"role":"writer|reader|publisher|schema","tx":N,"rows":N,
 *    "busy":N,"errors":N,"rolled_back":N,"expected_refusals":N,
 *    "lat_us":{"insert":{"n":N,"p50":..,"p99":..,"p999":..,"max":..},...}}
 * The ops in lat_us are insert, update, delete, batch, multi, replace, read,
 * prove, state, prove_tx and prove_latest. prove is immu_verifiable_sql_get
 * from a reader; prove_tx and prove_latest are the publisher's
 * immu_verifiable_tx and immu_verifiable_latest on orders. rolled_back counts
 * explicit ROLLBACK transactions and ROLLBACK TO undos of committed
 * transactions. expected_refusals counts the bulk over-limit attempts that
 * failed as they must. Writers count committed transactions and rows written.
 * Readers and publishers count autocommit reads and rows returned. The schema
 * connection counts its calls (alter, enable and backfill chunks) as tx and
 * examined rows as rows. Latency of a writer transaction runs from its
 * scheduled start (open loop, no coordinated omission) and includes busy
 * retries. Without -rate the scheduled start is the moment the transaction is
 * planned.
 *
 * Concurrency. One connection per thread. Writer w owns the keys
 * (w+1) << 40 | n in each table, so writers never conflict logically.
 * Readers and publishers read only keys at or below a writer's published
 * high-water mark. Transactions use BEGIN IMMEDIATE and are retried on
 * SQLITE_BUSY and SQLITE_LOCKED; these are counted as busy, not as errors.
 * Other SQLite errors are counted and logged to errors.log, and the run
 * continues. SQLITE_CORRUPT and messages starting with "immu:" stop the run
 * with exit code 2, except the expected bulk refusals. SIGTERM and SIGINT stop
 * the run cleanly with exit code 0.
 *
 * Readers pause 1 ms between point reads and publishers 5 ms between rounds
 * (fixed, not part of the spec). After an error a writer naps 10 ms before its
 * next transaction, so a deterministic failure does not flood errors.log.
 *
 * Thread-safety of the flags: g_stop is a volatile sig_atomic_t set by the
 * signal handler and by threads on a fatal error; the other shared state is
 * behind a mutex. Resume state is loaded before any thread starts.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "sqlite3.h"
#include "immu.h"
#include "immu_verify.h"

#define MAX_WRITERS 64
#define MAX_READERS 64
#define MAX_PUBLISHERS 32
#define NLEDGER 4 /* ledgered tables: orders, order_lines, events, coupons */
#define NREAD 3   /* the tables readers read: the first three */
#define NSEQ 5    /* key sequences: the four ledgered tables, then sessions */
#define SEQ_SESSIONS 4
#define NOP 11
#define HIST_N 1800
#define ORACLE_FSYNC_EVERY 100
#define PROOF_EVERY 100
#define READER_PAUSE_NS 1000000LL
#define PUB_PAUSE_NS 5000000LL
#define ERROR_NAP_NS 10000000LL
#define METRICS_EVERY_NS 10000000000LL
#define SLICE_NS 50000000LL
#define PATH_LIMIT 800
#define KEY_SEQ_MASK ((1LL << 40) - 1) /* the sequence part of make_key() */
#define BULK_FULL 1000
#define BULK_OVER 1025
#define BULK_OVER_EVERY 50
#define BF_ROWS 50000
#define SCHEMA_RATE 10.0 /* default writer rate of the schema profile, tx/s */

/* Ledgered tables, in the order used by pub[][] and the oracle. */
enum { T_ORDERS, T_LINES, T_EVENTS, T_COUPONS };
static const char *const table_name[NLEDGER] = {"orders", "order_lines", "events", "coupons"};
/* Key sequences by slot: the ledgered tables, then sessions (plain). */
static const char *const seq_table[NSEQ] = {"orders", "order_lines", "events", "coupons", "sessions"};

enum { P_OLTP, P_MIXED, P_BULK, P_SCHEMA };
static const char *const prof_name[4] = {"oltp", "mixed-16", "bulk", "schema"};

/* Statements: writer statements first, then reader and publisher statements. */
enum {
  S_INS_ORDER,
  S_INS_LINE,
  S_INS_EVENT,
  S_UPD_ORDER,
  S_UPD_LINE,
  S_DEL_LINE,
  S_INS_SESSION,
  S_UPS_COUNTER,
  S_INS_COUPON,
  S_PEEK_COUPON,
  S_REPLACE_COUPON,
  S_NSTMT,
  R_READ_ORDERS = S_NSTMT,
  R_READ_LINES,
  R_READ_EVENTS,
  R_PROVE,
  R_STATE,
  R_HEAD,
  R_PROVE_TX,
  R_PROVE_LATEST,
  R_NSTMT
};

static const char *const stmt_sql[R_NSTMT] = {
    "INSERT INTO orders (id, customer, total, note) VALUES (?1, ?2, ?3, ?4) "
    "RETURNING id, customer, total, note",
    "INSERT INTO order_lines (id, order_id, sku, qty, price) VALUES (?1, ?2, ?3, ?4, ?5) "
    "RETURNING id, order_id, sku, qty, price",
    "INSERT INTO events (id, kind, payload, tx_no) VALUES (?1, ?2, ?3, ?4) "
    "RETURNING id, kind, payload, tx_no",
    "UPDATE orders SET total = ?2, note = ?3 WHERE id = ?1 "
    "RETURNING id, customer, total, note",
    "UPDATE order_lines SET qty = ?2, price = ?3 WHERE id = ?1 "
    "RETURNING id, order_id, sku, qty, price",
    "DELETE FROM order_lines WHERE id = ?1 RETURNING id, order_id, sku, qty, price",
    "INSERT INTO sessions (id, body, hits) VALUES (?1, ?2, ?3)",
    "INSERT INTO counters (id, n) VALUES (?1, 1) ON CONFLICT (id) DO UPDATE SET n = n + 1",
    "INSERT INTO coupons (id, code, amount) VALUES (?1, ?2, ?3) RETURNING id, code, amount",
    "SELECT id, code, amount FROM coupons WHERE code = ?1",
    "INSERT OR REPLACE INTO coupons (id, code, amount) VALUES (?1, ?2, ?3) "
    "RETURNING id, code, amount",
    "SELECT id, customer, total, note FROM orders WHERE id = ?1",
    "SELECT id, order_id, sku, qty, price FROM order_lines WHERE id = ?1",
    "SELECT id, kind, payload, tx_no FROM events WHERE id = ?1",
    "SELECT immu_verifiable_sql_get('orders', ?1, 0)",
    "SELECT immu_state('unsigned')",
    "SELECT immu_head()",
    "SELECT immu_verifiable_tx(?1, 0)",
    "SELECT immu_verifiable_latest('orders', ?1, 0)"};

/* Ledgered table of each writer statement (-1 = plain), oracle op, and the
 * number of RETURNING columns, which is the row as written. */
static const int stmt_table[S_NSTMT] = {T_ORDERS, T_LINES,  T_EVENTS,  T_ORDERS, T_LINES,
                                        T_LINES,  -1,       -1,        T_COUPONS, T_COUPONS,
                                        T_COUPONS};
static const char stmt_op[S_NSTMT] = {'i', 'i', 'i', 'u', 'u', 'd', 'p', 'p', 'i', 'd', 'i'};
static const int stmt_ncol[S_NSTMT] = {4, 5, 4, 4, 5, 5, 0, 0, 3, 3, 3};

/* Special steps of a transaction plan: not statements. */
#define X_SAVEPOINT (-1)
#define X_ROLLBACK_TO (-2)

/* Transaction kinds (also the latency op index for the six write kinds). */
enum { K_INSERT, K_UPDATE, K_DELETE, K_BATCH, K_MULTI, K_REPLACE };
enum {
  OP_INSERT,
  OP_UPDATE,
  OP_DELETE,
  OP_BATCH,
  OP_MULTI,
  OP_REPLACE,
  OP_READ,
  OP_PROVE,
  OP_STATE,
  OP_PROVE_TX,
  OP_PROVE_LATEST
};
static const char *const op_name[NOP] = {"insert",  "update", "delete",     "batch",       "multi",
                                         "replace", "read",   "prove",      "state",       "prove_tx",
                                         "prove_latest"};

/* Transaction flags of a plan. */
#define TXF_ROLLBACK 1         /* end with ROLLBACK instead of COMMIT */
#define TXF_EXPECT_REFUSAL 2   /* an over-limit attempt: must fail with "immu:" */

/* Plan slots of a multi-table transaction. */
enum { SL_ORDER, SL_LINE, SL_EVENT, SL_SESSION, SL_COUNTER, NSL };

enum { RES_OK, RES_BUSY, RES_ERROR, RES_ROLLED_BACK, RES_REFUSED };

/* ---- globals ---------------------------------------------------------------- */

static volatile sig_atomic_t g_stop;
static int g_immu = 1;
static int g_wal = 1;
static int g_fullfsync = 1;
static int g_index = 1;
/* Diagnostics for issue P6-2 (plan-changes 44, 45): -autockpt N sets
 * wal_autocheckpoint on every connection (-1 = SQLite's default), -checkpointer
 * MS runs PRAGMA wal_checkpoint(PASSIVE) every MS ms on its own connection,
 * -temp-store memory sets temp_store = MEMORY. Slow writer transactions
 * (over 100 ms from BEGIN to the end of COMMIT) are split into lock wait
 * (BEGIN IMMEDIATE), body (statements) and commit, summed in g_diag. */
static long g_autockpt = -1;
static long g_ckpt_ms = 0;
#define WAL_BOUND_BYTES (64LL * 1024 * 1024) /* operating note: RESTART above this */
static int g_temp_mem = 0;
static pthread_mutex_t g_diag_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
  uint64_t slow, all;
  int64_t begin_ns, body_ns, commit_ns, max_begin, max_body, max_commit;
  uint64_t ckpts, ckpt_restarts;
  int64_t ckpt_ns, ckpt_max;
} g_diag;
static int g_resume = 0;
static int g_profile = P_OLTP;
static int g_writers = 4;
static int g_readers = 2;
static int g_publishers = 0;
static int64_t g_rate_ns; /* 0 = as fast as possible */
static int64_t g_schema_every_ns = 3600LL * 1000000000LL;
static uint64_t g_seed = 1;
static char g_dbpath[PATH_LIMIT + 32];
static FILE *g_metrics;
static FILE *g_errors;
static FILE *g_schema_log;
static pthread_mutex_t g_io = PTHREAD_MUTEX_INITIALIZER;     /* files, g_exit_code */
static pthread_mutex_t g_pub_mu = PTHREAD_MUTEX_INITIALIZER; /* g_pub */
static int64_t g_pub[MAX_WRITERS][NLEDGER];                 /* committed high-water seqs */
static int g_exit_code;
static char g_dir[PATH_LIMIT + 1];

/* ---- small helpers ------------------------------------------------------------ */

typedef struct {
  char *p;
  size_t len;
  size_t cap;
} buf_t;

static void die(const char *fmt, ...) {
  va_list ap;
  fputs("soakd: ", stderr);
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  exit(1);
}

static void fail_run(int code, const char *fmt, ...) {
  va_list ap;
  pthread_mutex_lock(&g_io);
  fputs("soakd: ", stderr);
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  if (code > g_exit_code) g_exit_code = code;
  pthread_mutex_unlock(&g_io);
  g_stop = 1;
}

static void buf_reserve(buf_t *b, size_t extra) {
  if (b->len + extra + 1 > b->cap) {
    size_t nc = b->cap ? b->cap : 256;
    char *np;
    while (nc < b->len + extra + 1) nc *= 2;
    np = realloc(b->p, nc);
    if (!np) die("out of memory");
    b->p = np;
    b->cap = nc;
    b->p[b->len] = 0;
  }
}

static void buf_add(buf_t *b, const void *d, size_t n) {
  if (n == 0) {
    buf_reserve(b, 0);
    return;
  }
  buf_reserve(b, n);
  memcpy(b->p + b->len, d, n);
  b->len += n;
  b->p[b->len] = 0;
}

static void buf_fmt(buf_t *b, const char *fmt, ...) {
  va_list ap;
  int n;
  va_start(ap, fmt);
  n = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (n < 0) die("format error");
  buf_reserve(b, (size_t)n);
  va_start(ap, fmt);
  vsnprintf(b->p + b->len, (size_t)n + 1, fmt, ap);
  va_end(ap);
  b->len += (size_t)n;
}

static int64_t clock_ns(clockid_t id) {
  struct timespec ts;
  clock_gettime(id, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static int64_t mono_ns(void) { return clock_ns(CLOCK_MONOTONIC); }
static int64_t real_ns(void) { return clock_ns(CLOCK_REALTIME); }

static void nap_ns(int64_t ns) {
  struct timespec ts;
  if (ns <= 0) return;
  ts.tv_sec = (time_t)(ns / 1000000000LL);
  ts.tv_nsec = (long)(ns % 1000000000LL);
  nanosleep(&ts, NULL);
}

/* Sleeps until the monotonic time 'when'. Returns 1 if a stop was requested. */
static int wait_until(int64_t when) {
  for (;;) {
    int64_t left;
    if (g_stop) return 1;
    left = when - mono_ns();
    if (left <= 0) return 0;
    nap_ns(left < SLICE_NS ? left : SLICE_NS);
  }
}

/* splitmix64: small, seedable, the same on every machine. */
static uint64_t rng_next(uint64_t *s) {
  uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

/* Uniform-ish value in [0, n). n must be > 0. */
static uint64_t rnd(uint64_t *s, uint64_t n) { return rng_next(s) % n; }

static void letters(uint64_t *s, char *dst, int n) {
  int i;
  for (i = 0; i < n; i++) dst[i] = (char)('a' + (int)rnd(s, 26));
  dst[n] = 0;
}

static int64_t make_key(int w, int64_t seq) { return ((int64_t)(w + 1) << 40) | seq; }

static int is_busy_rc(int rc) { return (rc & 0xff) == SQLITE_BUSY || (rc & 0xff) == SQLITE_LOCKED; }

static void hash_hex(const char *p, size_t n, char out[65]) {
  static const char hx[] = "0123456789abcdef";
  uint8_t h[IMMU_HASH_SIZE];
  int i;
  immu_sha256(p, n, h);
  for (i = 0; i < IMMU_HASH_SIZE; i++) {
    out[2 * i] = hx[h[i] >> 4];
    out[2 * i + 1] = hx[h[i] & 15];
  }
  out[2 * IMMU_HASH_SIZE] = 0;
}

static void json_escape_fputs(FILE *f, const char *s) {
  const unsigned char *p = (const unsigned char *)s;
  for (; *p; p++) {
    if (*p == '"' || *p == '\\') {
      fputc('\\', f);
      fputc(*p, f);
    } else if (*p < 0x20) {
      fprintf(f, "\\u%04x", *p);
    } else {
      fputc(*p, f);
    }
  }
}

/* ---- log-linear histogram (two significant digits) ---------------------------- */

typedef struct {
  uint64_t n;
  uint64_t max;
  uint64_t c[HIST_N];
} hist_t;

/* Values below 100 get their own bucket. Above that, v = m * 10^k + r with
 * m in 10..99: bucket 100 + (k-1)*90 + (m-10). */
static int hist_index(uint64_t v) {
  uint64_t p = 1;
  int k = 0;
  if (v < 100) return (int)v;
  while (v / p >= 100) {
    p *= 10;
    k++;
  }
  return 100 + (k - 1) * 90 + (int)(v / p - 10);
}

static uint64_t hist_upper(int idx) {
  int r, k, m, i;
  uint64_t p = 1;
  if (idx < 100) return (uint64_t)idx;
  r = idx - 100;
  k = r / 90 + 1;
  m = r % 90 + 10;
  for (i = 0; i < k; i++) p *= 10;
  return (uint64_t)(m + 1) * p - 1;
}

static void hist_add(hist_t *h, uint64_t v) {
  h->c[hist_index(v)]++;
  h->n++;
  if (v > h->max) h->max = v;
}

static uint64_t hist_pct(const hist_t *h, double q) {
  double want = q * (double)h->n;
  uint64_t rank = (uint64_t)want, acc = 0;
  int i;
  if ((double)rank < want) rank++;
  if (rank < 1) rank = 1;
  for (i = 0; i < HIST_N; i++) {
    acc += h->c[i];
    if (acc >= rank) {
      uint64_t v = hist_upper(i);
      return v < h->max ? v : h->max;
    }
  }
  return h->max;
}

/* ---- connections and counters -------------------------------------------------- */

typedef struct {
  uint64_t tx, rows, busy, errors, rolled_back, refusals;
} cnt_t;

typedef struct {
  int id;
  const char *role;
  sqlite3 *db;
  sqlite3_stmt *st[R_NSTMT];
  cnt_t iv;    /* since the last metrics line */
  cnt_t tot;   /* whole run, for the summary */
  hist_t *lat; /* NOP histograms, since the last metrics line */
  int64_t next_emit;
  buf_t ob;   /* the ops of the current transaction, comma-separated */
  buf_t line; /* one oracle line */
  buf_t row;  /* the rendered row being hashed */
  int ops_in_tx;
} conn_t;

static conn_t *conn_new(int id, const char *role) {
  conn_t *c = calloc(1, sizeof *c);
  if (!c) die("out of memory");
  c->id = id;
  c->role = role;
  c->lat = calloc(NOP, sizeof(hist_t));
  if (!c->lat) die("out of memory");
  c->next_emit = mono_ns() + METRICS_EVERY_NS;
  buf_reserve(&c->ob, 0);
  buf_reserve(&c->line, 0);
  buf_reserve(&c->row, 0);
  return c;
}

static void conn_error(conn_t *c, const char *where, int rc, const char *msg) {
  int code = rc & 0xff;
  if (!msg) msg = "(no message)";
  if (code == SQLITE_BUSY || code == SQLITE_LOCKED) {
    c->iv.busy++;
    c->tot.busy++;
    return;
  }
  c->iv.errors++;
  c->tot.errors++;
  pthread_mutex_lock(&g_io);
  fprintf(g_errors, "{\"t\":%lld,\"conn\":%d,\"where\":\"%s\",\"rc\":%d,\"msg\":\"", (long long)real_ns(),
          c->id, where, rc);
  json_escape_fputs(g_errors, msg);
  fputs("\"}\n", g_errors);
  fflush(g_errors);
  if (code == SQLITE_CORRUPT || strncmp(msg, "immu:", 5) == 0) {
    if (g_exit_code < 2) g_exit_code = 2;
    g_stop = 1;
  }
  pthread_mutex_unlock(&g_io);
}

static void put_q(const hist_t *h, const char *key, double q) {
  fprintf(g_metrics, ",\"%s\":", key);
  if (!h->n)
    fputs("null", g_metrics);
  else
    fprintf(g_metrics, "%llu", (unsigned long long)hist_pct(h, q));
}

/* Writes one metrics line for the connection and starts a new interval. */
static void emit_metrics(conn_t *c) {
  int op;
  pthread_mutex_lock(&g_io);
  fprintf(g_metrics,
          "{\"t\":%lld,\"conn\":%d,\"role\":\"%s\",\"tx\":%llu,\"rows\":%llu,\"busy\":%llu,"
          "\"errors\":%llu,\"rolled_back\":%llu,\"expected_refusals\":%llu,\"lat_us\":{",
          (long long)real_ns(), c->id, c->role, (unsigned long long)c->iv.tx, (unsigned long long)c->iv.rows,
          (unsigned long long)c->iv.busy, (unsigned long long)c->iv.errors,
          (unsigned long long)c->iv.rolled_back, (unsigned long long)c->iv.refusals);
  for (op = 0; op < NOP; op++) {
    const hist_t *h = &c->lat[op];
    fprintf(g_metrics, "%s\"%s\":{\"n\":%llu", op ? "," : "", op_name[op], (unsigned long long)h->n);
    put_q(h, "p50", 0.50);
    put_q(h, "p99", 0.99);
    put_q(h, "p999", 0.999);
    if (h->n)
      fprintf(g_metrics, ",\"max\":%llu}", (unsigned long long)h->max);
    else
      fputs(",\"max\":null}", g_metrics);
  }
  fputs("}}\n", g_metrics);
  fflush(g_metrics);
  pthread_mutex_unlock(&g_io);
  memset(&c->iv, 0, sizeof c->iv);
  memset(c->lat, 0, NOP * sizeof(hist_t));
}

static void maybe_emit(conn_t *c) {
  int64_t now = mono_ns();
  if (now < c->next_emit) return;
  emit_metrics(c);
  c->next_emit = now + METRICS_EVERY_NS;
}

static void count_op(conn_t *c, uint64_t rows) {
  c->iv.tx++;
  c->iv.rows += rows;
  c->tot.tx++;
  c->tot.rows += rows;
}

/* ---- SQL setup ----------------------------------------------------------------- */

static int exec_sql(sqlite3 *db, const char *sql) {
  char *e = NULL;
  int rc = sqlite3_exec(db, sql, NULL, NULL, &e);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "soakd: %s: %s\n", sql, e ? e : sqlite3_errmsg(db));
    sqlite3_free(e);
  }
  return rc;
}

static long long one_int(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st = NULL;
  long long v;
  if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) die("%s: %s", sql, sqlite3_errmsg(db));
  if (sqlite3_step(st) != SQLITE_ROW) die("%s: no row: %s", sql, sqlite3_errmsg(db));
  v = (long long)sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return v;
}

/* Journal mode, synchronous, busy timeout and the pragmas the workload relies
 * on. immu_register() already sets synchronous and recursive_triggers; they are
 * set again here so the twin and the immu run have the same settings. */
static int apply_pragmas(sqlite3 *db) {
  sqlite3_stmt *st = NULL;
  const char *mode;
  char sql[80];
  char pragmas[160];
  if (exec_sql(db, "PRAGMA busy_timeout = 10000") != SQLITE_OK) return -1;
  snprintf(sql, sizeof sql, "PRAGMA journal_mode = %s", g_wal ? "WAL" : "DELETE");
  if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK || sqlite3_step(st) != SQLITE_ROW) {
    fprintf(stderr, "soakd: %s: %s\n", sql, sqlite3_errmsg(db));
    sqlite3_finalize(st);
    return -1;
  }
  mode = (const char *)sqlite3_column_text(st, 0);
  if (!mode || strcmp(mode, g_wal ? "wal" : "delete") != 0) {
    fprintf(stderr, "soakd: journal_mode is %s, wanted %s\n", mode ? mode : "?", g_wal ? "wal" : "delete");
    sqlite3_finalize(st);
    return -1;
  }
  sqlite3_finalize(st);
  if (exec_sql(db, "PRAGMA synchronous = FULL") != SQLITE_OK) return -1;
  if (one_int(db, "PRAGMA synchronous") != 2) {
    fprintf(stderr, "soakd: synchronous is not FULL\n");
    return -1;
  }
  snprintf(pragmas, sizeof pragmas,
           "PRAGMA foreign_keys = ON; PRAGMA recursive_triggers = ON; "
           "PRAGMA fullfsync = %d; PRAGMA checkpoint_fullfsync = %d",
           g_fullfsync, g_fullfsync);
  if (exec_sql(db, pragmas) != SQLITE_OK) return -1;
  if (g_autockpt >= 0) {
    snprintf(pragmas, sizeof pragmas, "PRAGMA wal_autocheckpoint = %ld", g_autockpt);
    if (exec_sql(db, pragmas) != SQLITE_OK) return -1;
  }
  if (g_temp_mem && exec_sql(db, "PRAGMA temp_store = MEMORY") != SQLITE_OK) return -1;
  return 0;
}

static const char schema_sql[] =
    "CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT NOT NULL, "
    "  total REAL NOT NULL, note TEXT NOT NULL) STRICT;"
    "CREATE TABLE order_lines (id INTEGER PRIMARY KEY, "
    "  order_id INTEGER NOT NULL REFERENCES orders(id), sku TEXT NOT NULL, "
    "  qty INTEGER NOT NULL, price REAL NOT NULL) STRICT;"
    "CREATE TABLE events (id INTEGER PRIMARY KEY, kind TEXT NOT NULL, "
    "  payload BLOB NOT NULL, tx_no INTEGER NOT NULL) STRICT;"
    "CREATE TABLE sessions (id INTEGER PRIMARY KEY, body TEXT NOT NULL, "
    "  hits INTEGER NOT NULL) STRICT;"
    "CREATE TABLE counters (id INTEGER PRIMARY KEY, n INTEGER NOT NULL) STRICT;";

static const char coupons_sql[] =
    "CREATE TABLE coupons (id INTEGER PRIMARY KEY, code TEXT NOT NULL UNIQUE, "
    "  amount REAL NOT NULL) STRICT;";

static const char ledger_aux_sql[] =
    "CREATE TABLE ledger_aux (id INTEGER PRIMARY KEY, label TEXT NOT NULL) STRICT;";

static const char *init_sql(void) {
  return g_index ? "SELECT immu_init('soak', '{\"index\": true}')" : "SELECT immu_init('soak')";
}

/* Creates the schema and, in immu mode, the ledger, before any thread starts. */
static void create_schema(void) {
  sqlite3 *db = NULL;
  if (sqlite3_open_v2(g_dbpath, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK)
    die("cannot create %s", g_dbpath);
  if (g_immu && immu_register(db) != SQLITE_OK) die("immu_register: %s", sqlite3_errmsg(db));
  if (apply_pragmas(db) != 0) die("pragmas failed");
  if (exec_sql(db, schema_sql) != SQLITE_OK) die("schema failed");
  if (g_profile == P_MIXED && exec_sql(db, coupons_sql) != SQLITE_OK) die("coupons table failed");
  if (g_profile == P_SCHEMA && exec_sql(db, ledger_aux_sql) != SQLITE_OK) die("ledger_aux table failed");
  if (g_immu) {
    if (one_int(db, init_sql()) != 1) die("immu_init did not create the ledger");
    if (one_int(db, "SELECT immu_enable('orders', 'versioned')") <= 0) die("immu_enable(orders) failed");
    if (one_int(db, "SELECT immu_enable('order_lines', 'versioned')") <= 0) die("immu_enable(order_lines) failed");
    if (one_int(db, "SELECT immu_enable('events', 'append_only')") <= 0) die("immu_enable(events) failed");
    if (g_profile == P_MIXED && one_int(db, "SELECT immu_enable('coupons', 'versioned')") <= 0)
      die("immu_enable(coupons) failed");
    if (g_profile == P_SCHEMA) {
      if (one_int(db, "SELECT immu_enable('ledger_aux', 'versioned')") <= 0) die("immu_enable(ledger_aux) failed");
      if (exec_sql(db, "INSERT INTO ledger_aux (id, label) VALUES (1, 'static')") != SQLITE_OK)
        die("ledger_aux insert failed");
    }
  }
  sqlite3_close(db);
}

/* Opens the database with immu registered and the pragmas applied, no statements. */
static int open_plain_conn(conn_t *c) {
  int rc = sqlite3_open_v2(g_dbpath, &c->db, SQLITE_OPEN_READWRITE, NULL);
  if (rc != SQLITE_OK) {
    fail_run(1, "conn %d: cannot open %s", c->id, g_dbpath);
    return -1;
  }
  if (g_immu && immu_register(c->db) != SQLITE_OK) {
    fail_run(1, "conn %d: immu_register: %s", c->id, sqlite3_errmsg(c->db));
    return -1;
  }
  if (apply_pragmas(c->db) != 0) {
    fail_run(1, "conn %d: pragmas failed", c->id);
    return -1;
  }
  return 0;
}

static int stmt_wanted(int i) {
  if (i == S_INS_COUPON || i == S_PEEK_COUPON || i == S_REPLACE_COUPON) return g_profile == P_MIXED;
  return 1;
}

static int prepare_one(conn_t *c, int i) {
  int rc = sqlite3_prepare_v3(c->db, stmt_sql[i], -1, SQLITE_PREPARE_PERSISTENT, &c->st[i], NULL);
  if (rc != SQLITE_OK) {
    conn_error(c, "prepare", rc, sqlite3_errmsg(c->db));
    return -1;
  }
  return 0;
}

/* Opens a connection for a writer (reader == 0) or a reader or publisher (reader == 1). */
static int setup_conn(conn_t *c, int reader) {
  int i;
  if (open_plain_conn(c) != 0) return -1;
  if (!reader) {
    for (i = 0; i < S_NSTMT; i++) {
      if (!stmt_wanted(i)) continue;
      if (prepare_one(c, i) != 0) return -1;
    }
  } else {
    for (i = R_READ_ORDERS; i <= R_READ_EVENTS; i++)
      if (prepare_one(c, i) != 0) return -1;
    if (g_immu)
      for (i = R_PROVE; i < R_NSTMT; i++)
        if (prepare_one(c, i) != 0) return -1;
  }
  return 0;
}

static void close_conn(conn_t *c) {
  int i;
  for (i = 0; i < R_NSTMT; i++) {
    if (c->st[i]) sqlite3_finalize(c->st[i]);
    c->st[i] = NULL;
  }
  if (c->db) sqlite3_close(c->db);
  c->db = NULL;
}

/* ---- writer state and planning -------------------------------------------------- */

typedef struct {
  int stmt; /* a statement, or X_SAVEPOINT / X_ROLLBACK_TO */
  int undone;
  int64_t id;
  int64_t ref;  /* order_id for lines, tx_no for events, the code number for coupons */
  int64_t qty;  /* qty, hits, or the live-array index of a delete or replace */
  double real;  /* total, price or amount */
  int nb;       /* payload length */
  char t1[96];  /* customer, sku, kind, body */
  char t2[48];  /* note */
  unsigned char blob[32];
} step_t;

typedef struct {
  int64_t id;
  int64_t code; /* the coupon's code is "K" + code */
} cpn_t;

typedef struct {
  int idx;
  conn_t *c;
  uint64_t rng;
  int64_t seq[NSEQ];
  int64_t *orders;
  size_t n_orders, cap_orders;
  int64_t *lines;
  size_t n_lines, cap_lines;
  cpn_t *coupons;
  size_t n_coupons, cap_coupons;
  step_t *plan;
  size_t nsteps, cap_plan;
  int tx_flags;
  int sp_undos; /* ROLLBACK TO executed by the current attempt */
  uint64_t tx_no;
  FILE *oracle;
  uint64_t oracle_lines; /* seq of the last line written (continues across -resume) */
  uint64_t lines0;       /* oracle_lines when this run started */
  pthread_t th;
  int started;
} worker_t;

/* Readers, publishers. */
typedef struct {
  int idx;
  conn_t *c;
  uint64_t rng;
  pthread_t th;
  int started;
} aux_t;

static void push_id(int64_t **arr, size_t *n, size_t *cap, int64_t id) {
  if (*n == *cap) {
    size_t nc = *cap ? *cap * 2 : 1024;
    int64_t *na = realloc(*arr, nc * sizeof **arr);
    if (!na) die("out of memory");
    *arr = na;
    *cap = nc;
  }
  (*arr)[(*n)++] = id;
}

static void push_coupon(worker_t *wk, int64_t id, int64_t code) {
  cpn_t *a;
  if (wk->n_coupons == wk->cap_coupons) {
    size_t nc = wk->cap_coupons ? wk->cap_coupons * 2 : 1024;
    a = realloc(wk->coupons, nc * sizeof *a);
    if (!a) die("out of memory");
    wk->coupons = a;
    wk->cap_coupons = nc;
  }
  wk->coupons[wk->n_coupons].id = id;
  wk->coupons[wk->n_coupons].code = code;
  wk->n_coupons++;
}

/* Appends a step. The plan grows as needed, so pointers from add_step are valid
 * only until the next call. */
static step_t *add_step(worker_t *wk, int stmt) {
  step_t *s;
  if (wk->nsteps == wk->cap_plan) {
    size_t nc = wk->cap_plan ? wk->cap_plan * 2 : 128;
    step_t *np = realloc(wk->plan, nc * sizeof *np);
    if (!np) die("out of memory");
    wk->plan = np;
    wk->cap_plan = nc;
  }
  s = &wk->plan[wk->nsteps++];
  memset(s, 0, sizeof *s);
  s->stmt = stmt;
  return s;
}

static int64_t next_key(worker_t *wk, int t) {
  wk->seq[t]++;
  return make_key(wk->idx, wk->seq[t]);
}

static step_t *add_order(worker_t *wk) {
  char tmp[16];
  step_t *s = add_step(wk, S_INS_ORDER);
  s->id = next_key(wk, T_ORDERS);
  letters(&wk->rng, tmp, 8);
  snprintf(s->t1, sizeof s->t1, "cust-%s", tmp);
  s->real = (double)rnd(&wk->rng, 1000000) / 100.0;
  letters(&wk->rng, s->t2, (int)rnd(&wk->rng, 21));
  return s;
}

static step_t *add_line(worker_t *wk, int64_t parent) {
  step_t *s = add_step(wk, S_INS_LINE);
  s->id = next_key(wk, T_LINES);
  s->ref = parent;
  snprintf(s->t1, sizeof s->t1, "SKU-%04u", (unsigned)rnd(&wk->rng, 10000));
  s->qty = 1 + (int64_t)rnd(&wk->rng, 20);
  s->real = (double)rnd(&wk->rng, 100000) / 100.0;
  return s;
}

static step_t *add_event(worker_t *wk) {
  static const char *const kinds[5] = {"login", "order", "refund", "stock", "audit"};
  int i;
  step_t *s = add_step(wk, S_INS_EVENT);
  s->id = next_key(wk, T_EVENTS);
  strcpy(s->t1, kinds[rnd(&wk->rng, 5)]);
  s->nb = (int)rnd(&wk->rng, 32);
  for (i = 0; i < s->nb; i++) s->blob[i] = (unsigned char)rnd(&wk->rng, 256);
  s->ref = (int64_t)wk->tx_no;
  return s;
}

static step_t *add_session(worker_t *wk) {
  step_t *s = add_step(wk, S_INS_SESSION);
  wk->seq[SEQ_SESSIONS]++;
  s->id = make_key(wk->idx, wk->seq[SEQ_SESSIONS]);
  letters(&wk->rng, s->t1, 32 + (int)rnd(&wk->rng, 33));
  s->qty = 1;
  return s;
}

static step_t *add_counter(worker_t *wk) {
  step_t *s = add_step(wk, S_UPS_COUNTER);
  s->id = wk->idx + 1;
  return s;
}

/* A fresh coupon. Its code is "K" plus its key, so codes never repeat. */
static step_t *add_coupon(worker_t *wk) {
  step_t *s = add_step(wk, S_INS_COUPON);
  s->id = next_key(wk, T_COUPONS);
  s->ref = s->id;
  s->real = (double)rnd(&wk->rng, 100000) / 100.0;
  return s;
}

static void plan_insert(worker_t *wk) {
  switch ((int)rnd(&wk->rng, 3)) {
  case 0:
    add_order(wk);
    break;
  case 1:
    if (wk->n_orders)
      add_line(wk, wk->orders[rnd(&wk->rng, wk->n_orders)]);
    else
      add_order(wk);
    break;
  default:
    add_event(wk);
    break;
  }
}

/* Returns 0 when there is nothing to update yet. */
static int plan_update(worker_t *wk) {
  step_t *s;
  if (!wk->n_orders && !wk->n_lines) return 0;
  if (wk->n_lines && (!wk->n_orders || rnd(&wk->rng, 2))) {
    s = add_step(wk, S_UPD_LINE);
    s->id = wk->lines[rnd(&wk->rng, wk->n_lines)];
    s->qty = 1 + (int64_t)rnd(&wk->rng, 20);
    s->real = (double)rnd(&wk->rng, 100000) / 100.0;
  } else {
    s = add_step(wk, S_UPD_ORDER);
    s->id = wk->orders[rnd(&wk->rng, wk->n_orders)];
    s->real = (double)rnd(&wk->rng, 1000000) / 100.0;
    letters(&wk->rng, s->t2, (int)rnd(&wk->rng, 21));
  }
  return 1;
}

/* Single-row delete of an order line (orders are never deleted: their lines
 * refer to them). Returns 0 when there is no line yet. */
static int plan_delete(worker_t *wk) {
  size_t idx;
  step_t *s;
  if (!wk->n_lines) return 0;
  idx = (size_t)rnd(&wk->rng, wk->n_lines);
  s = add_step(wk, S_DEL_LINE);
  s->id = wk->lines[idx];
  s->qty = (int64_t)idx;
  return 1;
}

static void plan_batch(worker_t *wk) {
  int i, n = 10 + (int)rnd(&wk->rng, 91);
  int to_orders = (int)rnd(&wk->rng, 2);
  for (i = 0; i < n; i++) {
    if (to_orders)
      add_order(wk);
    else
      add_event(wk);
  }
}

/* A transaction over 2 to 4 distinct tables, ledgered and plain. */
static void plan_multi(worker_t *wk) {
  int slots[NSL], on[NSL], i, j, k;
  int64_t parent = 0;
  for (i = 0; i < NSL; i++) {
    slots[i] = i;
    on[i] = 0;
  }
  for (i = NSL - 1; i > 0; i--) {
    j = (int)rnd(&wk->rng, (uint64_t)i + 1);
    k = slots[i];
    slots[i] = slots[j];
    slots[j] = k;
  }
  k = 2 + (int)rnd(&wk->rng, 3);
  for (i = 0; i < k; i++) on[slots[i]] = 1;
  /* A line needs a parent: a new order in this transaction, or a live one. */
  if (on[SL_LINE] && !on[SL_ORDER] && wk->n_orders == 0) {
    on[SL_LINE] = 0;
    on[SL_ORDER] = 1;
  }
  if (on[SL_ORDER]) parent = add_order(wk)->id;
  if (on[SL_LINE]) {
    if (!on[SL_ORDER]) parent = wk->orders[rnd(&wk->rng, wk->n_orders)];
    add_line(wk, parent);
  }
  if (on[SL_EVENT]) add_event(wk);
  if (on[SL_SESSION]) add_session(wk);
  if (on[SL_COUNTER]) add_counter(wk);
}

/* One draw of the oltp mix, appended to the current plan. Returns its kind. */
static int plan_mix(worker_t *wk) {
  uint64_t r = rnd(&wk->rng, 100);
  if (r < 40) {
    plan_insert(wk);
    return K_INSERT;
  }
  if (r < 65) {
    if (plan_update(wk)) return K_UPDATE;
    plan_insert(wk);
    return K_INSERT;
  }
  if (r < 70) {
    if (plan_delete(wk)) return K_DELETE;
    plan_insert(wk);
    return K_INSERT;
  }
  if (r < 90) {
    plan_batch(wk);
    return K_BATCH;
  }
  plan_multi(wk);
  return K_MULTI;
}

static void begin_plan(worker_t *wk) {
  wk->nsteps = 0;
  wk->tx_no++;
  wk->tx_flags = 0;
}

/* 2%: INSERT OR REPLACE that collides on coupons.code. The plan first inserts a
 * fresh coupon (so the table grows), then reads the row whose code will collide
 * (recorded as the delete it is), then replaces it under a fresh id. */
static int plan_replace(worker_t *wk) {
  size_t f;
  int64_t code;
  step_t *s;
  add_coupon(wk);
  if (wk->n_coupons == 0) return K_INSERT;
  f = (size_t)rnd(&wk->rng, wk->n_coupons);
  code = wk->coupons[f].code;
  s = add_step(wk, S_PEEK_COUPON);
  s->ref = code;
  s = add_step(wk, S_REPLACE_COUPON);
  s->id = next_key(wk, T_COUPONS);
  s->ref = code;
  s->qty = (int64_t)f;
  s->real = (double)rnd(&wk->rng, 100000) / 100.0;
  return K_REPLACE;
}

/* The mixed-16 draw: 2% replace, 3% explicit rollback, 5% savepoint, 90% the
 * oltp mix. The savepoint part is fresh inserts, undone by ROLLBACK TO, then one
 * oltp-mix draw that is kept. The undone rows are only fresh keys, so the kept
 * part never touches a key the undone part wrote. */
static int plan_tx_mixed(worker_t *wk) {
  uint64_t r;
  size_t mark, i;
  int kind;
  begin_plan(wk);
  r = rnd(&wk->rng, 100);
  if (r < 2) return plan_replace(wk);
  if (r < 5) {
    kind = plan_mix(wk);
    wk->tx_flags |= TXF_ROLLBACK;
    return kind;
  }
  if (r < 10) {
    add_step(wk, X_SAVEPOINT);
    mark = wk->nsteps;
    plan_insert(wk);
    for (i = mark; i < wk->nsteps; i++) wk->plan[i].undone = 1;
    add_step(wk, X_ROLLBACK_TO);
    return plan_mix(wk);
  }
  return plan_mix(wk);
}

/* bulk: 1,000 entries, or 1,025 on every 50th transaction (the over-limit attempt). */
static int plan_tx_bulk(worker_t *wk) {
  int i, n;
  begin_plan(wk);
  n = (wk->tx_no % BULK_OVER_EVERY == 0) ? BULK_OVER : BULK_FULL;
  for (i = 0; i < n; i++) add_event(wk);
  if (n == BULK_OVER) wk->tx_flags |= TXF_EXPECT_REFUSAL;
  return K_BATCH;
}

/* Plans the next transaction of a writer and returns its kind. */
static int plan_next(worker_t *wk) {
  switch (g_profile) {
  case P_MIXED:
    return plan_tx_mixed(wk);
  case P_BULK:
    return plan_tx_bulk(wk);
  default:
    begin_plan(wk);
    return plan_mix(wk);
  }
}

/* ---- executing a transaction -------------------------------------------------- */

static void render_column(buf_t *b, sqlite3_stmt *st, int i) {
  switch (sqlite3_column_type(st, i)) {
  case SQLITE_INTEGER:
    buf_fmt(b, "i%lld;", (long long)sqlite3_column_int64(st, i));
    break;
  case SQLITE_FLOAT: {
    double d = sqlite3_column_double(st, i);
    uint64_t bits;
    memcpy(&bits, &d, sizeof bits);
    buf_fmt(b, "r%016llx;", (unsigned long long)bits);
    break;
  }
  case SQLITE_TEXT: {
    const unsigned char *p = sqlite3_column_text(st, i);
    int n = sqlite3_column_bytes(st, i);
    buf_fmt(b, "t%d:", n);
    if (n > 0) buf_add(b, p, (size_t)n);
    break;
  }
  case SQLITE_BLOB: {
    const void *p = sqlite3_column_blob(st, i);
    int n = sqlite3_column_bytes(st, i);
    buf_fmt(b, "b%d:", n);
    if (n > 0) buf_add(b, p, (size_t)n);
    break;
  }
  default:
    buf_add(b, "n;", 2);
    break;
  }
}

/* Hashes the row the statement returned and appends one op to the oracle buffer. */
static void record_row(conn_t *c, int stmt) {
  sqlite3_stmt *st = c->st[stmt];
  char hex[2 * IMMU_HASH_SIZE + 1];
  int i, n = stmt_ncol[stmt];
  c->row.len = 0;
  buf_reserve(&c->row, 0);
  for (i = 0; i < n; i++) render_column(&c->row, st, i);
  hash_hex(c->row.p, c->row.len, hex);
  if (c->ops_in_tx) buf_add(&c->ob, ",", 1);
  buf_fmt(&c->ob, "[\"%s\",%lld,\"%c\",\"%s\"]", table_name[stmt_table[stmt]],
          (long long)sqlite3_column_int64(st, 0), stmt_op[stmt], hex);
  c->ops_in_tx++;
}

static void bind_code(sqlite3_stmt *st, int idx, int64_t code) {
  char buf[32];
  snprintf(buf, sizeof buf, "K%lld", (long long)code);
  sqlite3_bind_text(st, idx, buf, -1, SQLITE_TRANSIENT);
}

static void bind_step(sqlite3_stmt *st, const step_t *s) {
  switch (s->stmt) {
  case S_INS_ORDER:
    sqlite3_bind_int64(st, 1, s->id);
    sqlite3_bind_text(st, 2, s->t1, -1, SQLITE_TRANSIENT);
    sqlite3_bind_double(st, 3, s->real);
    sqlite3_bind_text(st, 4, s->t2, -1, SQLITE_TRANSIENT);
    break;
  case S_INS_LINE:
    sqlite3_bind_int64(st, 1, s->id);
    sqlite3_bind_int64(st, 2, s->ref);
    sqlite3_bind_text(st, 3, s->t1, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, s->qty);
    sqlite3_bind_double(st, 5, s->real);
    break;
  case S_INS_EVENT:
    sqlite3_bind_int64(st, 1, s->id);
    sqlite3_bind_text(st, 2, s->t1, -1, SQLITE_TRANSIENT);
    sqlite3_bind_blob(st, 3, s->blob, s->nb, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, s->ref);
    break;
  case S_UPD_ORDER:
    sqlite3_bind_int64(st, 1, s->id);
    sqlite3_bind_double(st, 2, s->real);
    sqlite3_bind_text(st, 3, s->t2, -1, SQLITE_TRANSIENT);
    break;
  case S_UPD_LINE:
    sqlite3_bind_int64(st, 1, s->id);
    sqlite3_bind_int64(st, 2, s->qty);
    sqlite3_bind_double(st, 3, s->real);
    break;
  case S_DEL_LINE:
    sqlite3_bind_int64(st, 1, s->id);
    break;
  case S_INS_SESSION:
    sqlite3_bind_int64(st, 1, s->id);
    sqlite3_bind_text(st, 2, s->t1, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 3, s->qty);
    break;
  case S_INS_COUPON:
  case S_REPLACE_COUPON:
    sqlite3_bind_int64(st, 1, s->id);
    bind_code(st, 2, s->ref);
    sqlite3_bind_double(st, 3, s->real);
    break;
  case S_PEEK_COUPON:
    bind_code(st, 1, s->ref);
    break;
  default: /* S_UPS_COUNTER */
    sqlite3_bind_int64(st, 1, s->id);
    break;
  }
}

/* Number of rows a committed attempt wrote: the statements that were not undone
 * and are writes (a peek is a read). */
static uint64_t committed_rows(const worker_t *wk) {
  uint64_t n = 0;
  size_t i;
  for (i = 0; i < wk->nsteps; i++) {
    const step_t *s = &wk->plan[i];
    if (s->stmt >= 0 && !s->undone && s->stmt != S_PEEK_COUPON) n++;
  }
  return n;
}

/* Runs the planned transaction once. A failed attempt is rolled back. The
 * oracle buffer holds the ledger ops of a committed attempt. */
static int run_tx(worker_t *wk) {
  conn_t *c = wk->c;
  sqlite3_stmt *cur = NULL;
  const char *where = "begin";
  const char *msg;
  size_t i, sp_len = 0;
  int rc = SQLITE_OK, sp_ops = 0;

  c->ob.len = 0;
  c->ops_in_tx = 0;
  wk->sp_undos = 0;
  buf_reserve(&c->ob, 0);
  int64_t d0 = mono_ns(), d1, d2;
  rc = sqlite3_exec(c->db, "BEGIN IMMEDIATE", NULL, NULL, NULL);
  if (rc != SQLITE_OK) goto fail;
  d1 = mono_ns();
  for (i = 0; i < wk->nsteps; i++) {
    const step_t *s = &wk->plan[i];
    if (s->stmt == X_SAVEPOINT) {
      where = "savepoint";
      rc = sqlite3_exec(c->db, "SAVEPOINT oracle_sp", NULL, NULL, NULL);
      if (rc != SQLITE_OK) goto fail;
      sp_len = c->ob.len;
      sp_ops = c->ops_in_tx;
      continue;
    }
    if (s->stmt == X_ROLLBACK_TO) {
      where = "rollback_to";
      rc = sqlite3_exec(c->db, "ROLLBACK TO oracle_sp", NULL, NULL, NULL);
      if (rc != SQLITE_OK) goto fail;
      c->ob.len = sp_len; /* the undone ops leave the oracle buffer with their rows */
      c->ops_in_tx = sp_ops;
      wk->sp_undos++;
      continue;
    }
    cur = c->st[s->stmt];
    where = "statement";
    sqlite3_reset(cur);
    bind_step(cur, s);
    while ((rc = sqlite3_step(cur)) == SQLITE_ROW) {
      if (g_immu && stmt_table[s->stmt] >= 0) record_row(c, s->stmt);
    }
    if (rc != SQLITE_DONE) goto fail;
    sqlite3_reset(cur);
    cur = NULL;
  }
  if (wk->tx_flags & TXF_ROLLBACK) {
    where = "rollback";
    rc = sqlite3_exec(c->db, "ROLLBACK", NULL, NULL, NULL);
    if (rc != SQLITE_OK) goto fail;
    return RES_ROLLED_BACK;
  }
  where = "commit";
  d2 = mono_ns();
  rc = sqlite3_exec(c->db, "COMMIT", NULL, NULL, NULL);
  if (rc != SQLITE_OK) goto fail;
  {
    int64_t d3 = mono_ns();
    pthread_mutex_lock(&g_diag_mu);
    g_diag.all++;
    if (d3 - d0 > 100000000LL) {
      g_diag.slow++;
      g_diag.begin_ns += d1 - d0;
      g_diag.body_ns += d2 - d1;
      g_diag.commit_ns += d3 - d2;
    }
    if (d1 - d0 > g_diag.max_begin) g_diag.max_begin = d1 - d0;
    if (d2 - d1 > g_diag.max_body) g_diag.max_body = d2 - d1;
    if (d3 - d2 > g_diag.max_commit) g_diag.max_commit = d3 - d2;
    pthread_mutex_unlock(&g_diag_mu);
  }
  return RES_OK;

fail:
  if (cur) sqlite3_reset(cur);
  msg = sqlite3_errmsg(c->db);
  if ((wk->tx_flags & TXF_EXPECT_REFUSAL) && !is_busy_rc(rc) && msg && strncmp(msg, "immu:", 5) == 0) {
    sqlite3_exec(c->db, "ROLLBACK", NULL, NULL, NULL); /* fails harmlessly if none is open */
    return RES_REFUSED;
  }
  conn_error(c, where, rc, msg);
  sqlite3_exec(c->db, "ROLLBACK", NULL, NULL, NULL); /* fails harmlessly if none is open */
  return is_busy_rc(rc) ? RES_BUSY : RES_ERROR;
}

/* Writes the oracle line of a committed transaction. */
static void write_oracle(worker_t *wk) {
  conn_t *c = wk->c;
  buf_t *l = &c->line;
  l->len = 0;
  buf_reserve(l, 0);
  buf_fmt(l, "{\"conn\":%d,\"seq\":%llu,\"t\":%lld,\"ops\":[", wk->idx,
          (unsigned long long)(wk->oracle_lines + 1), (long long)real_ns());
  buf_add(l, c->ob.p, c->ob.len);
  buf_add(l, "]}\n", 3);
  if (fwrite(l->p, 1, l->len, wk->oracle) != l->len) die("oracle write failed (conn %d)", wk->idx);
  fflush(wk->oracle);
  wk->oracle_lines++;
  if (wk->oracle_lines % ORACLE_FSYNC_EVERY == 0) fsync(fileno(wk->oracle));
}

/* g_pub holds the highest committed sequence number of writer w in table t. */
static void pub_set(int w, int t, int64_t seq) {
  pthread_mutex_lock(&g_pub_mu);
  if (seq > g_pub[w][t]) g_pub[w][t] = seq;
  pthread_mutex_unlock(&g_pub_mu);
}

static int64_t pub_get(int w, int t) {
  int64_t v;
  pthread_mutex_lock(&g_pub_mu);
  v = g_pub[w][t];
  pthread_mutex_unlock(&g_pub_mu);
  return v;
}

/* Updates the writer's live key sets and the published high-water marks after a
 * commit. Undone steps change nothing. Removals first: their indexes were taken
 * from the arrays as the plan saw them, before this transaction's additions. */
static void apply_committed(worker_t *wk) {
  int64_t last[NLEDGER] = {0, 0, 0, 0};
  size_t i;
  int t;
  for (i = 0; i < wk->nsteps; i++) {
    const step_t *s = &wk->plan[i];
    if (s->undone) continue;
    if (s->stmt == S_DEL_LINE) {
      size_t idx = (size_t)s->qty;
      wk->lines[idx] = wk->lines[--wk->n_lines];
    } else if (s->stmt == S_REPLACE_COUPON) {
      size_t idx = (size_t)s->qty;
      wk->coupons[idx] = wk->coupons[--wk->n_coupons];
    }
  }
  for (i = 0; i < wk->nsteps; i++) {
    const step_t *s = &wk->plan[i];
    if (s->undone) continue;
    switch (s->stmt) {
    case S_INS_ORDER:
      push_id(&wk->orders, &wk->n_orders, &wk->cap_orders, s->id);
      last[T_ORDERS] = s->id;
      break;
    case S_INS_LINE:
      push_id(&wk->lines, &wk->n_lines, &wk->cap_lines, s->id);
      last[T_LINES] = s->id;
      break;
    case S_INS_EVENT:
      last[T_EVENTS] = s->id;
      break;
    case S_INS_COUPON:
      push_coupon(wk, s->id, s->ref);
      last[T_COUPONS] = s->id;
      break;
    case S_REPLACE_COUPON:
      push_coupon(wk, s->id, s->ref);
      last[T_COUPONS] = s->id;
      break;
    default:
      break;
    }
  }
  for (t = 0; t < NLEDGER; t++)
    if (last[t]) pub_set(wk->idx, t, last[t] & KEY_SEQ_MASK); /* published as a sequence number */
}

/* ---- resume (before any thread starts) ----------------------------------------- */

/* Index of the last byte equal to ch before position 'from' (exclusive), or -1. */
static long find_back(FILE *f, long from, int ch) {
  char blk[65536];
  long pos = from;
  while (pos > 0) {
    long n = pos < (long)sizeof blk ? pos : (long)sizeof blk;
    long start = pos - n;
    long i;
    if (fseek(f, start, SEEK_SET) != 0 || (long)fread(blk, 1, (size_t)n, f) != n)
      die("oracle file: read failed");
    for (i = n; i > 0; i--)
      if ((unsigned char)blk[i - 1] == (unsigned char)ch) return start + i - 1;
    pos = start;
  }
  return -1;
}

/* Sets the writer's oracle seq from its last complete line and truncates an
 * unfinished last line away. Runs before the writer thread starts. */
static void resume_oracle(worker_t *wk) {
  char path[PATH_LIMIT + 64];
  char *line;
  FILE *f;
  long size, last, prev, start, keep;
  size_t len;
  const char *p;

  snprintf(path, sizeof path, "%s/oracle-%d.jsonl", g_dir, wk->idx);
  wk->oracle_lines = 0;
  f = fopen(path, "r+b");
  if (!f) return; /* no file yet: the writer creates it */
  if (fseek(f, 0, SEEK_END) != 0) die("cannot seek %s", path);
  size = ftell(f);
  last = find_back(f, size, '\n');
  keep = last + 1; /* 0 when no line is complete */
  if (last >= 0) {
    prev = find_back(f, last, '\n');
    start = prev + 1;
    len = (size_t)(last - start);
    line = malloc(len + 1);
    if (!line) die("out of memory");
    if (fseek(f, start, SEEK_SET) != 0 || fread(line, 1, len, f) != len) die("%s: read failed", path);
    line[len] = 0;
    p = strstr(line, "\"seq\":");
    if (!p) die("%s: the last complete line has no seq", path);
    wk->oracle_lines = (uint64_t)strtoull(p + 6, NULL, 10);
    free(line);
  }
  if (keep != size) {
    if (ftruncate(fileno(f), (off_t)keep) != 0) die("cannot truncate %s", path);
    fprintf(stderr, "soakd: %s: dropped %ld bytes of an unfinished last line (writer %d)\n", path, size - keep,
            wk->idx);
  }
  fclose(f);
  wk->lines0 = wk->oracle_lines;
}

static sqlite3_stmt *prep_or_die(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st = NULL;
  if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK) die("%s: %s", sql, sqlite3_errmsg(db));
  return st;
}

/* Max key of a table in [lo, hi), or 0 when there is none. */
static int64_t query_max(sqlite3 *db, const char *table, int64_t lo, int64_t hi) {
  char sql[160];
  sqlite3_stmt *st;
  int64_t v = 0;
  int rc;
  snprintf(sql, sizeof sql, "SELECT max(id) FROM %s WHERE id >= ?1 AND id < ?2", table);
  st = prep_or_die(db, sql);
  sqlite3_bind_int64(st, 1, lo);
  sqlite3_bind_int64(st, 2, hi);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW && sqlite3_column_type(st, 0) != SQLITE_NULL)
    v = sqlite3_column_int64(st, 0);
  else if (rc != SQLITE_ROW && rc != SQLITE_DONE)
    die("%s: %s", sql, sqlite3_errmsg(db));
  sqlite3_finalize(st);
  return v;
}

/* The ids of a table in [lo, hi), appended to an id array. */
static void load_ids(sqlite3 *db, const char *table, int64_t lo, int64_t hi, int64_t **arr, size_t *n,
                     size_t *cap) {
  char sql[160];
  sqlite3_stmt *st;
  int rc;
  snprintf(sql, sizeof sql, "SELECT id FROM %s WHERE id >= ?1 AND id < ?2", table);
  st = prep_or_die(db, sql);
  sqlite3_bind_int64(st, 1, lo);
  sqlite3_bind_int64(st, 2, hi);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) push_id(arr, n, cap, sqlite3_column_int64(st, 0));
  if (rc != SQLITE_DONE) die("%s: %s", sql, sqlite3_errmsg(db));
  sqlite3_finalize(st);
}

/* The live coupons of a writer, with the code number parsed from "K<n>". */
static void load_coupons(sqlite3 *db, worker_t *wk, int64_t lo, int64_t hi) {
  sqlite3_stmt *st;
  int rc;
  st = prep_or_die(db, "SELECT id, code FROM coupons WHERE id >= ?1 AND id < ?2");
  sqlite3_bind_int64(st, 1, lo);
  sqlite3_bind_int64(st, 2, hi);
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    const char *code = (const char *)sqlite3_column_text(st, 1);
    if (!code || code[0] != 'K') die("coupons: a code is not K<n>");
    push_coupon(wk, sqlite3_column_int64(st, 0), (int64_t)strtoll(code + 1, NULL, 10));
  }
  if (rc != SQLITE_DONE) die("coupons: %s", sqlite3_errmsg(db));
  sqlite3_finalize(st);
}

/* Restores one writer's sequences, live rows and published marks from the database. */
static void load_writer(sqlite3 *db, worker_t *wk) {
  int64_t lo = make_key(wk->idx, 0), hi = make_key(wk->idx + 1, 0);
  int t;
  for (t = 0; t < NSEQ; t++) {
    if (t == T_COUPONS && g_profile != P_MIXED) continue;
    wk->seq[t] = query_max(db, seq_table[t], lo, hi) & KEY_SEQ_MASK;
    if (t < NLEDGER) pub_set(wk->idx, t, wk->seq[t]);
  }
  load_ids(db, "orders", lo, hi, &wk->orders, &wk->n_orders, &wk->cap_orders);
  load_ids(db, "order_lines", lo, hi, &wk->lines, &wk->n_lines, &wk->cap_lines);
  if (g_profile == P_MIXED) load_coupons(db, wk, lo, hi);
}

/* Opens the database for -resume, checks it is the same ledger, and restores
 * every writer. Runs before any thread starts. */
static void prepare_resume(worker_t *wks) {
  struct stat sb;
  sqlite3 *db = NULL;
  int i;
  if (stat(g_dbpath, &sb) != 0) die("-resume: %s does not exist", g_dbpath);
  if (sqlite3_open_v2(g_dbpath, &db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) die("cannot open %s", g_dbpath);
  if (g_immu && immu_register(db) != SQLITE_OK) die("immu_register: %s", sqlite3_errmsg(db));
  if (apply_pragmas(db) != 0) die("pragmas failed");
  if (g_immu && one_int(db, init_sql()) != 0) die("immu_init reported a new ledger on -resume");
  for (i = 0; i < g_writers; i++) {
    load_writer(db, &wks[i]);
    if (g_immu) resume_oracle(&wks[i]);
  }
  sqlite3_close(db);
}

/* ---- threads ------------------------------------------------------------------ */

static void *writer_main(void *arg) {
  worker_t *wk = arg;
  conn_t *c = wk->c;
  int64_t start, sched, k = 0;
  int res, kind;
  char path[PATH_LIMIT + 64];

  if (setup_conn(c, 0) != 0) {
    close_conn(c);
    return NULL;
  }
  if (g_immu) {
    snprintf(path, sizeof path, "%s/oracle-%d.jsonl", g_dir, wk->idx);
    wk->oracle = fopen(path, g_resume ? "ab" : "wb");
    if (!wk->oracle) {
      fail_run(1, "cannot open %s", path);
      close_conn(c);
      return NULL;
    }
  }

  start = mono_ns();
  for (;;) {
    if (g_stop) break;
    if (g_rate_ns > 0) {
      sched = start + k * g_rate_ns;
      k++;
      if (wait_until(sched)) break;
    } else {
      sched = mono_ns();
    }
    kind = plan_next(wk);
    do {
      res = run_tx(wk);
    } while (res == RES_BUSY && !g_stop);

    if (res == RES_OK) {
      if (wk->tx_flags & TXF_EXPECT_REFUSAL) {
        fail_run(2, "writer %d: an over-limit transaction committed; it must fail", wk->idx);
        break;
      }
      if (g_immu && c->ops_in_tx > 0) write_oracle(wk);
      apply_committed(wk);
      count_op(c, committed_rows(wk));
      c->iv.rolled_back += (uint64_t)wk->sp_undos;
      c->tot.rolled_back += (uint64_t)wk->sp_undos;
      hist_add(&c->lat[kind], (uint64_t)((mono_ns() - sched) / 1000));
    } else if (res == RES_ROLLED_BACK) {
      c->iv.rolled_back++;
      c->tot.rolled_back++;
    } else if (res == RES_REFUSED) {
      c->iv.refusals++;
      c->tot.refusals++;
    } else if (res == RES_ERROR) {
      nap_ns(ERROR_NAP_NS);
    } else {
      break; /* busy and stopping: the attempt was rolled back */
    }
    maybe_emit(c);
  }

  if (wk->oracle) {
    fflush(wk->oracle);
    fsync(fileno(wk->oracle));
    fclose(wk->oracle);
    wk->oracle = NULL;
  }
  emit_metrics(c);
  close_conn(c);
  return NULL;
}

/* One autocommit read. Returns 0 on success, otherwise the failing code. */
static int run_read(conn_t *c, sqlite3_stmt *st, const char *where, uint64_t *rows) {
  int rc;
  *rows = 0;
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) (*rows)++;
  if (rc == SQLITE_DONE) {
    sqlite3_reset(st);
    return 0;
  }
  conn_error(c, where, rc, sqlite3_errmsg(c->db));
  sqlite3_reset(st);
  return rc;
}

/* One timed autocommit call; has_arg binds id to the first parameter. Returns
 * the rows returned, or 0 after a counted error. */
static uint64_t timed_call(conn_t *c, int op, sqlite3_stmt *st, const char *where, int64_t id, int has_arg) {
  uint64_t rows = 0;
  int64_t t0 = mono_ns();
  sqlite3_reset(st);
  if (has_arg) sqlite3_bind_int64(st, 1, id);
  if (run_read(c, st, where, &rows) == 0) {
    hist_add(&c->lat[op], (uint64_t)((mono_ns() - t0) / 1000));
    count_op(c, rows);
    return rows;
  }
  return 0;
}

static void *reader_main(void *arg) {
  aux_t *rd = arg;
  conn_t *c = rd->c;
  uint64_t n_reads = 0;

  if (setup_conn(c, 1) != 0) {
    close_conn(c);
    return NULL;
  }
  while (!g_stop) {
    int w = (int)rnd(&rd->rng, (uint64_t)g_writers);
    int t = (int)rnd(&rd->rng, NREAD);
    int64_t top = pub_get(w, t);
    if (top > 0) {
      int64_t id = make_key(w, 1 + (int64_t)rnd(&rd->rng, (uint64_t)top));
      timed_call(c, OP_READ, c->st[R_READ_ORDERS + t], "read", id, 1);
      n_reads++;
      if (g_immu && n_reads % PROOF_EVERY == 0) {
        /* Every 100th read: a proof of an order row, or the unsigned state. */
        int64_t otop = pub_get(w, T_ORDERS);
        if (rnd(&rd->rng, 2) == 0 && otop > 0) {
          /* A key below the high-water mark may be a gap (a rolled-back insert took
           * its sequence number), and immu_verifiable_sql_get fails on a key with no
           * entry. So prove only a key that the read just found. */
          int64_t oid = make_key(w, 1 + (int64_t)rnd(&rd->rng, (uint64_t)otop));
          if (timed_call(c, OP_READ, c->st[R_READ_ORDERS], "read", oid, 1) == 1)
            timed_call(c, OP_PROVE, c->st[R_PROVE], "prove", oid, 1);
        } else {
          timed_call(c, OP_STATE, c->st[R_STATE], "state", 0, 0);
        }
      }
    }
    maybe_emit(c);
    nap_ns(READER_PAUSE_NS);
  }
  emit_metrics(c);
  close_conn(c);
  return NULL;
}

/* The head transaction id, from immu_head() (8 bytes big-endian, then the Alh).
 * Returns -1 after a counted error. */
static int64_t read_head(conn_t *c) {
  sqlite3_stmt *st = c->st[R_HEAD];
  int64_t v = -1;
  int rc;
  sqlite3_reset(st);
  rc = sqlite3_step(st);
  if (rc == SQLITE_ROW && sqlite3_column_bytes(st, 0) >= 8) {
    const unsigned char *p = sqlite3_column_blob(st, 0);
    uint64_t t = 0;
    int i;
    for (i = 0; i < 8; i++) t = (t << 8) | p[i];
    v = (int64_t)t;
  } else if (rc != SQLITE_ROW) {
    conn_error(c, "head", rc, sqlite3_errmsg(c->db));
  }
  sqlite3_reset(st);
  return v;
}

/* Publishers (mixed-16): the signed-free state, and proofs of a random committed
 * transaction and of a random order row. */
static void *publisher_main(void *arg) {
  aux_t *ax = arg;
  conn_t *c = ax->c;

  if (setup_conn(c, 1) != 0) {
    close_conn(c);
    return NULL;
  }
  while (!g_stop) {
    int64_t head = read_head(c);
    if (head > 0) {
      int w;
      int64_t top, tx;
      timed_call(c, OP_STATE, c->st[R_STATE], "state", 0, 0);
      tx = 1 + (int64_t)rnd(&ax->rng, (uint64_t)head);
      timed_call(c, OP_PROVE_TX, c->st[R_PROVE_TX], "prove_tx", tx, 1);
      w = (int)rnd(&ax->rng, (uint64_t)g_writers);
      top = pub_get(w, T_ORDERS);
      if (top > 0)
        timed_call(c, OP_PROVE_LATEST, c->st[R_PROVE_LATEST], "prove_latest",
                   make_key(w, 1 + (int64_t)rnd(&ax->rng, (uint64_t)top)), 1);
    }
    maybe_emit(c);
    nap_ns(PUB_PAUSE_NS);
  }
  emit_metrics(c);
  close_conn(c);
  return NULL;
}

/* ---- schema thread (schema profile) ------------------------------------------ */

/* Calls an SQL function returning one integer. arg, when not NULL, is bound to ?1.
 * Returns the step's result code (SQLITE_OK on success). Errors are counted. */
static int call_int(conn_t *c, const char *what, const char *sql, const char *arg, long long *out) {
  sqlite3_stmt *st = NULL;
  int rc = sqlite3_prepare_v2(c->db, sql, -1, &st, NULL);
  if (rc == SQLITE_OK) {
    if (arg) sqlite3_bind_text(st, 1, arg, -1, SQLITE_TRANSIENT);
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
      *out = (long long)sqlite3_column_int64(st, 0);
      rc = SQLITE_OK;
    } else if (rc == SQLITE_DONE) {
      *out = 0;
      rc = SQLITE_OK;
    }
  }
  if (rc != SQLITE_OK) conn_error(c, what, rc, sqlite3_errmsg(c->db));
  sqlite3_finalize(st);
  return rc;
}

/* call_int, retried on SQLITE_BUSY until it succeeds or a stop is requested. */
static int call_retry(conn_t *c, const char *what, const char *sql, const char *arg, long long *out) {
  int rc;
  do {
    rc = call_int(c, what, sql, arg, out);
    if (is_busy_rc(rc)) nap_ns(ERROR_NAP_NS);
  } while (is_busy_rc(rc) && !g_stop);
  return rc;
}

static int exec_retry(conn_t *c, const char *what, const char *sql) {
  int rc;
  do {
    rc = sqlite3_exec(c->db, sql, NULL, NULL, NULL);
    if (rc != SQLITE_OK && !is_busy_rc(rc)) conn_error(c, what, rc, sqlite3_errmsg(c->db));
    if (is_busy_rc(rc)) {
      conn_error(c, what, rc, sqlite3_errmsg(c->db)); /* counted as busy */
      nap_ns(ERROR_NAP_NS);
    }
  } while (is_busy_rc(rc) && !g_stop);
  return rc;
}

static void log_schema(const char *event, const char *detail, int64_t ms, long long n) {
  pthread_mutex_lock(&g_io);
  fprintf(g_schema_log, "{\"t\":%lld,\"event\":\"%s\",\"detail\":\"", (long long)real_ns(), event);
  json_escape_fputs(g_schema_log, detail);
  fprintf(g_schema_log, "\",\"ms\":%lld,\"n\":%lld}\n", (long long)ms, n);
  fflush(g_schema_log);
  pthread_mutex_unlock(&g_io);
}

/* Chooses the next ALTER of ledger_aux: add col<ev>, then rename it to ren<ev>,
 * then drop it, and so on. Works from the table's columns, so it also
 * continues after -resume. Returns -1 after a counted error. */
static int alter_plan(conn_t *c, long long ev, char *sql, size_t n, const char **what) {
  sqlite3_stmt *st = NULL;
  char ren[64] = "", col[64] = "";
  int rc = sqlite3_prepare_v2(c->db, "PRAGMA table_info(ledger_aux)", -1, &st, NULL);
  if (rc != SQLITE_OK) {
    conn_error(c, "alter_plan", rc, sqlite3_errmsg(c->db));
    return -1;
  }
  while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
    const char *nm = (const char *)sqlite3_column_text(st, 1);
    if (!nm) continue;
    if (!strncmp(nm, "ren", 3))
      snprintf(ren, sizeof ren, "%s", nm);
    else if (!strncmp(nm, "col", 3))
      snprintf(col, sizeof col, "%s", nm);
  }
  if (rc != SQLITE_DONE) {
    conn_error(c, "alter_plan", rc, sqlite3_errmsg(c->db));
    sqlite3_finalize(st);
    return -1;
  }
  sqlite3_finalize(st);
  if (ren[0]) {
    snprintf(sql, n, "ALTER TABLE ledger_aux DROP COLUMN %s", ren);
    *what = "drop";
  } else if (col[0]) {
    snprintf(sql, n, "ALTER TABLE ledger_aux RENAME COLUMN %s TO ren%lld", col, ev);
    *what = "rename";
  } else {
    snprintf(sql, n, "ALTER TABLE ledger_aux ADD COLUMN col%lld INTEGER", ev);
    *what = "add";
  }
  return 0;
}

static void schema_event(conn_t *c, long long ev) {
  char sql[256], name[64];
  const char *what = "add";
  long long v = 0, calls = 0;
  int64_t t0;
  int rc;

  /* 1. one immu_alter on ledger_aux */
  t0 = mono_ns();
  if (alter_plan(c, ev, sql, sizeof sql, &what) != 0) return;
  rc = call_retry(c, "immu_alter", "SELECT immu_alter('ledger_aux', ?1)", sql, &v);
  if (rc != SQLITE_OK) return;
  count_op(c, 0);
  log_schema("alter", sql, (mono_ns() - t0) / 1000000, v);

  /* 2. a new table of 50,000 plain rows, enabled with chunked backfill */
  t0 = mono_ns();
  snprintf(name, sizeof name, "bf_%lld", (long long)(real_ns() / 1000));
  snprintf(sql, sizeof sql, "CREATE TABLE %s (id INTEGER PRIMARY KEY, v TEXT NOT NULL) STRICT", name);
  if (exec_retry(c, "create_bf", sql) != SQLITE_OK) return;
  snprintf(sql, sizeof sql,
           "WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < %d) "
           "INSERT INTO %s (id, v) SELECT x, 'row-' || x FROM s",
           BF_ROWS, name);
  if (exec_retry(c, "fill_bf", sql) != SQLITE_OK) return;
  snprintf(sql, sizeof sql, "SELECT immu_enable('%s', 'versioned', '{\"backfill\":\"chunked\"}')", name);
  if (call_retry(c, "immu_enable", sql, NULL, &v) != SQLITE_OK) return;
  log_schema("enable", name, (mono_ns() - t0) / 1000000, v);

  /* 3. backfill in autocommit until it returns 0 */
  t0 = mono_ns();
  calls = 0;
  do {
    snprintf(sql, sizeof sql, "SELECT immu_backfill('%s')", name);
    rc = call_retry(c, "immu_backfill", sql, NULL, &v);
    if (rc != SQLITE_OK) break;
    calls++;
    count_op(c, (uint64_t)v);
  } while (v != 0 && !g_stop);
  log_schema("backfill_done", name, (mono_ns() - t0) / 1000000, calls);
}

static void *schema_main(void *arg) {
  conn_t *c = arg;
  int64_t next;
  long long ev = 0;

  if (open_plain_conn(c) != 0) {
    close_conn(c);
    return NULL;
  }
  next = mono_ns() + g_schema_every_ns;
  for (;;) {
    if (wait_until(next)) break;
    ev++;
    schema_event(c, ev);
    next += g_schema_every_ns;
  }
  emit_metrics(c);
  close_conn(c);
  return NULL;
}

/* ---- main --------------------------------------------------------------------- */

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

/* -checkpointer: periodic passive checkpoints from a separate connection. */
static void *checkpointer_main(void *arg) {
  sqlite3 *db = NULL;
  (void)arg;
  if (sqlite3_open_v2(g_dbpath, &db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK || apply_pragmas(db) != 0) {
    fprintf(stderr, "soakd: checkpointer cannot open %s\n", g_dbpath);
    sqlite3_close(db);
    return NULL;
  }
  /* Operating note (docs/operating-notes.md §2): PASSIVE every interval,
     RESTART when the WAL holds more than 64 MiB. */
  int64_t frame_bytes = 4096 + 24;
  {
    sqlite3_stmt *st = NULL;
    if (sqlite3_prepare_v2(db, "PRAGMA page_size", -1, &st, NULL) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW)
      frame_bytes = sqlite3_column_int64(st, 0) + 24;
    sqlite3_finalize(st);
  }
  while (!g_stop) {
    int64_t t0;
    int nlog = 0, nck = 0, restarted = 0;
    nap_ns((int64_t)g_ckpt_ms * 1000000LL);
    if (g_stop) break;
    t0 = mono_ns();
    sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_PASSIVE, &nlog, &nck);
    if ((int64_t)nlog * frame_bytes > WAL_BOUND_BYTES) {
      sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_RESTART, &nlog, &nck);
      restarted = 1;
    }
    t0 = mono_ns() - t0;
    pthread_mutex_lock(&g_diag_mu);
    g_diag.ckpts++;
    g_diag.ckpt_restarts += restarted;
    g_diag.ckpt_ns += t0;
    if (t0 > g_diag.ckpt_max) g_diag.ckpt_max = t0;
    pthread_mutex_unlock(&g_diag_mu);
  }
  sqlite3_close(db);
  return NULL;
}

static void usage(void) {
  fprintf(stderr,
          "usage: soakd -dir DIR -profile oltp|mixed-16|bulk|schema -duration SECONDS\n"
          "             [-writers N] [-readers N] [-publishers N] [-rate TX_PER_SEC_PER_WRITER]\n"
          "             [-journal wal|delete] [-index 0|1] [-fullfsync 0|1] [-schema-every SECONDS]\n"
          "             [-autockpt PAGES] [-checkpointer MS] [-temp-store memory|default]\n"
          "             [-plain] [-resume] [-seed N]\n");
  exit(1);
}

static double parse_double(const char *s, const char *what) {
  char *e = NULL;
  double v = strtod(s, &e);
  if (e == s || *e) die("%s: not a number: %s", what, s);
  return v;
}

static long parse_long(const char *s, const char *what) {
  char *e = NULL;
  long v = strtol(s, &e, 10);
  if (e == s || *e) die("%s: not an integer: %s", what, s);
  return v;
}

static void check_fresh(const char *path) {
  char p2[PATH_LIMIT + 64];
  struct stat sb;
  if (stat(path, &sb) == 0) die("%s exists; use a new -dir (a run starts fresh) or -resume", path);
  snprintf(p2, sizeof p2, "%s-wal", path);
  if (stat(p2, &sb) == 0) die("%s exists; use a new -dir", p2);
  snprintf(p2, sizeof p2, "%s-journal", path);
  if (stat(p2, &sb) == 0) die("%s exists; use a new -dir", p2);
}

static void open_logs(void) {
  char path[PATH_LIMIT + 64];
  const char *mode = g_resume ? "a" : "w";
  snprintf(path, sizeof path, "%s/%s", g_dir, g_immu ? "metrics.jsonl" : "plain-metrics.jsonl");
  g_metrics = fopen(path, mode);
  if (!g_metrics) die("cannot open %s", path);
  snprintf(path, sizeof path, "%s/%s", g_dir, g_immu ? "errors.log" : "plain-errors.log");
  g_errors = fopen(path, mode);
  if (!g_errors) die("cannot open %s", path);
  if (g_profile == P_SCHEMA) {
    snprintf(path, sizeof path, "%s/schema-events.jsonl", g_dir);
    g_schema_log = fopen(path, mode);
    if (!g_schema_log) die("cannot open %s", path);
  }
}

int main(int argc, char **argv) {
  const char *dir = NULL, *profile = "oltp", *journal = "wal";
  double duration = 0, rate = 0, schema_every = 3600;
  long writers = -1, readers = -1, publishers = -1;
  int plain = 0, i, sch_started = 0;
  unsigned long long seed = 1;
  worker_t *wks;
  aux_t *rds, *pbs;
  conn_t *sch_conn = NULL;
  pthread_t sch_th;
  struct sigaction sa;
  int64_t t_start, deadline;
  uint64_t tot_tx = 0, tot_rows = 0, tot_reads = 0, tot_pub = 0, tot_busy = 0, tot_errors = 0;
  uint64_t tot_rb = 0, tot_ref = 0, tot_sch = 0, oracle_written = 0;
  static const long def_writers[4] = {4, 16, 1, 1}, def_readers[4] = {2, 4, 0, 0},
                    def_publishers[4] = {0, 8, 0, 0};

  for (i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (!strcmp(a, "-plain")) {
      plain = 1;
      continue;
    }
    if (!strcmp(a, "-resume")) {
      g_resume = 1;
      continue;
    }
    if (i + 1 >= argc) usage();
    if (!strcmp(a, "-dir"))
      dir = argv[++i];
    else if (!strcmp(a, "-profile"))
      profile = argv[++i];
    else if (!strcmp(a, "-duration"))
      duration = parse_double(argv[++i], "-duration");
    else if (!strcmp(a, "-writers"))
      writers = parse_long(argv[++i], "-writers");
    else if (!strcmp(a, "-readers"))
      readers = parse_long(argv[++i], "-readers");
    else if (!strcmp(a, "-publishers"))
      publishers = parse_long(argv[++i], "-publishers");
    else if (!strcmp(a, "-rate"))
      rate = parse_double(argv[++i], "-rate");
    else if (!strcmp(a, "-journal"))
      journal = argv[++i];
    else if (!strcmp(a, "-seed"))
      seed = strtoull(argv[++i], NULL, 10);
    else if (!strcmp(a, "-autockpt"))
      g_autockpt = parse_long(argv[++i], "-autockpt");
    else if (!strcmp(a, "-checkpointer"))
      g_ckpt_ms = parse_long(argv[++i], "-checkpointer");
    else if (!strcmp(a, "-temp-store")) {
      const char *v = argv[++i];
      if (!v || (strcmp(v, "memory") && strcmp(v, "default"))) die("-temp-store must be memory or default");
      g_temp_mem = !strcmp(v, "memory");
    } else if (!strcmp(a, "-index"))
      g_index = (int)parse_long(argv[++i], "-index");
    else if (!strcmp(a, "-fullfsync"))
      g_fullfsync = (int)parse_long(argv[++i], "-fullfsync");
    else if (!strcmp(a, "-schema-every"))
      schema_every = parse_double(argv[++i], "-schema-every");
    else
      usage();
  }
  if (!dir) usage();
  if (!strcmp(profile, "oltp"))
    g_profile = P_OLTP;
  else if (!strcmp(profile, "mixed-16"))
    g_profile = P_MIXED;
  else if (!strcmp(profile, "bulk"))
    g_profile = P_BULK;
  else if (!strcmp(profile, "schema"))
    g_profile = P_SCHEMA;
  else
    die("unknown profile %s (oltp, mixed-16, bulk, schema)", profile);
  if (!(duration > 0)) die("-duration must be > 0");
  if (rate < 0) die("-rate must be >= 0");
  if (g_index != 0 && g_index != 1) die("-index must be 0 or 1");
  if (g_fullfsync != 0 && g_fullfsync != 1) die("-fullfsync must be 0 or 1");
  if (!(schema_every > 0)) die("-schema-every must be > 0");
  if (!strcmp(journal, "wal"))
    g_wal = 1;
  else if (!strcmp(journal, "delete"))
    g_wal = 0;
  else
    die("-journal must be wal or delete");
  if (sqlite3_threadsafe() == 0) die("this SQLite is built with SQLITE_THREADSAFE=0; soakd needs threads");
  if (strlen(dir) > PATH_LIMIT) die("-dir is too long");

  if (writers < 0) writers = def_writers[g_profile];
  if (readers < 0) readers = def_readers[g_profile];
  if (publishers < 0) publishers = def_publishers[g_profile];
  if (writers < 1 || writers > MAX_WRITERS) die("-writers must be 1..%d", MAX_WRITERS);
  if (readers < 0 || readers > MAX_READERS) die("-readers must be 0..%d", MAX_READERS);
  if (publishers < 0 || publishers > MAX_PUBLISHERS) die("-publishers must be 0..%d", MAX_PUBLISHERS);
  if (plain && (g_profile == P_BULK || g_profile == P_SCHEMA))
    die("profile %s needs immu mode (the over-limit refusal and immu_alter do not exist in plain SQLite)", profile);
  if (plain && publishers > 0) die("publishers read immu_* functions; they need immu mode");
  if (g_profile == P_SCHEMA && rate == 0) rate = SCHEMA_RATE;

  g_immu = !plain;
  g_writers = (int)writers;
  g_readers = (int)readers;
  g_publishers = (int)publishers;
  g_seed = (uint64_t)seed;
  g_rate_ns = rate > 0 ? (int64_t)(1e9 / rate) : 0;
  g_schema_every_ns = (int64_t)(schema_every * 1e9);
  strcpy(g_dir, dir);
  snprintf(g_dbpath, sizeof g_dbpath, "%s/%s", g_dir, g_immu ? "immu.db" : "plain.db");

  if (mkdir(g_dir, 0777) != 0 && errno != EEXIST) die("cannot create %s", g_dir);
  if (!g_resume) check_fresh(g_dbpath);
  open_logs();

  /* workers: rng and sequences start empty; prepare_resume fills them from the database */
  wks = calloc((size_t)g_writers, sizeof *wks);
  rds = calloc((size_t)(g_readers ? g_readers : 1), sizeof *rds);
  pbs = calloc((size_t)(g_publishers ? g_publishers : 1), sizeof *pbs);
  if (!wks || !rds || !pbs) die("out of memory");
  for (i = 0; i < g_writers; i++) {
    wks[i].idx = i;
    wks[i].c = conn_new(i, "writer");
    wks[i].rng = g_seed ^ ((uint64_t)(i + 1) * 0x9E3779B97F4A7C15ULL);
    rng_next(&wks[i].rng);
  }
  for (i = 0; i < g_readers; i++) {
    rds[i].idx = i;
    rds[i].c = conn_new(g_writers + i, "reader");
    rds[i].rng = g_seed ^ ((uint64_t)(1000 + i) * 0xD1B54A32D192ED03ULL);
    rng_next(&rds[i].rng);
  }
  for (i = 0; i < g_publishers; i++) {
    pbs[i].idx = i;
    pbs[i].c = conn_new(g_writers + g_readers + i, "publisher");
    pbs[i].rng = g_seed ^ ((uint64_t)(2000 + i) * 0xA24BAED4963EE407ULL);
    rng_next(&pbs[i].rng);
  }
  if (g_profile == P_SCHEMA) {
    sch_conn = conn_new(g_writers + g_readers + g_publishers, "schema");
  }

  if (g_resume) {
    prepare_resume(wks);
  } else {
    create_schema();
  }

  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

  t_start = mono_ns();
  deadline = t_start + (int64_t)(duration * 1e9);
  for (i = 0; i < g_writers; i++) {
    if (pthread_create(&wks[i].th, NULL, writer_main, &wks[i]) != 0) {
      fail_run(1, "cannot start writer %d", i);
      break;
    }
    wks[i].started = 1;
  }
  for (i = 0; i < g_readers && !g_stop; i++) {
    if (pthread_create(&rds[i].th, NULL, reader_main, &rds[i]) != 0) {
      fail_run(1, "cannot start reader %d", i);
      break;
    }
    rds[i].started = 1;
  }
  for (i = 0; i < g_publishers && !g_stop; i++) {
    if (pthread_create(&pbs[i].th, NULL, publisher_main, &pbs[i]) != 0) {
      fail_run(1, "cannot start publisher %d", i);
      break;
    }
    pbs[i].started = 1;
  }
  if (sch_conn && !g_stop) {
    if (pthread_create(&sch_th, NULL, schema_main, sch_conn) != 0)
      fail_run(1, "cannot start the schema thread");
    else
      sch_started = 1;
  }

  {
    pthread_t ck_th;
    int ck_started = 0;
    if (g_ckpt_ms > 0 && !g_stop) ck_started = pthread_create(&ck_th, NULL, checkpointer_main, NULL) == 0;
    while (!g_stop && mono_ns() < deadline) nap_ns(100000000LL);
    g_stop = 1;
    if (ck_started) pthread_join(ck_th, NULL);
  }

  for (i = 0; i < g_writers; i++) {
    if (wks[i].started) pthread_join(wks[i].th, NULL);
  }
  for (i = 0; i < g_readers; i++) {
    if (rds[i].started) pthread_join(rds[i].th, NULL);
  }
  for (i = 0; i < g_publishers; i++) {
    if (pbs[i].started) pthread_join(pbs[i].th, NULL);
  }
  if (sch_started) pthread_join(sch_th, NULL);

  for (i = 0; i < g_writers; i++) {
    tot_tx += wks[i].c->tot.tx;
    tot_rows += wks[i].c->tot.rows;
    tot_busy += wks[i].c->tot.busy;
    tot_errors += wks[i].c->tot.errors;
    tot_rb += wks[i].c->tot.rolled_back;
    tot_ref += wks[i].c->tot.refusals;
    oracle_written += wks[i].oracle_lines - wks[i].lines0;
  }
  for (i = 0; i < g_readers; i++) {
    tot_reads += rds[i].c->tot.tx;
    tot_busy += rds[i].c->tot.busy;
    tot_errors += rds[i].c->tot.errors;
  }
  for (i = 0; i < g_publishers; i++) {
    tot_pub += pbs[i].c->tot.tx;
    tot_busy += pbs[i].c->tot.busy;
    tot_errors += pbs[i].c->tot.errors;
  }
  if (sch_conn) {
    tot_sch = sch_conn->tot.tx;
    tot_busy += sch_conn->tot.busy;
    tot_errors += sch_conn->tot.errors;
  }

  pthread_mutex_lock(&g_io);
  fclose(g_metrics);
  fclose(g_errors);
  if (g_schema_log) fclose(g_schema_log);
  pthread_mutex_unlock(&g_io);

  fprintf(stderr,
          "soakd: mode=%s profile=%s journal=%s index=%d fullfsync=%d resume=%d seconds=%.1f writers=%d "
          "readers=%d publishers=%d rate=%g seed=%llu writer_tx=%llu rows=%llu reader_ops=%llu "
          "publisher_ops=%llu schema_ops=%llu rolled_back=%llu expected_refusals=%llu busy=%llu "
          "errors=%llu oracle_lines=%llu exit=%d\n",
          g_immu ? "immu" : "plain", prof_name[g_profile], g_wal ? "wal" : "delete", g_index, g_fullfsync,
          g_resume, (double)(mono_ns() - t_start) / 1e9, g_writers, g_readers, g_publishers, rate, seed,
          (unsigned long long)tot_tx, (unsigned long long)tot_rows, (unsigned long long)tot_reads,
          (unsigned long long)tot_pub, (unsigned long long)tot_sch, (unsigned long long)tot_rb,
          (unsigned long long)tot_ref, (unsigned long long)tot_busy, (unsigned long long)tot_errors,
          (unsigned long long)oracle_written, g_exit_code);
  fprintf(stderr,
          "soakd-diag: autockpt=%ld checkpointer_ms=%ld temp_store=%s tx=%llu slow_over_100ms=%llu "
          "slow_avg_ms begin=%.1f body=%.1f commit=%.1f max_ms begin=%.1f body=%.1f commit=%.1f "
          "ckpts=%llu ckpt_restarts=%llu ckpt_avg_ms=%.1f ckpt_max_ms=%.1f\n",
          g_autockpt, g_ckpt_ms, g_temp_mem ? "memory" : "default", (unsigned long long)g_diag.all,
          (unsigned long long)g_diag.slow, g_diag.slow ? g_diag.begin_ns / 1e6 / g_diag.slow : 0.0,
          g_diag.slow ? g_diag.body_ns / 1e6 / g_diag.slow : 0.0,
          g_diag.slow ? g_diag.commit_ns / 1e6 / g_diag.slow : 0.0, g_diag.max_begin / 1e6, g_diag.max_body / 1e6,
          g_diag.max_commit / 1e6, (unsigned long long)g_diag.ckpts, (unsigned long long)g_diag.ckpt_restarts,
          g_diag.ckpts ? g_diag.ckpt_ns / 1e6 / g_diag.ckpts : 0.0, g_diag.ckpt_max / 1e6);
  return g_exit_code;
}
