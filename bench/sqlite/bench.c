/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * SQLite side of the immu-sqlite vs immudb benchmark.
 *
 * Runs a fixed workload against plain SQLite and against immu-sqlite and
 * prints one JSON object per line (engine x workload) to stdout. The Go
 * driver in bench/immudb/ runs the same workload against immudb and prints
 * the same shape. Errors go to stderr with a non-zero exit.
 *
 * Build (from the repository root; needs build/sqlite3.o from the Makefile):
 *
 *   make build/sqlite3.o
 *   cc -std=c99 -O2 -g -Wall -Wextra -DSQLITE_CORE -Isrc \
 *      -Ibuild/sqlite-amalgamation-3540100 \
 *      src/immu.c src/immu_verify.c bench/sqlite/bench.c build/sqlite3.o \
 *      -o build/bench_sqlite
 *
 * Run:
 *
 *   build/bench_sqlite -dir build/bench-data
 *   build/bench_sqlite -dir build/bench-data -n1 50 -batches 5 -batch-size 10 -reads 200
 *
 * Flags (defaults): -engines sqlite-wal,sqlite-delete,immu-sqlite-wal,immu-sqlite-delete,
 *                            immu-sqlite-idx-wal,immu-sqlite-idx-delete
 *   -workloads insert_single,insert_batch,update_single,read_point,state,prove_row,verify_row,
 *              verify_row_keytable,verify_row_memo,prove_latest,verify_latest,prove_absent,
 *              alter_add_column,enable_existing,audit
 *   -n1 1000 -batches 100 -batch-size 100 -reads 10000 -proofs 2000 -dir (required)
 *   -legacy-rows 20000 (enable_existing) -alters 20 (alter_add_column)
 *   -fullfsync 0|1 (default 1): PRAGMA fullfsync and checkpoint_fullfsync on
 *     every connection. On macOS synchronous=FULL alone uses fsync(), which
 *     does not flush the drive cache; immudb (Go os.File.Sync) uses
 *     F_FULLFSYNC, so 1 is the fair setting there. No effect off macOS.
 *   -pragma "<sql>" (default none): diagnostic only, run on every engine
 *     after journal_mode/synchronous and before setup, echoed in notes;
 *     not part of the shared benchmark spec
 *
 * Setup, untimed, as an application would do it: CREATE TABLE orders ... STRICT,
 * then for immu-sqlite SELECT immu_init('bench') and SELECT immu_enable('orders')
 * (versioned). The enable is one immudb transaction (catalog entries only, the
 * table is empty); its time is in the notes (enable_orders_ms).
 * The immu-sqlite-idx-* engines are the same as immu-sqlite-* except that they
 * call SELECT immu_init('bench', '{"index": true}'): the current-value index
 * (decisions phase3-4 §5-§7) is maintained in the write path from the first
 * transaction, so every workload also measures the index's cost.
 *
 * Workloads, in this order on one fresh database file per engine:
 *   insert_single  n1 autocommit INSERTs, ids 1..n1
 *   insert_batch   batches x (BEGIN; batch-size INSERTs; COMMIT), ids after n1
 *   update_single  n1 autocommit UPDATEs of total for ids 1..n1
 *   read_point     reads point SELECTs, ids cycling over all rows
 *   state          proofs x SELECT immu_state(), signed (immu-sqlite only)
 *   prove_row      proofs x SELECT immu_verifiable_sql_get('orders', id, since)
 *                  for pseudo-random existing ids (splitmix64, fixed seed, the
 *                  same sequence as bench/immudb), signed; since is the
 *                  previous proof's target (0 for the first), as a client
 *                  advancing its trusted state would ask (immu-sqlite only)
 *   verify_row     immu_verify_sql_entry() on the prove_row messages, in the
 *                  same order and trusted-state chain, with the expected row
 *                  and the signer's public key; timed alone (immu-sqlite only)
 *   verify_row_keytable  as verify_row with an immu_verify_cache for the pinned
 *                  key without memo (IMMU_CACHE_NO_MEMO): every signature is
 *                  checked, with the key's precomputed table; the cache is
 *                  built once, untimed (its time is in the notes)
 *   verify_row_memo  as verify_row_keytable with the memo on: a signature
 *                  already verified under the key is not checked again (the
 *                  prove_row messages mostly carry the same signed state;
 *                  memo hits are in the notes)
 *   prove_latest   proofs x SELECT immu_verifiable_latest('orders', id, trusted)
 *                  for the same pseudo-random existing ids, signed; trusted is
 *                  the previous answer's state (0 for the first). Index engines
 *                  answer with an index proof, the others with a signed latest
 *                  claim (immu-sqlite only)
 *   verify_latest  immu_verify_latest() on the prove_latest answers in order,
 *                  with the expected row: IMMU_REQUIRE_PROOF on index engines
 *                  (strength must be PROVEN), no flag on the others (strength
 *                  must be CLAIMED); timed alone (immu-sqlite only)
 *   prove_absent   (index engines only) proofs x immu_verifiable_latest for
 *                  ids that were never written (above max(id)), each verified
 *                  untimed with IMMU_REQUIRE_PROOF as absent; verification
 *                  latency is in the notes
 *   alter_add_column  alters x ALTER TABLE orders ADD COLUMN noteK TEXT, each its
 *                  own autocommit transaction; immu-sqlite through
 *                  SELECT immu_alter('orders', '<that ALTER>')
 *   enable_existing  (immu-sqlite only) a separate table legacy(id INTEGER
 *                  PRIMARY KEY, customer TEXT, total REAL) STRICT is filled with
 *                  legacy-rows rows in one untimed transaction, then timed:
 *                  immu_enable('legacy', 'versioned', '{"backfill":"chunked"}')
 *                  and SELECT immu_backfill('legacy') in autocommit until it
 *                  returns 0; latency per call. Warns on stderr if that left
 *                  empty immudb transactions (an extension bug, see below)
 *   audit          (immu-sqlite only, if the build has immu_audit) one
 *                  SELECT count(*) FROM immu_audit over the whole ledger; must be 0
 * These three run after the proof workloads so that the earlier workloads see
 * the same data as before, in the order listed whatever the -workloads order.
 * Proof workloads are skipped (no output line) for plain SQLite engines, and
 * prove_absent for immu engines without the index.
 * For them the immu-sqlite engines get an in-process ECDSA P-256 test signer
 * (immu_ecdsa_make_key/immu_ecdsa_sign through immu_set_signer) whose public
 * key is pinned with immu_pin_signer right after immu_init. Signing is not on
 * the write path, so the write workloads are unaffected.
 * Each transaction (or query) is timed individually with CLOCK_MONOTONIC;
 * p50_ms/p99_ms are nearest-rank percentiles of those timings.
 */
#define _POSIX_C_SOURCE 200809L

#include "immu.h"
#include "immu_verify.h"
#include "sqlite3.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

/* ---- helpers ------------------------------------------------------------------- */

static void die(const char *fmt, ...) {
  va_list ap;
  fprintf(stderr, "bench_sqlite: ");
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fprintf(stderr, "\n");
  exit(1);
}

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void exec_or_die(sqlite3 *db, const char *sql) {
  char *e = 0;
  if (sqlite3_exec(db, sql, 0, 0, &e) != SQLITE_OK) die("%s: %s", sql, e ? e : sqlite3_errmsg(db));
}

static sqlite3_stmt *prep(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st = 0;
  if (sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &st, 0) != SQLITE_OK)
    die("prepare %s: %s", sql, sqlite3_errmsg(db));
  return st;
}

static void step_done(sqlite3 *db, sqlite3_stmt *st) {
  int rc = sqlite3_step(st);
  if (rc != SQLITE_DONE) die("step %s: %d %s", sqlite3_sql(st), rc, sqlite3_errmsg(db));
  sqlite3_reset(st);
}

static sqlite3_int64 one_int(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st = 0;
  sqlite3_int64 v;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) != SQLITE_OK) die("prepare %s: %s", sql, sqlite3_errmsg(db));
  if (sqlite3_step(st) != SQLITE_ROW) die("%s: no row: %s", sql, sqlite3_errmsg(db));
  v = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return v;
}

static long long file_size(const char *path) {
  struct stat sb;
  return stat(path, &sb) == 0 ? (long long)sb.st_size : 0;
}

static long long bytes_on_disk(const char *path) {
  char p[2048];
  long long n = file_size(path);
  snprintf(p, sizeof p, "%s-wal", path);
  n += file_size(p);
  snprintf(p, sizeof p, "%s-journal", path);
  n += file_size(p);
  return n;
}

static void remove_db(const char *path) {
  static const char *sfx[] = {"", "-wal", "-journal", "-shm"};
  char p[2048];
  size_t i;
  for (i = 0; i < sizeof sfx / sizeof *sfx; i++) {
    snprintf(p, sizeof p, "%s%s", path, sfx[i]);
    if (remove(p) != 0 && errno != ENOENT) die("cannot remove %s: %s", p, strerror(errno));
  }
}

static int cmp_double(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return x < y ? -1 : x > y;
}

/* Nearest-rank percentile of sorted values: the value at rank ceil(p/100 * n),
   1-based, with p in whole percent (integer math, no rounding error). */
static double pct(const double *v, long n, long p) {
  long rank;
  if (n <= 0) return 0;
  rank = (p * n + 99) / 100;
  if (rank < 1) rank = 1;
  if (rank > n) rank = n;
  return v[rank - 1];
}

static void json_str(const char *s) {
  putchar('"');
  for (; *s; s++) {
    if (*s == '"' || *s == '\\') printf("\\%c", *s);
    else if ((unsigned char)*s < 0x20) printf("\\u%04x", (unsigned char)*s);
    else putchar(*s);
  }
  putchar('"');
}

/* ---- configuration ---------------------------------------------------------------- */

static long g_n1 = 1000, g_batches = 100, g_batch_size = 100, g_reads = 10000, g_proofs = 2000;
static long g_legacy_rows = 20000, g_alters = 20;
static const char *g_dir = 0;
static const char *g_pragma = "";
static int g_fullfsync = 1; /* diagnostic only: extra SQL run on every engine after setup */
static char g_engines[512] =
    "sqlite-wal,sqlite-delete,immu-sqlite-wal,immu-sqlite-delete,immu-sqlite-idx-wal,immu-sqlite-idx-delete";
static char g_workloads[1024] =
    "insert_single,insert_batch,update_single,read_point,state,prove_row,verify_row,verify_row_keytable,"
    "verify_row_memo,prove_latest,verify_latest,prove_absent,alter_add_column,enable_existing,audit";

static int in_list(const char *list, const char *name) {
  size_t n = strlen(name);
  const char *p = list;
  while ((p = strstr(p, name)) != 0) {
    if ((p == list || p[-1] == ',') && (p[n] == 0 || p[n] == ',')) return 1;
    p += n;
  }
  return 0;
}

static void check_list(const char *list, const char *const *known, const char *what) {
  char buf[512], *tok;
  size_t i;
  snprintf(buf, sizeof buf, "%s", list);
  for (tok = strtok(buf, ","); tok; tok = strtok(0, ",")) {
    for (i = 0; known[i]; i++)
      if (strcmp(tok, known[i]) == 0) break;
    if (!known[i]) die("unknown %s '%s'", what, tok);
  }
}

static long parse_long(const char *flag, const char *s) {
  char *end;
  long v = strtol(s, &end, 10);
  if (*s == 0 || *end != 0 || v < 0) die("%s: bad value '%s'", flag, s);
  return v;
}

static void parse_args(int argc, char **argv) {
  static const char *const engines[] = {"sqlite-wal",          "sqlite-delete",          "immu-sqlite-wal",
                                        "immu-sqlite-delete",  "immu-sqlite-idx-wal",    "immu-sqlite-idx-delete",
                                        0};
  static const char *const workloads[] = {"insert_single", "insert_batch",     "update_single", "read_point",
                                          "state",         "prove_row",        "verify_row",    "verify_row_keytable",
                                          "verify_row_memo", "prove_latest",
                                          "verify_latest", "prove_absent",     "enable_existing",
                                          "alter_add_column", "audit",         0};
  int i;
  for (i = 1; i < argc; i++) {
    const char *f = argv[i];
    if (f[0] == '-' && f[1] == '-') f++;
    if (i + 1 >= argc) die("%s needs a value", argv[i]);
    if (strcmp(f, "-n1") == 0) g_n1 = parse_long(f, argv[++i]);
    else if (strcmp(f, "-batches") == 0) g_batches = parse_long(f, argv[++i]);
    else if (strcmp(f, "-batch-size") == 0) g_batch_size = parse_long(f, argv[++i]);
    else if (strcmp(f, "-reads") == 0) g_reads = parse_long(f, argv[++i]);
    else if (strcmp(f, "-proofs") == 0) g_proofs = parse_long(f, argv[++i]);
    else if (strcmp(f, "-legacy-rows") == 0) g_legacy_rows = parse_long(f, argv[++i]);
    else if (strcmp(f, "-alters") == 0) g_alters = parse_long(f, argv[++i]);
    else if (strcmp(f, "-dir") == 0) g_dir = argv[++i];
    else if (strcmp(f, "-pragma") == 0) g_pragma = argv[++i];
    else if (strcmp(f, "-fullfsync") == 0) {
      const char *v = argv[++i];
      if (strcmp(v, "0") != 0 && strcmp(v, "1") != 0) die("-fullfsync: want 0 or 1, got '%s'", v);
      g_fullfsync = v[0] == '1';
    }
    else if (strcmp(f, "-engines") == 0) snprintf(g_engines, sizeof g_engines, "%s", argv[++i]);
    else if (strcmp(f, "-workloads") == 0) snprintf(g_workloads, sizeof g_workloads, "%s", argv[++i]);
    else die("unknown flag %s", argv[i]);
  }
  if (!g_dir) die("-dir is required");
  check_list(g_engines, engines, "engine");
  check_list(g_workloads, workloads, "workload");
}

/* ---- engines ------------------------------------------------------------------------ */

/* In-process test signer for the proof workloads: one P-256 key per process. */
static struct {
  uint8_t priv[32], pub[IMMU_P256_PUBKEY_SIZE];
  int ready;
  long calls;
} g_key;

static int bench_signer(void *ctx, const uint8_t digest[32], uint8_t *sig, size_t *sig_len, uint8_t pub[65]) {
  (void)ctx;
  g_key.calls++;
  *sig_len = immu_ecdsa_sign(g_key.priv, digest, sig);
  memcpy(pub, g_key.pub, sizeof g_key.pub);
  return *sig_len ? 0 : 1;
}

static int latest_workloads(void) {
  return in_list(g_workloads, "prove_latest") || in_list(g_workloads, "verify_latest") ||
         in_list(g_workloads, "prove_absent");
}

static int proof_workloads(void) {
  return in_list(g_workloads, "state") || in_list(g_workloads, "prove_row") || in_list(g_workloads, "verify_row") ||
         in_list(g_workloads, "verify_row_keytable") || in_list(g_workloads, "verify_row_memo") ||
         latest_workloads();
}

typedef struct {
  const char *engine;
  int immu;
  int index;           /* immu_init with '{"index": true}' */
  const char *journal; /* "wal" or "delete" */
  sqlite3 *db;
  char path[1024];
  char base_notes[512];
  double enable_ms;          /* immu_enable('orders') at setup */
  long long setup_tx;        /* _immu_tx rows after setup (the enable transaction) */
  long long setup_catalog;   /* catalog entries (table_id IS NULL) after setup */
} engine_t;

static void open_engine(engine_t *e) {
  sqlite3_stmt *st;
  const char *mode;
  snprintf(e->path, sizeof e->path, "%s/%s.db", g_dir, e->engine);
  remove_db(e->path);
  if (sqlite3_open(e->path, &e->db) != SQLITE_OK) die("cannot open %s", e->path);
  if (e->immu && immu_register(e->db) != SQLITE_OK) die("immu_register failed");

  st = 0;
  if (sqlite3_prepare_v2(e->db, strcmp(e->journal, "wal") == 0 ? "PRAGMA journal_mode = WAL" : "PRAGMA journal_mode = DELETE",
                         -1, &st, 0) != SQLITE_OK ||
      sqlite3_step(st) != SQLITE_ROW)
    die("journal_mode: %s", sqlite3_errmsg(e->db));
  mode = (const char *)sqlite3_column_text(st, 0);
  if (!mode || strcmp(mode, e->journal) != 0) die("journal_mode is %s, wanted %s", mode ? mode : "?", e->journal);
  sqlite3_finalize(st);
  exec_or_die(e->db, "PRAGMA synchronous = FULL");
  if (one_int(e->db, "PRAGMA synchronous") != 2) die("synchronous is not FULL");
  exec_or_die(e->db, g_fullfsync ? "PRAGMA fullfsync = ON; PRAGMA checkpoint_fullfsync = ON"
                                 : "PRAGMA fullfsync = OFF; PRAGMA checkpoint_fullfsync = OFF");
  if (one_int(e->db, "PRAGMA fullfsync") != g_fullfsync ||
      one_int(e->db, "PRAGMA checkpoint_fullfsync") != g_fullfsync)
    die("fullfsync pragmas did not take effect");

  if (*g_pragma) exec_or_die(e->db, g_pragma);
  if (e->immu) exec_or_die(e->db, e->index ? "SELECT immu_init('bench', '{\"index\": true}')" : "SELECT immu_init('bench')");
  if (e->immu && one_int(e->db, "SELECT coalesce((SELECT value FROM _immu_meta WHERE key = 'index'), 0)") != e->index)
    die("%s: _immu_meta index is not %d after immu_init", e->engine, e->index);
  if (e->immu && proof_workloads()) {
    char pin[200];
    int j, o;
    if (!g_key.ready && !immu_ecdsa_make_key(g_key.priv, g_key.pub)) die("immu_ecdsa_make_key failed");
    g_key.ready = 1;
    if (immu_set_signer(e->db, bench_signer, 0) != SQLITE_OK) die("immu_set_signer failed");
    o = snprintf(pin, sizeof pin, "SELECT immu_pin_signer(x'");
    for (j = 0; j < IMMU_P256_PUBKEY_SIZE; j++) o += snprintf(pin + o, sizeof pin - (size_t)o, "%02x", g_key.pub[j]);
    snprintf(pin + o, sizeof pin - (size_t)o, "')");
    exec_or_die(e->db, pin);
  }
  exec_or_die(e->db, "CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT");
  if (e->immu) {
    char en[64] = "";
    double t0 = now_s();
    sqlite3_int64 tid = one_int(e->db, "SELECT immu_enable('orders')");
    e->enable_ms = (now_s() - t0) * 1e3;
    if (tid != 1) die("immu_enable('orders') returned table id %lld, expected 1", (long long)tid);
    e->setup_tx = one_int(e->db, "SELECT count(*) FROM _immu_tx");
    e->setup_catalog = one_int(e->db, "SELECT count(*) FROM _immu_entries WHERE table_id IS NULL");
    if (e->setup_tx != 1) die("immu_enable('orders'): %lld transactions, expected 1", e->setup_tx);
    snprintf(en, sizeof en, " enable_orders_ms=%.3f", e->enable_ms);
    snprintf(e->base_notes, sizeof e->base_notes,
             "journal_mode=%s synchronous=FULL fullfsync=%s sqlite=%s immu=versioned via immu_enable index=%s%s%s%s",
             e->journal, g_fullfsync ? "ON" : "OFF", sqlite3_libversion(), e->index ? "on" : "off", en,
             *g_pragma ? " extra_sql=" : "", g_pragma);
  } else {
    snprintf(e->base_notes, sizeof e->base_notes, "journal_mode=%s synchronous=FULL fullfsync=%s sqlite=%s%s%s",
             e->journal, g_fullfsync ? "ON" : "OFF", sqlite3_libversion(), *g_pragma ? " extra_sql=" : "", g_pragma);
  }
}

/* ---- reporting ---------------------------------------------------------------------- */

static double *g_lat;
static void shadow_notes(engine_t *e, char *out, size_t n);

static void report(engine_t *e, const char *workload, long ops, long txs, double seconds, long nlat,
                   const char *extra_notes) {
  char notes[2048], shadow[1024] = "";
  qsort(g_lat, (size_t)nlat, sizeof *g_lat, cmp_double);
  if (e->immu) shadow_notes(e, shadow, sizeof shadow);
  snprintf(notes, sizeof notes, "%s%s%s%s%s", e->base_notes, extra_notes && *extra_notes ? "; " : "",
           extra_notes ? extra_notes : "", *shadow ? "; " : "", shadow);
  printf("{\"engine\":");
  json_str(e->engine);
  printf(",\"fullfsync\":%s,\"workload\":", g_fullfsync ? "true" : "false");
  json_str(workload);
  printf(",\"ops\":%ld,\"txs\":%ld,\"seconds\":%.6f,\"ops_per_sec\":%.3f,\"txs_per_sec\":%.3f,"
         "\"p50_ms\":%.4f,\"p99_ms\":%.4f,\"bytes_on_disk\":%lld,\"notes\":",
         ops, txs, seconds, seconds > 0 ? (double)ops / seconds : 0.0, seconds > 0 ? (double)txs / seconds : 0.0,
         pct(g_lat, nlat, 50) * 1e3, pct(g_lat, nlat, 99) * 1e3, bytes_on_disk(e->path));
  json_str(notes);
  printf("}\n");
  fflush(stdout);
}

/* Shadow-table share of the file. dbstat gives exact pages when compiled in;
   otherwise fall back to the payload bytes stored in the shadow tables. */
static void shadow_notes(engine_t *e, char *out, size_t n) {
  sqlite3_stmt *st = 0;
  long long disk = bytes_on_disk(e->path);
  if (sqlite3_prepare_v2(e->db, "SELECT sum(pgsize) FROM dbstat WHERE name LIKE '\\_immu%' ESCAPE '\\'", -1, &st,
                         0) == SQLITE_OK &&
      sqlite3_step(st) == SQLITE_ROW) {
    long long b = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);
    snprintf(out, n, "shadow_tables_bytes=%lld (%.1f%% of bytes_on_disk, dbstat pages)", b,
             disk ? 100.0 * (double)b / (double)disk : 0.0);
    return;
  }
  sqlite3_finalize(st);
  {
    long long b = one_int(e->db,
                          "SELECT (SELECT coalesce(sum(length(key) + coalesce(length(md),0) + length(value)"
                          " + length(hvalue) + 16), 0) FROM _immu_entries)"
                          " + (SELECT coalesce(sum(length(owner) + length(bl_root) + length(prev_alh)"
                          " + coalesce(length(eh),0) + coalesce(length(alh),0) + 24), 0) FROM _immu_tx)"
                          " + (SELECT coalesce(sum(length(hash) + 16), 0) FROM _immu_nodes)");
    long long live = one_int(e->db, "SELECT coalesce(sum(length(customer) + 16), 0) FROM orders");
    long long idx_rows = one_int(e->db, "SELECT count(*) FROM _immu_index");
    long long idx_bytes = one_int(e->db, "SELECT coalesce(sum(length(data) + 8), 0) FROM _immu_index");
    snprintf(out, n,
             "dbstat not compiled in; shadow payload estimate=%lld bytes (%.1f%% of bytes_on_disk; payload only,"
             " excludes the _immu_entries_key index, _immu_index and page overhead), orders payload estimate=%lld bytes;"
             " _immu_index rows=%lld payload estimate=%lld bytes",
             b, disk ? 100.0 * (double)b / (double)disk : 0.0, live, idx_rows, idx_bytes);
  }
}

/* ---- workloads ---------------------------------------------------------------------- */

static void bind_row(sqlite3 *db, sqlite3_stmt *ins, long id) {
  char cust[64];
  snprintf(cust, sizeof cust, "customer-%ld", id);
  if (sqlite3_bind_int64(ins, 1, id) != SQLITE_OK ||
      sqlite3_bind_text(ins, 2, cust, -1, SQLITE_TRANSIENT) != SQLITE_OK ||
      sqlite3_bind_double(ins, 3, (double)id * 1.5) != SQLITE_OK)
    die("bind: %s", sqlite3_errmsg(db));
}

/* ---- proof workloads (immu-sqlite only) --------------------------------------------- */

/* splitmix64 with a fixed seed: the same id sequence as bench/immudb. */
#define PROOF_SEED 20261115ULL
static uint64_t g_rng;
static uint64_t splitmix64(void) {
  uint64_t z = (g_rng += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

typedef struct {
  uint8_t *pb;
  size_t n;
  long id;
} proof_t;

/* What the verifier expects for row id: the bench workload's own values,
   independent of the database. total = id*1.5, plus 1.0 if update_single
   updated it. */
typedef struct {
  immu_expect e;
  immu_key_column pkc;
  immu_value pk;
  immu_column_value row[3];
  char cust[64];
} expect_buf;

static void build_expect(expect_buf *x, long id, int updated) {
  memset(x, 0, sizeof *x);
  snprintf(x->cust, sizeof x->cust, "customer-%ld", id);
  x->pkc.col_id = 1;
  x->pkc.type = IMMU_V_INTEGER;
  x->pk.type = IMMU_V_INTEGER;
  x->pk.i = id;
  x->row[0].col_id = 1;
  x->row[0].v.type = IMMU_V_INTEGER;
  x->row[0].v.i = id;
  x->row[1].col_id = 2;
  x->row[1].v.type = IMMU_V_VARCHAR;
  x->row[1].v.p = (const uint8_t *)x->cust;
  x->row[1].v.n = strlen(x->cust);
  x->row[2].col_id = 3;
  x->row[2].v.type = IMMU_V_FLOAT;
  x->row[2].v.f = (double)id * 1.5 + (updated ? 1.0 : 0.0);
  x->e.db_name = "bench";
  x->e.public_key = g_key.pub;
  x->e.public_key_len = IMMU_P256_PUBKEY_SIZE;
  x->e.db_id = 1;
  x->e.table_id = 1;
  x->e.pk_cols = &x->pkc;
  x->e.pk = &x->pk;
  x->e.pk_count = 1;
  x->e.row = x->row;
  x->e.row_count = 3;
  x->e.deleted = 0;
}

/* g_proofs proofs of pseudo-random rows 1..nrows, each with prove_since_tx =
   the previous proof's target. Latencies (the SQL call only) go to g_lat.
   Each message is then checked (untimed) with immu_verify_sql_entry to get
   the next trusted state, as a client would. Returns the wall time. */
static double gen_proofs(engine_t *e, proof_t *pr, long nrows, long updated_upto, long *bytes, uint64_t *last_target) {
  sqlite3 *db = e->db;
  sqlite3_stmt *st = prep(db, "SELECT immu_verifiable_sql_get('orders', ?1, ?2)");
  immu_state trusted, next;
  expect_buf x;
  double t0, t1, start;
  long i;
  memset(&trusted, 0, sizeof trusted);
  g_rng = PROOF_SEED;
  *bytes = 0;
  start = now_s();
  for (i = 0; i < g_proofs; i++) {
    long id = (long)(splitmix64() % (uint64_t)nrows) + 1;
    const void *b;
    int rc;
    sqlite3_bind_int64(st, 1, id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)trusted.tx_id);
    t0 = now_s();
    rc = sqlite3_step(st);
    b = sqlite3_column_blob(st, 0);
    t1 = now_s();
    if (rc != SQLITE_ROW || sqlite3_column_type(st, 0) != SQLITE_BLOB)
      die("prove_row: id %ld: %s", id, sqlite3_errmsg(db));
    g_lat[i] = t1 - t0;
    pr[i].id = id;
    pr[i].n = (size_t)sqlite3_column_bytes(st, 0);
    pr[i].pb = malloc(pr[i].n);
    if (!pr[i].pb) die("out of memory");
    memcpy(pr[i].pb, b, pr[i].n);
    sqlite3_reset(st);
    *bytes += (long)pr[i].n;
    build_expect(&x, id, id <= updated_upto);
    if (!immu_verify_sql_entry(pr[i].pb, pr[i].n, &x.e, &trusted, &next))
      die("prove_row: proof %ld (id %ld, since %llu) does not verify: %s", i, id,
          (unsigned long long)trusted.tx_id, immu_verify_last_error());
    trusted = next;
  }
  t1 = now_s();
  sqlite3_finalize(st);
  *last_target = trusted.tx_id;
  return t1 - start;
}

static void run_proofs(engine_t *e, int ran_insert_single, int ran_update) {
  sqlite3 *db = e->db;
  long nrows = (long)one_int(db, "SELECT count(*) FROM orders");
  sqlite3_int64 max_id = one_int(db, "SELECT coalesce(max(id), 0) FROM orders");
  long updated_upto = ran_insert_single && ran_update ? g_n1 : 0;
  proof_t *pr = 0;
  long i, bytes = 0;
  uint64_t last_target = 0;
  double t0, t1, start;
  char notes[1024];

  if (nrows != max_id) die("proof workloads: ids are not dense 1..%lld (%ld rows)", (long long)max_id, nrows);
  if (nrows == 0) die("proof workloads: no rows; run the write workloads first");
  if (g_proofs <= 0) return;

  if (in_list(g_workloads, "state")) {
    sqlite3_stmt *st = prep(db, "SELECT immu_state()");
    long calls0 = g_key.calls;
    start = now_s();
    for (i = 0; i < g_proofs; i++) {
      int rc;
      t0 = now_s();
      rc = sqlite3_step(st);
      if (rc != SQLITE_ROW || sqlite3_column_type(st, 0) != SQLITE_BLOB || sqlite3_column_bytes(st, 0) < 40)
        die("state: %s", sqlite3_errmsg(db));
      bytes += sqlite3_column_bytes(st, 0);
      sqlite3_reset(st);
      g_lat[i] = now_s() - t0;
    }
    t1 = now_s();
    sqlite3_finalize(st);
    /* The extension memoizes signatures by digest: with no new transaction
       every call targets the same state, so it signs (and self-checks) once. */
    if (g_key.calls - calls0 < 1 || g_key.calls - calls0 > g_proofs)
      die("state: %ld signer calls for %ld states", g_key.calls - calls0, g_proofs);
    snprintf(notes, sizeof notes,
             "SELECT immu_state(), signed: in-process ECDSA P-256 signer (immu_ecdsa_sign), pinned key; the extension"
             " recomputes the last tx header (tx_compute); signatures are memoized by digest (%ld signer calls);"
             " mean %.1f bytes",
             g_key.calls - calls0, (double)bytes / (double)g_proofs);
    report(e, "state", g_proofs, 0, t1 - start, g_proofs, notes);
  }

  if (in_list(g_workloads, "prove_row") || in_list(g_workloads, "verify_row") ||
      in_list(g_workloads, "verify_row_keytable") || in_list(g_workloads, "verify_row_memo")) {
    double secs;
    pr = calloc((size_t)g_proofs, sizeof *pr);
    if (!pr) die("out of memory");
    secs = gen_proofs(e, pr, nrows, updated_upto, &bytes, &last_target);
    if (in_list(g_workloads, "prove_row")) {
      /* seconds = sum of the timed calls; the untimed client-side verification
         that advances the trusted state is excluded */
      double sum = 0;
      for (i = 0; i < g_proofs; i++) sum += g_lat[i];
      snprintf(notes, sizeof notes,
               "SELECT immu_verifiable_sql_get('orders', id, since), signed; %ld pseudo-random ids of %ld"
               " (splitmix64 seed %llu); since = previous proof's target (first 0), last target tx %llu;"
               " mean %.1f bytes; seconds = sum of call latencies (wall incl. untimed verification %.3f s)",
               g_proofs, nrows, (unsigned long long)PROOF_SEED, (unsigned long long)last_target,
               (double)bytes / (double)g_proofs, secs);
      report(e, "prove_row", g_proofs, 0, sum, g_proofs, notes);
    }
  }

  if (in_list(g_workloads, "verify_row")) {
    immu_state trusted, next;
    expect_buf x;
    memset(&trusted, 0, sizeof trusted);
    start = now_s();
    for (i = 0; i < g_proofs; i++) {
      int ok;
      build_expect(&x, pr[i].id, pr[i].id <= updated_upto);
      t0 = now_s();
      ok = immu_verify_sql_entry(pr[i].pb, pr[i].n, &x.e, &trusted, &next);
      g_lat[i] = now_s() - t0;
      if (!ok) die("verify_row: proof %ld (id %ld): %s", i, pr[i].id, immu_verify_last_error());
      trusted = next;
    }
    t1 = now_s();
    if (trusted.tx_id != last_target) die("verify_row: final state %llu, expected %llu",
                                          (unsigned long long)trusted.tx_id, (unsigned long long)last_target);
    snprintf(notes, sizeof notes,
             "immu_verify_sql_entry on the prove_row messages in order: strict protobuf decode, signature"
             " (ECDSA P-256 verify, pinned key, %s, no cache), dual proof from the previous state (first: none,"
             " trust on first use), Eh rebuild from the tx entries, inclusion, expected row; SHA-256 %s; wall"
             " includes building the expectation (untimed per op)",
             immu_ecdsa_impl(), immu_sha256_impl());
    report(e, "verify_row", g_proofs, 0, t1 - start, g_proofs, notes);
  }

  /* The same verification through an immu_verify_cache for the pinned key:
     key table only, then key table and memo. */
  {
    static immu_verify_cache cache;
    int memo;
    for (memo = 0; memo < 2; memo++) {
      const char *w = memo ? "verify_row_memo" : "verify_row_keytable";
      immu_state trusted, next;
      expect_buf x;
      double ti;
      if (!in_list(g_workloads, w)) continue;
      ti = now_s();
      if (!immu_verify_cache_init(&cache, g_key.pub, memo ? 0 : IMMU_CACHE_NO_MEMO)) die("%s: cache init", w);
      ti = now_s() - ti;
      memset(&trusted, 0, sizeof trusted);
      start = now_s();
      for (i = 0; i < g_proofs; i++) {
        int ok;
        build_expect(&x, pr[i].id, pr[i].id <= updated_upto);
        x.e.cache = &cache;
        t0 = now_s();
        ok = immu_verify_sql_entry(pr[i].pb, pr[i].n, &x.e, &trusted, &next);
        g_lat[i] = now_s() - t0;
        if (!ok) die("%s: proof %ld (id %ld): %s", w, i, pr[i].id, immu_verify_last_error());
        trusted = next;
      }
      t1 = now_s();
      if (trusted.tx_id != last_target) die("%s: final state %llu, expected %llu", w,
                                            (unsigned long long)trusted.tx_id, (unsigned long long)last_target);
      snprintf(notes, sizeof notes,
               "verify_row through an immu_verify_cache for the pinned key (%s): %s; cache built once, untimed, in"
               " %.3f ms; memo hits %llu of %ld; SHA-256 %s",
               immu_ecdsa_impl(),
               memo ? "precomputed key table and memo of verified (digest, signature) pairs"
                    : "precomputed key table, IMMU_CACHE_NO_MEMO: every signature checked",
               ti * 1e3, (unsigned long long)cache.memo_hits, g_proofs, immu_sha256_impl());
      report(e, w, g_proofs, 0, t1 - start, g_proofs, notes);
    }
  }

  if (pr) {
    for (i = 0; i < g_proofs; i++) free(pr[i].pb);
    free(pr);
  }
}

/* ---- current-value workloads (Phase 4): prove_latest, verify_latest, prove_absent */

/* Expectation for an id that was never written: row NULL, deleted 0. */
static void build_expect_absent(expect_buf *x, long id) {
  build_expect(x, id, 0);
  x->e.row = 0;
  x->e.row_count = 0;
  x->e.deleted = 0;
}

/* g_proofs calls of SELECT immu_verifiable_latest('orders', id, trusted) for
   ids from next_id(); latencies (the SQL call only) to lat. Each answer is
   checked untimed with immu_verify_latest (flags), and trusted becomes the
   answer's state, as a client would advance it. Returns the wall time. */
static double gen_latest(engine_t *e, proof_t *pr, double *lat, int absent, long nrows, long updated_upto,
                         unsigned flags, long *bytes, immu_latest_result *last_out) {
  sqlite3 *db = e->db;
  sqlite3_stmt *st = prep(db, "SELECT immu_verifiable_latest('orders', ?1, ?2)");
  immu_state trusted, next;
  immu_latest_result out;
  expect_buf x;
  double t0, t1, start;
  long i;
  const char *what = absent ? "prove_absent" : "prove_latest";
  memset(&trusted, 0, sizeof trusted);
  memset(&out, 0, sizeof out);
  g_rng = PROOF_SEED;
  *bytes = 0;
  start = now_s();
  for (i = 0; i < g_proofs; i++) {
    /* absent: ids above max(id) = nrows, never written */
    long id = absent ? nrows + 1 + (long)(splitmix64() % 1000000ULL) : (long)(splitmix64() % (uint64_t)nrows) + 1;
    const void *b;
    int rc;
    sqlite3_bind_int64(st, 1, id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)trusted.tx_id);
    t0 = now_s();
    rc = sqlite3_step(st);
    b = sqlite3_column_blob(st, 0);
    t1 = now_s();
    if (rc != SQLITE_ROW || sqlite3_column_type(st, 0) != SQLITE_BLOB)
      die("%s: %s: id %ld: %s", e->engine, what, id, sqlite3_errmsg(db));
    lat[i] = t1 - t0;
    pr[i].id = id;
    pr[i].n = (size_t)sqlite3_column_bytes(st, 0);
    pr[i].pb = malloc(pr[i].n);
    if (!pr[i].pb) die("out of memory");
    memcpy(pr[i].pb, b, pr[i].n);
    sqlite3_reset(st);
    *bytes += (long)pr[i].n;
    if (absent) build_expect_absent(&x, id);
    else build_expect(&x, id, id <= updated_upto);
    if (!immu_verify_latest(pr[i].pb, pr[i].n, &x.e, flags, &trusted, &next, &out))
      die("%s: %s: answer %ld (id %ld, trusted %llu) does not verify: %s", e->engine, what, i, id,
          (unsigned long long)trusted.tx_id, immu_verify_last_error());
    if (out.status != (absent ? IMMU_LATEST_ABSENT : IMMU_LATEST_PRESENT))
      die("%s: %s: id %ld: status %d", e->engine, what, id, (int)out.status);
    if (out.strength != (e->index ? IMMU_LATEST_PROVEN : IMMU_LATEST_CLAIMED))
      die("%s: %s: id %ld: strength %d, expected %s", e->engine, what, id, (int)out.strength,
          e->index ? "PROVEN" : "CLAIMED");
    trusted = next;
  }
  t1 = now_s();
  sqlite3_finalize(st);
  *last_out = out;
  return t1 - start;
}

static void run_latest(engine_t *e, int ran_insert_single, int ran_update) {
  sqlite3 *db = e->db;
  long nrows = (long)one_int(db, "SELECT count(*) FROM orders");
  long updated_upto = ran_insert_single && ran_update ? g_n1 : 0;
  long long last_tx = one_int(db, "SELECT max(tx_id) FROM _immu_tx");
  unsigned flags = e->index ? IMMU_REQUIRE_PROOF : 0;
  const char *strength = e->index ? "PROVEN" : "CLAIMED";
  proof_t *pr;
  double *vlat;
  long i, bytes = 0;
  double t0, t1, start, secs, sum;
  immu_latest_result last;
  char notes[1536];

  if (g_proofs <= 0) return;
  pr = calloc((size_t)g_proofs, sizeof *pr);
  vlat = malloc((size_t)g_proofs * sizeof *vlat);
  if (!pr || !vlat) die("out of memory");

  if (in_list(g_workloads, "prove_latest") || in_list(g_workloads, "verify_latest")) {
    long calls0 = g_key.calls;
    secs = gen_latest(e, pr, g_lat, 0, nrows, updated_upto, flags, &bytes, &last);
    calls0 = g_key.calls - calls0;
    if ((long long)last.state.tx_id != last_tx)
      die("%s: prove_latest: answers are as of tx %llu, last tx is %lld", e->engine,
          (unsigned long long)last.state.tx_id, last_tx);
    if (in_list(g_workloads, "prove_latest")) {
      for (sum = 0, i = 0; i < g_proofs; i++) sum += g_lat[i];
      snprintf(notes, sizeof notes,
               "SELECT immu_verifiable_latest('orders', id, trusted), signed; %ld pseudo-random existing ids of %ld"
               " (splitmix64 seed %llu, same sequence as prove_row); trusted = previous answer's state (first 0, then"
               " S itself, so no consistency proof after the first); S = tx %lld; answer carries %s;"
               " %ld signer calls (state signature memoized by digest%s); mean %.1f bytes; seconds = sum of call"
               " latencies (wall incl. untimed verification %.3f s)",
               g_proofs, nrows, (unsigned long long)PROOF_SEED, last_tx,
               e->index ? "an index proof (MEMBER)" : "a signed latest claim (index off)", calls0,
               e->index ? "" : "; each claim names its key, so one claim signature per call", (double)bytes / (double)g_proofs,
               secs);
      report(e, "prove_latest", g_proofs, 0, sum, g_proofs, notes);
    }
    if (in_list(g_workloads, "verify_latest")) {
      immu_state trusted, next;
      immu_latest_result out;
      expect_buf x;
      memset(&trusted, 0, sizeof trusted);
      start = now_s();
      for (i = 0; i < g_proofs; i++) {
        int ok;
        build_expect(&x, pr[i].id, pr[i].id <= updated_upto);
        t0 = now_s();
        ok = immu_verify_latest(pr[i].pb, pr[i].n, &x.e, flags, &trusted, &next, &out);
        g_lat[i] = now_s() - t0;
        if (!ok) die("%s: verify_latest: answer %ld (id %ld): %s", e->engine, i, pr[i].id, immu_verify_last_error());
        if (out.status != IMMU_LATEST_PRESENT || (int)out.strength != (e->index ? IMMU_LATEST_PROVEN : IMMU_LATEST_CLAIMED))
          die("%s: verify_latest: id %ld: status %d strength %d", e->engine, pr[i].id, (int)out.status, (int)out.strength);
        trusted = next;
      }
      t1 = now_s();
      if ((long long)trusted.tx_id != last_tx) die("%s: verify_latest: final state %llu, expected %lld", e->engine,
                                                   (unsigned long long)trusted.tx_id, last_tx);
      snprintf(notes, sizeof notes,
               "strength=%s; immu_verify_latest(flags=%s) on the prove_latest answers in order: strict decode, signature"
               " of S (pinned key), Alh(state_header) = S, consistency trusted -> S (first: trust on first use), the"
               " immu_verify_sql_entry contract for the latest entry with S as target, expected row, then %s;"
               " SHA-256 %s; wall includes building the expectation (untimed per op)",
               strength, e->index ? "IMMU_REQUIRE_PROOF" : "0",
               e->index ? "the index proof against the root in S's header metadata"
                        : "the signed latest claim (index off: a claim is the signer's statement, not a proof;"
                          " IMMU_REQUIRE_PROOF would reject it)",
               immu_sha256_impl());
      report(e, "verify_latest", g_proofs, 0, t1 - start, g_proofs, notes);
    }
    for (i = 0; i < g_proofs; i++) free(pr[i].pb);
    memset(pr, 0, (size_t)g_proofs * sizeof *pr);
  }

  if (e->index && in_list(g_workloads, "prove_absent")) {
    immu_state trusted, next;
    immu_latest_result out;
    expect_buf x;
    double *sorted;
    secs = gen_latest(e, pr, g_lat, 1, nrows, 0, IMMU_REQUIRE_PROOF, &bytes, &last);
    for (sum = 0, i = 0; i < g_proofs; i++) sum += g_lat[i];
    /* Verification of the same answers, timed apart (reported in notes). */
    memset(&trusted, 0, sizeof trusted);
    for (i = 0; i < g_proofs; i++) {
      int ok;
      build_expect_absent(&x, pr[i].id);
      t0 = now_s();
      ok = immu_verify_latest(pr[i].pb, pr[i].n, &x.e, IMMU_REQUIRE_PROOF, &trusted, &next, &out);
      vlat[i] = now_s() - t0;
      if (!ok || out.status != IMMU_LATEST_ABSENT || out.strength != IMMU_LATEST_PROVEN)
        die("%s: prove_absent: verify id %ld: %s", e->engine, pr[i].id, immu_verify_last_error());
      trusted = next;
    }
    sorted = vlat;
    qsort(sorted, (size_t)g_proofs, sizeof *sorted, cmp_double);
    {
      double vsum = 0;
      for (i = 0; i < g_proofs; i++) vsum += vlat[i];
      snprintf(notes, sizeof notes,
               "SELECT immu_verifiable_latest('orders', id, trusted) for %ld ids never written (max(id) + 1 + r, r <"
               " 1e6, splitmix64 seed %llu); trusted = previous answer's state; S = tx %lld; answer carries no entry and"
               " an ABSENT index proof; mean %.1f bytes; seconds = sum of call latencies (wall incl. untimed verification"
               " %.3f s); verification (immu_verify_latest, IMMU_REQUIRE_PROOF, expect never written, strength=PROVEN)"
               " timed apart: p50 %.4f ms, p99 %.4f ms, %.0f ops/s",
               g_proofs, (unsigned long long)PROOF_SEED, last_tx, (double)bytes / (double)g_proofs, secs,
               pct(sorted, g_proofs, 50) * 1e3, pct(sorted, g_proofs, 99) * 1e3,
               vsum > 0 ? (double)g_proofs / vsum : 0.0);
    }
    report(e, "prove_absent", g_proofs, 0, sum, g_proofs, notes);
    for (i = 0; i < g_proofs; i++) free(pr[i].pb);
  }
  free(vlat);
  free(pr);
}

/* ---- Phase 2 workloads: enable an existing table, ALTER, audit ------------------- */

/* enable_existing (immu-sqlite only): returns the number of immudb
   transactions it produced; *table_id gets legacy's table id. */
static long run_enable_existing(engine_t *e, sqlite3_int64 *table_id) {
  sqlite3 *db = e->db;
  sqlite3_stmt *ins, *en, *bf;
  long long tx0, tx1, entries, catalog0, catalog1;
  long i, k = 0, calls = 0, total = 0;
  double t0, t1, start, enable_s;
  char notes[1024];

  /* Untimed: the existing table and its rows, as an application has them. */
  exec_or_die(db, "CREATE TABLE legacy (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT");
  ins = prep(db, "INSERT INTO legacy (id, customer, total) VALUES (?1, ?2, ?3)");
  exec_or_die(db, "BEGIN");
  for (i = 0; i < g_legacy_rows; i++) {
    bind_row(db, ins, i + 1);
    step_done(db, ins);
  }
  exec_or_die(db, "COMMIT");
  sqlite3_finalize(ins);
  tx0 = one_int(db, "SELECT count(*) FROM _immu_tx");
  catalog0 = one_int(db, "SELECT count(*) FROM _immu_entries WHERE table_id IS NULL");

  en = prep(db, "SELECT immu_enable('legacy', 'versioned', '{\"backfill\":\"chunked\"}')");
  bf = prep(db, "SELECT immu_backfill('legacy')");
  start = now_s();
  t0 = start;
  if (sqlite3_step(en) != SQLITE_ROW) die("enable_existing: immu_enable: %s", sqlite3_errmsg(db));
  *table_id = sqlite3_column_int64(en, 0);
  sqlite3_reset(en);
  g_lat[k++] = enable_s = now_s() - t0;
  for (;;) {
    sqlite3_int64 n;
    t0 = now_s();
    if (sqlite3_step(bf) != SQLITE_ROW) die("enable_existing: immu_backfill: %s", sqlite3_errmsg(db));
    n = sqlite3_column_int64(bf, 0);
    sqlite3_reset(bf);
    g_lat[k++] = now_s() - t0;
    calls++;
    total += (long)n;
    if (n == 0) break;
    if (k >= g_legacy_rows + 2) die("enable_existing: backfill does not finish (%ld calls)", calls);
  }
  t1 = now_s();
  sqlite3_finalize(en);
  sqlite3_finalize(bf);

  tx1 = one_int(db, "SELECT count(*) FROM _immu_tx");
  catalog1 = one_int(db, "SELECT count(*) FROM _immu_entries WHERE table_id IS NULL");
  {
    char q[160];
    snprintf(q, sizeof q, "SELECT count(*) FROM _immu_entries WHERE table_id = %lld", (long long)*table_id);
    entries = one_int(db, q);
  }
  {
    long long empty = one_int(db, "SELECT count(*) FROM _immu_tx t WHERE t.tx_id > 0 AND NOT EXISTS"
                                  " (SELECT 1 FROM _immu_entries x WHERE x.tx_id = t.tx_id)");
    if (empty)
      fprintf(stderr,
              "bench_sqlite: %s: WARNING: enable_existing left %lld immudb transaction(s) with no entries (the final"
              " immu_backfill call, which returned 0, committed one); immudb has no empty transactions, and writes to"
              " ledgered tables fail afterwards in this build\n",
              e->engine, empty);
  }
  if (total != g_legacy_rows) die("enable_existing: backfill examined %ld rows, expected %ld", total, g_legacy_rows);
  if (entries != g_legacy_rows) die("enable_existing: %lld entries for legacy, expected %ld", entries, g_legacy_rows);
  snprintf(notes, sizeof notes,
           "%ld existing rows (filled untimed); immu_enable('legacy', 'versioned', '{\"backfill\":\"chunked\"}')"
           " %.3f ms (%lld catalog entries), then %ld immu_backfill calls in autocommit (last returns 0);"
           " %lld immudb transactions in all; ops = rows, latency per call",
           g_legacy_rows, enable_s * 1e3, catalog1 - catalog0, calls, tx1 - tx0);
  report(e, "enable_existing", g_legacy_rows, (long)(tx1 - tx0), t1 - start, k, notes);
  return (long)(tx1 - tx0);
}

/* alter_add_column: g_alters fresh nullable TEXT columns on orders, one
   autocommit transaction each. Returns the immudb transactions produced. */
static long run_alter(engine_t *e) {
  sqlite3 *db = e->db;
  long long tx0 = e->immu ? one_int(db, "SELECT count(*) FROM _immu_tx") : 0;
  long long cols0 = one_int(db, "SELECT count(*) FROM pragma_table_info('orders')"), cols1;
  long i;
  double t0, t1, start;
  char sql[256], notes[512];
  start = now_s();
  for (i = 0; i < g_alters; i++) {
    if (e->immu)
      snprintf(sql, sizeof sql, "SELECT immu_alter('orders', 'ALTER TABLE orders ADD COLUMN note%ld TEXT')", i + 1);
    else
      snprintf(sql, sizeof sql, "ALTER TABLE orders ADD COLUMN note%ld TEXT", i + 1);
    t0 = now_s();
    exec_or_die(db, sql);
    g_lat[i] = now_s() - t0;
  }
  t1 = now_s();
  cols1 = one_int(db, "SELECT count(*) FROM pragma_table_info('orders')");
  if (cols1 - cols0 != g_alters) die("alter_add_column: %lld columns added, expected %ld", cols1 - cols0, g_alters);
  if (e->immu) {
    long long tx1 = one_int(db, "SELECT count(*) FROM _immu_tx");
    if (tx1 - tx0 != g_alters) die("alter_add_column: %lld immudb transactions, expected %ld", tx1 - tx0, g_alters);
    snprintf(notes, sizeof notes,
             "SELECT immu_alter('orders', 'ALTER TABLE orders ADD COLUMN noteK TEXT'), K = 1..%ld, autocommit,"
             " one immudb tx each; orders has %lld rows",
             g_alters, one_int(db, "SELECT count(*) FROM orders"));
  } else {
    snprintf(notes, sizeof notes, "ALTER TABLE orders ADD COLUMN noteK TEXT, K = 1..%ld, autocommit; orders has %lld rows",
             g_alters, one_int(db, "SELECT count(*) FROM orders"));
  }
  report(e, "alter_add_column", g_alters, g_alters, t1 - start, g_alters, notes);
  return g_alters;
}

/* audit (immu-sqlite only): skipped with a message when the build has no
   immu_audit table-valued function yet. */
static void run_audit(engine_t *e) {
  sqlite3 *db = e->db;
  long long problems, entries, txs;
  double t0, t1;
  char notes[512];
  if (one_int(db, "SELECT count(*) FROM pragma_module_list WHERE name = 'immu_audit'") == 0 &&
      one_int(db, "SELECT count(*) FROM pragma_function_list WHERE name = 'immu_audit'") == 0) {
    fprintf(stderr, "bench_sqlite: %s: audit skipped: this build has no immu_audit (src/immu_inspect.c)\n", e->engine);
    return;
  }
  entries = one_int(db, "SELECT count(*) FROM _immu_entries");
  txs = one_int(db, "SELECT count(*) FROM _immu_tx");
  t0 = now_s();
  problems = one_int(db, "SELECT count(*) FROM immu_audit");
  t1 = now_s();
  if (problems != 0) die("audit: immu_audit reports %lld problems on an untampered ledger", problems);
  g_lat[0] = t1 - t0;
  snprintf(notes, sizeof notes, "SELECT count(*) FROM immu_audit over the whole ledger: %lld transactions, %lld entries;"
           " 0 problems", txs, entries);
  report(e, "audit", 1, 0, t1 - t0, 1, notes);
}

static void run_engine(engine_t *e) {
  sqlite3 *db = e->db;
  sqlite3_stmt *ins = prep(db, "INSERT INTO orders (id, customer, total) VALUES (?1, ?2, ?3)");
  sqlite3_stmt *upd = prep(db, "UPDATE orders SET total = total + 1.0 WHERE id = ?1");
  sqlite3_stmt *sel = prep(db, "SELECT customer, total FROM orders WHERE id = ?1");
  sqlite3_stmt *begin = prep(db, "BEGIN");
  sqlite3_stmt *commit = prep(db, "COMMIT");
  long i, j, exp_rows = 0, exp_tx = 0, exp_entries = 0, legacy_tx = 0, alter_tx = 0;
  sqlite3_int64 legacy_id = 0;
  int ran_insert_single = 0, ran_update = 0;
  double t0, t1, start;
  char notes[1024];

  if (in_list(g_workloads, "insert_single")) {
    start = now_s();
    for (i = 0; i < g_n1; i++) {
      bind_row(db, ins, i + 1);
      t0 = now_s();
      step_done(db, ins);
      g_lat[i] = now_s() - t0;
    }
    t1 = now_s();
    exp_rows += g_n1;
    exp_tx += g_n1;
    exp_entries += g_n1;
    ran_insert_single = 1;
    report(e, "insert_single", g_n1, g_n1, t1 - start, g_n1, "autocommit, 1 row per tx");
  }

  if (in_list(g_workloads, "insert_batch")) {
    start = now_s();
    for (i = 0; i < g_batches; i++) {
      t0 = now_s();
      step_done(db, begin);
      for (j = 0; j < g_batch_size; j++) {
        bind_row(db, ins, g_n1 + i * g_batch_size + j + 1);
        step_done(db, ins);
      }
      step_done(db, commit);
      g_lat[i] = now_s() - t0;
    }
    t1 = now_s();
    exp_rows += g_batches * g_batch_size;
    if (g_batch_size > 0) exp_tx += g_batches;
    exp_entries += g_batches * g_batch_size;
    snprintf(notes, sizeof notes, "BEGIN; %ld INSERTs; COMMIT; latency per tx", g_batch_size);
    report(e, "insert_batch", g_batches * g_batch_size, g_batches, t1 - start, g_batches, notes);
  }

  if (in_list(g_workloads, "update_single")) {
    start = now_s();
    for (i = 0; i < g_n1; i++) {
      sqlite3_bind_int64(upd, 1, i + 1);
      t0 = now_s();
      step_done(db, upd);
      g_lat[i] = now_s() - t0;
      if (sqlite3_changes(db) != 1) die("update_single: id %ld: %d rows changed", i + 1, sqlite3_changes(db));
    }
    t1 = now_s();
    exp_tx += g_n1;
    exp_entries += g_n1;
    ran_update = 1;
    report(e, "update_single", g_n1, g_n1, t1 - start, g_n1, "autocommit, 1 row per tx");
  }

  if (in_list(g_workloads, "read_point")) {
    long nrows = (long)one_int(db, "SELECT count(*) FROM orders");
    sqlite3_int64 max_id = one_int(db, "SELECT coalesce(max(id), 0) FROM orders");
    double sink = 0;
    long misses = 0;
    if (nrows != max_id) die("read_point: ids are not dense 1..%lld (%ld rows)", (long long)max_id, nrows);
    if (nrows == 0 && g_reads > 0) die("read_point: no rows to read");
    start = now_s();
    for (i = 0; i < g_reads; i++) {
      int rc;
      sqlite3_bind_int64(sel, 1, (i % nrows) + 1);
      t0 = now_s();
      rc = sqlite3_step(sel);
      if (rc == SQLITE_ROW) {
        const unsigned char *c = sqlite3_column_text(sel, 0);
        sink += sqlite3_column_double(sel, 1) + (c ? c[0] : 0);
      } else if (rc == SQLITE_DONE) {
        misses++;
      } else {
        die("read_point: %s", sqlite3_errmsg(db));
      }
      sqlite3_reset(sel);
      g_lat[i] = now_s() - t0;
    }
    t1 = now_s();
    if (misses) die("read_point: %ld lookups found no row", misses);
    snprintf(notes, sizeof notes, "no explicit tx, latency per query, ids cycle over %ld rows (checksum %.1f)", nrows,
             sink);
    report(e, "read_point", g_reads, 0, t1 - start, g_reads, notes);
  }

  if (e->immu && proof_workloads()) run_proofs(e, ran_insert_single, ran_update);
  if (e->immu && latest_workloads()) run_latest(e, ran_insert_single, ran_update);

  sqlite3_finalize(ins);
  sqlite3_finalize(upd);
  sqlite3_finalize(sel);
  sqlite3_finalize(begin);
  sqlite3_finalize(commit);

  /* alter_add_column before enable_existing: with the extension as of this
     run, the last immu_backfill call (the one returning 0) commits an empty
     immudb transaction, after which writes to ledgered tables fail (see the
     warning in run_enable_existing). Order only; timings are unaffected. */
  if (in_list(g_workloads, "alter_add_column")) alter_tx = run_alter(e);
  if (e->immu && in_list(g_workloads, "enable_existing")) legacy_tx = run_enable_existing(e, &legacy_id);
  if (e->immu && in_list(g_workloads, "audit")) run_audit(e);

  /* Sanity checks. */
  {
    long long rows = one_int(db, "SELECT count(*) FROM orders");
    if (rows != exp_rows) die("%s: sanity: %lld rows, expected %ld", e->engine, rows, exp_rows);
    if (e->immu) {
      /* _immu_tx: the data workloads' transactions as before, plus the
         immu_enable('orders') transaction at setup, plus enable_existing and
         alter_add_column. Entries: orders (table id 1) exactly as before;
         catalog entries (table_id IS NULL) and legacy are counted apart. */
      long long tx = one_int(db, "SELECT count(*) FROM _immu_tx");
      long long en = one_int(db, "SELECT count(*) FROM _immu_entries WHERE table_id = 1");
      long long cat = one_int(db, "SELECT count(*) FROM _immu_entries WHERE table_id IS NULL");
      long long all = one_int(db, "SELECT count(*) FROM _immu_entries");
      long long want_tx = e->setup_tx + exp_tx + legacy_tx + alter_tx;
      long long want_all = exp_entries + cat + (legacy_id ? g_legacy_rows : 0);
      if (tx != want_tx)
        die("%s: sanity: _immu_tx has %lld rows, expected %lld (%lld enable + %ld data + %ld legacy + %ld alter)",
            e->engine, tx, want_tx, e->setup_tx, exp_tx, legacy_tx, alter_tx);
      if (en != exp_entries) die("%s: sanity: orders has %lld entries, expected %ld", e->engine, en, exp_entries);
      if (all != want_all) die("%s: sanity: _immu_entries has %lld rows, expected %lld", e->engine, all, want_all);
      {
        /* Index on: every finalized transaction carries a root, the tree is
           populated. Index off: no roots, empty tree. */
        long long roots = one_int(db, "SELECT count(*) FROM _immu_tx WHERE index_root IS NOT NULL");
        long long fin = one_int(db, "SELECT count(*) FROM _immu_tx WHERE alh IS NOT NULL");
        long long nodes = one_int(db, "SELECT count(*) FROM _immu_index");
        if (e->index ? (roots != fin || nodes == 0) : (roots != 0 || nodes != 0))
          die("%s: sanity: index=%d but %lld of %lld finalized transactions carry a root, %lld index rows", e->engine,
              e->index, roots, fin, nodes);
      }
      shadow_notes(e, notes, sizeof notes);
      fprintf(stderr,
              "bench_sqlite: %s: sanity ok: rows=%lld _immu_tx=%lld (enable %lld + data %ld + legacy %ld + alter %ld)"
              " orders entries=%lld catalog entries=%lld (%lld after enable) all entries=%lld enable_orders_ms=%.3f; %s\n",
              e->engine, rows, tx, e->setup_tx, exp_tx, legacy_tx, alter_tx, en, cat, e->setup_catalog, all,
              e->enable_ms, notes);
    } else {
      fprintf(stderr, "bench_sqlite: %s: sanity ok: rows=%lld\n", e->engine, rows);
    }
  }
  /* Untimed, after everything: the file size once the WAL is checkpointed
     into it, so WAL and DELETE engines compare on file size alone. */
  {
    long long before = bytes_on_disk(e->path);
    exec_or_die(db, "PRAGMA wal_checkpoint(TRUNCATE)");
    fprintf(stderr, "bench_sqlite: %s: final size: bytes_on_disk=%lld before checkpoint, %lld after"
                    " wal_checkpoint(TRUNCATE) (main file %lld)%s\n",
            e->engine, before, bytes_on_disk(e->path), file_size(e->path),
            e->immu ? (e->index ? " index=on" : " index=off") : "");
  }
}

int main(int argc, char **argv) {
  static engine_t engines[] = {{"sqlite-wal", 0, 0, "wal", 0, "", "", 0, 0, 0},
                               {"sqlite-delete", 0, 0, "delete", 0, "", "", 0, 0, 0},
                               {"immu-sqlite-wal", 1, 0, "wal", 0, "", "", 0, 0, 0},
                               {"immu-sqlite-delete", 1, 0, "delete", 0, "", "", 0, 0, 0},
                               {"immu-sqlite-idx-wal", 1, 1, "wal", 0, "", "", 0, 0, 0},
                               {"immu-sqlite-idx-delete", 1, 1, "delete", 0, "", "", 0, 0, 0}};
  size_t k;
  long nlat;

  parse_args(argc, argv);
  if (in_list(g_engines, "immu-sqlite-wal") || in_list(g_engines, "immu-sqlite-delete") ||
      in_list(g_engines, "immu-sqlite-idx-wal") || in_list(g_engines, "immu-sqlite-idx-delete")) {
    if (g_batch_size > IMMU_DEFAULT_MAX_ENTRIES)
      die("-batch-size %ld exceeds immu-sqlite's per-transaction entry limit of %d", g_batch_size,
          IMMU_DEFAULT_MAX_ENTRIES);
  }
  if (mkdir(g_dir, 0755) != 0 && errno != EEXIST) die("cannot create %s: %s", g_dir, strerror(errno));
  nlat = g_n1;
  if (g_batches > nlat) nlat = g_batches;
  if (g_reads > nlat) nlat = g_reads;
  if (g_proofs > nlat) nlat = g_proofs;
  if (g_alters > nlat) nlat = g_alters;
  if (g_legacy_rows + 2 > nlat) nlat = g_legacy_rows + 2;
  g_lat = malloc((size_t)(nlat ? nlat : 1) * sizeof *g_lat);
  if (!g_lat) die("out of memory");

  for (k = 0; k < sizeof engines / sizeof *engines; k++) {
    if (!in_list(g_engines, engines[k].engine)) continue;
    open_engine(&engines[k]);
    run_engine(&engines[k]);
    if (sqlite3_close(engines[k].db) != SQLITE_OK) die("close: %s", sqlite3_errmsg(engines[k].db));
  }
  free(g_lat);
  return 0;
}
