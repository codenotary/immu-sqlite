/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Phase 5 measurements (docs/bench-results.md, "Phase 5"). One source, three
 * builds (bench/p5/run.sh), all linked against the same pinned SQLite 3.54.1
 * object compiled with extension loading enabled:
 *
 *   p5-src    src/immu.c + src/immu_verify.c, -O2, -DSQLITE_CORE, immu_register
 *   p5-amalg  build/dist/immu.c, -O2, -DSQLITE_CORE, immu_register
 *   p5-load   no extension linked in: sqlite3_load_extension(build/dist/immu.dylib)
 *             (the C verifier is linked from build/dist/immu_verify.c)
 *
 * Modes (-mode):
 *   workloads  fresh file <dir>/<variant>.db, WAL, synchronous FULL, fullfsync
 *              and checkpoint_fullfsync ON (-fullfsync 1, as the main bench);
 *              immu_init('bench'), orders(id INTEGER PRIMARY KEY, customer TEXT,
 *              total REAL) STRICT, immu_enable('orders'); then
 *              insert_single (n1 autocommit inserts), insert_batch (batches x
 *              batch-size rows per transaction), update_single (n1 autocommit
 *              updates), state (proofs x SELECT immu_state()), prove_row (proofs
 *              x immu_verifiable_sql_get for the bench's pseudo-random ids,
 *              chained since = previous target; each verified untimed with the
 *              C verifier). UNSIGNED: no signer, so that the loadable build (which
 *              has no C signer API) runs exactly what the static builds run.
 *   register   on an existing ledger file (-db), -iters iterations of a
 *              connection-per-request cycle, alternating:
 *                plain: open_v2, one point read, close
 *                immu:  open_v2, register (static: immu_register; loadable:
 *                       enable_load_extension + load_extension + disable),
 *                       SELECT count(*) FROM immu_check (must be 0), first
 *                       SELECT immu_state(), second SELECT immu_state(), the
 *                       same point read, close
 *   schema     (static) on -db: -iters times: CREATE TABLE p5_schema_<k>(x)
 *              (untimed, autocommit), then the first and second call of
 *              immu_state(), then another CREATE TABLE and the first and second
 *              immu_verifiable_sql_get, then another and the first and second
 *              plain point read (SQLite's own re-prepare cost after a schema
 *              change, for comparison). Unsigned.
 *   verify     (static) on -db with an in-process P-256 signer
 *              (immu_set_signer): proofs x immu_verifiable_sql_get, chained,
 *              then -rounds rounds of: the C immu_verify_sql_entry over the
 *              whole chain, and SELECT immu_verify_sql_entry(?1, ?2, ?3) over
 *              the same chain (?2 = the JSON expectation as text, built
 *              untimed; ?3 = the state the previous SQL call returned).
 *
 * Output: one JSON object per line on stdout: variant, mode, workload, n,
 * p50_ms, p99_ms, mean_ms, notes. Each operation timed with CLOCK_MONOTONIC.
 */
#define _POSIX_C_SOURCE 200809L

#ifndef P5_LOADABLE
#include "immu.h"
#endif
#include "immu_verify.h"
#include "sqlite3.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void die(const char *fmt, ...) {
  va_list ap;
  fprintf(stderr, "p5bench: ");
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  exit(1);
}

static double now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void exec_or_die(sqlite3 *db, const char *sql) {
  char *err = 0;
  if (sqlite3_exec(db, sql, 0, 0, &err) != SQLITE_OK) die("%s: %s", sql, err ? err : sqlite3_errmsg(db));
}

static sqlite3_stmt *prep(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st = 0;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) != SQLITE_OK) die("prepare %s: %s", sql, sqlite3_errmsg(db));
  return st;
}

static sqlite3_int64 one_int(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st = prep(db, sql);
  sqlite3_int64 v;
  if (sqlite3_step(st) != SQLITE_ROW) die("%s: %s", sql, sqlite3_errmsg(db));
  v = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return v;
}

/* ---- flags ---------------------------------------------------------------------------- */

static const char *g_variant = "?", *g_mode = 0, *g_dir = 0, *g_db = 0, *g_dylib = "build/dist/immu.dylib";
static long g_n1 = 1000, g_batches = 100, g_batch_size = 100, g_proofs = 2000, g_iters = 300, g_rounds = 3;
static int g_fullfsync = 1;

static void parse_args(int argc, char **argv) {
  int i;
  for (i = 1; i < argc; i++) {
    const char *f = argv[i];
    if (i + 1 >= argc) die("flag %s needs a value", f);
    if (!strcmp(f, "-variant")) g_variant = argv[++i];
    else if (!strcmp(f, "-mode")) g_mode = argv[++i];
    else if (!strcmp(f, "-dir")) g_dir = argv[++i];
    else if (!strcmp(f, "-db")) g_db = argv[++i];
    else if (!strcmp(f, "-dylib")) g_dylib = argv[++i];
    else if (!strcmp(f, "-n1")) g_n1 = atol(argv[++i]);
    else if (!strcmp(f, "-batches")) g_batches = atol(argv[++i]);
    else if (!strcmp(f, "-batch-size")) g_batch_size = atol(argv[++i]);
    else if (!strcmp(f, "-proofs")) g_proofs = atol(argv[++i]);
    else if (!strcmp(f, "-iters")) g_iters = atol(argv[++i]);
    else if (!strcmp(f, "-rounds")) g_rounds = atol(argv[++i]);
    else if (!strcmp(f, "-fullfsync")) g_fullfsync = atoi(argv[++i]);
    else die("unknown flag %s", f);
  }
  if (!g_mode) die("-mode is required (workloads, register, schema, verify)");
}

/* ---- reporting ------------------------------------------------------------------------ */

static int cmp_double(const void *a, const void *b) {
  double x = *(const double *)a, y = *(const double *)b;
  return x < y ? -1 : x > y;
}

static double pct(double *v, long n, long p) {
  long k;
  if (n <= 0) return 0;
  k = (p * n + 99) / 100; /* nearest rank */
  if (k < 1) k = 1;
  return v[k - 1];
}

static void report(const char *workload, double *lat, long n, const char *notes) {
  double sum = 0;
  long i;
  qsort(lat, (size_t)n, sizeof *lat, cmp_double);
  for (i = 0; i < n; i++) sum += lat[i];
  printf("{\"variant\":\"%s\",\"mode\":\"%s\",\"workload\":\"%s\",\"n\":%ld,\"p50_ms\":%.5f,\"p99_ms\":%.5f,"
         "\"mean_ms\":%.5f,\"fullfsync\":%d,\"sqlite\":\"%s\",\"notes\":\"%s\"}\n",
         g_variant, g_mode, workload, n, pct(lat, n, 50) * 1e3, pct(lat, n, 99) * 1e3, n ? sum / (double)n * 1e3 : 0,
         g_fullfsync, sqlite3_libversion(), notes ? notes : "");
  fflush(stdout);
}

/* ---- registration: static or loadable -------------------------------------------------- */

static void do_register(sqlite3 *db) {
#ifdef P5_LOADABLE
  char *err = 0;
  if (sqlite3_enable_load_extension(db, 1) != SQLITE_OK) die("enable_load_extension: %s", sqlite3_errmsg(db));
  if (sqlite3_load_extension(db, g_dylib, 0, &err) != SQLITE_OK) die("load_extension %s: %s", g_dylib, err ? err : "?");
  if (sqlite3_enable_load_extension(db, 0) != SQLITE_OK) die("disable load_extension: %s", sqlite3_errmsg(db));
#else
  if (immu_register(db) != SQLITE_OK) die("immu_register: %s", sqlite3_errmsg(db));
#endif
}

static sqlite3 *open_db(const char *path, int flags) {
  sqlite3 *db = 0;
  if (sqlite3_open_v2(path, &db, flags, 0) != SQLITE_OK) die("open %s: %s", path, db ? sqlite3_errmsg(db) : "?");
  return db;
}

static void durable_pragmas(sqlite3 *db) {
  exec_or_die(db, g_fullfsync ? "PRAGMA fullfsync = ON; PRAGMA checkpoint_fullfsync = ON"
                              : "PRAGMA fullfsync = OFF; PRAGMA checkpoint_fullfsync = OFF");
}

/* ---- the bench's ids and expectations ------------------------------------------------- */

#define PROOF_SEED 20261115ULL /* same sequence as bench/sqlite and bench/immudb */
static uint64_t g_rng;
static uint64_t splitmix64(void) {
  uint64_t z = (g_rng += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

static struct {
  uint8_t priv[32], pub[IMMU_P256_PUBKEY_SIZE];
  int on;
} g_key;

typedef struct {
  immu_expect e;
  immu_key_column pkc;
  immu_value pk;
  immu_column_value row[3];
  char cust[64];
} expect_buf;

static double row_total(long id, long updated_upto) { return (double)id * 1.5 + (id <= updated_upto ? 1.0 : 0.0); }

static void build_expect(expect_buf *x, long id, long updated_upto) {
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
  x->row[2].v.f = row_total(id, updated_upto);
  x->e.db_name = "bench";
  x->e.public_key = g_key.on ? g_key.pub : 0;
  x->e.public_key_len = g_key.on ? IMMU_P256_PUBKEY_SIZE : 0;
  x->e.db_id = 1;
  x->e.table_id = 1;
  x->e.pk_cols = &x->pkc;
  x->e.pk = &x->pk;
  x->e.pk_count = 1;
  x->e.row = x->row;
  x->e.row_count = 3;
}

#ifndef P5_LOADABLE
/* The same expectation as JSON text, for SELECT immu_verify_sql_entry. */
static char *expect_json(long id, long updated_upto) {
  char num[64], pub[2 * IMMU_P256_PUBKEY_SIZE + 1] = "", *out;
  int j;
  size_t cap = 1024;
  snprintf(num, sizeof num, "%.17g", row_total(id, updated_upto));
  if (!strpbrk(num, ".eEn")) strcat(num, ".0");
  for (j = 0; g_key.on && j < IMMU_P256_PUBKEY_SIZE; j++) snprintf(pub + 2 * j, 3, "%02x", g_key.pub[j]);
  out = malloc(cap);
  if (!out) die("out of memory");
  snprintf(out, cap,
           "{\"db\":\"bench\",%s%s%s\"table_id\":1,\"key\":[{\"col_id\":1,\"type\":\"INTEGER\",\"value\":%ld}],"
           "\"row\":[{\"col_id\":1,\"type\":\"INTEGER\",\"value\":%ld},"
           "{\"col_id\":2,\"type\":\"VARCHAR\",\"value\":\"customer-%ld\"},"
           "{\"col_id\":3,\"type\":\"FLOAT\",\"value\":%s}]}",
           g_key.on ? "\"public_key\":\"" : "", pub, g_key.on ? "\"," : "", id, id, id, num);
  return out;
}

static int p5_signer(void *ctx, const uint8_t digest[32], uint8_t *sig, size_t *sig_len, uint8_t pub[65]) {
  (void)ctx;
  *sig_len = immu_ecdsa_sign(g_key.priv, digest, sig);
  memcpy(pub, g_key.pub, sizeof g_key.pub);
  return *sig_len ? 0 : 1;
}
#endif

/* ---- proofs --------------------------------------------------------------------------- */

typedef struct {
  uint8_t *pb;
  size_t n;
  long id;
} proof_t;

/* g_proofs chained proofs; latency of the SQL call in lat (may be NULL). Each is
   verified untimed with the C verifier to advance the trusted state. */
static proof_t *gen_proofs(sqlite3 *db, long nrows, long updated_upto, double *lat) {
  sqlite3_stmt *st = prep(db, "SELECT immu_verifiable_sql_get('orders', ?1, ?2)");
  proof_t *pr = calloc((size_t)g_proofs, sizeof *pr);
  immu_state trusted, next;
  expect_buf x;
  long i;
  if (!pr) die("out of memory");
  memset(&trusted, 0, sizeof trusted);
  g_rng = PROOF_SEED;
  for (i = 0; i < g_proofs; i++) {
    long id = (long)(splitmix64() % (uint64_t)nrows) + 1;
    double t0, t1;
    int rc;
    const void *b;
    sqlite3_bind_int64(st, 1, id);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)trusted.tx_id);
    t0 = now_s();
    rc = sqlite3_step(st);
    b = sqlite3_column_blob(st, 0);
    t1 = now_s();
    if (rc != SQLITE_ROW || sqlite3_column_type(st, 0) != SQLITE_BLOB) die("prove_row id %ld: %s", id, sqlite3_errmsg(db));
    if (lat) lat[i] = t1 - t0;
    pr[i].id = id;
    pr[i].n = (size_t)sqlite3_column_bytes(st, 0);
    pr[i].pb = malloc(pr[i].n);
    if (!pr[i].pb) die("out of memory");
    memcpy(pr[i].pb, b, pr[i].n);
    sqlite3_reset(st);
    build_expect(&x, id, updated_upto);
    if (!immu_verify_sql_entry(pr[i].pb, pr[i].n, &x.e, &trusted, &next))
      die("proof %ld (id %ld) does not verify: %s", i, id, immu_verify_last_error());
    trusted = next;
  }
  sqlite3_finalize(st);
  return pr;
}

static void free_proofs(proof_t *pr) {
  long i;
  for (i = 0; i < g_proofs; i++) free(pr[i].pb);
  free(pr);
}

/* rows and the updated range of a file the workloads mode wrote */
static void ledger_shape(sqlite3 *db, long *nrows, long *updated_upto) {
  *nrows = (long)one_int(db, "SELECT count(*) FROM orders");
  if (*nrows != (long)one_int(db, "SELECT max(id) FROM orders")) die("ids are not dense");
  *updated_upto = g_n1; /* update_single updated ids 1..n1 */
  if (*nrows < g_n1) die("ledger has %ld rows, fewer than -n1 %ld", *nrows, g_n1);
}

/* ---- mode workloads ------------------------------------------------------------------- */

static void bind_row(sqlite3_stmt *ins, long id) {
  char cust[64];
  snprintf(cust, sizeof cust, "customer-%ld", id);
  sqlite3_bind_int64(ins, 1, id);
  sqlite3_bind_text(ins, 2, cust, -1, SQLITE_TRANSIENT);
  sqlite3_bind_double(ins, 3, (double)id * 1.5);
}

static void step_done(sqlite3 *db, sqlite3_stmt *st) {
  if (sqlite3_step(st) != SQLITE_DONE) die("step: %s", sqlite3_errmsg(db));
  sqlite3_reset(st);
}

static void mode_workloads(void) {
  char path[1024], notes[256];
  sqlite3 *db;
  sqlite3_stmt *ins, *upd, *st;
  double *lat, t0, reg_ms;
  long i, b, id = 0, n = g_n1 > g_proofs ? g_n1 : g_proofs;
  if (!g_dir) die("-dir is required");
  if (n < g_batches) n = g_batches;
  lat = malloc((size_t)n * sizeof *lat);
  if (!lat) die("out of memory");
  snprintf(path, sizeof path, "%s/%s.db", g_dir, g_variant);
  {
    static const char *const sfx[] = {"", "-wal", "-shm", "-journal"};
    char p[1100];
    for (i = 0; i < 4; i++) {
      snprintf(p, sizeof p, "%s%s", path, sfx[i]);
      unlink(p);
    }
  }
  db = open_db(path, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE);
  t0 = now_s();
  do_register(db);
  reg_ms = (now_s() - t0) * 1e3;
  exec_or_die(db, "PRAGMA journal_mode = WAL");
  if (one_int(db, "SELECT synchronous FROM pragma_synchronous") != 2) die("synchronous is not FULL after registration");
  durable_pragmas(db);
  exec_or_die(db, "SELECT immu_init('bench')");
  exec_or_die(db, "CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT");
  if (one_int(db, "SELECT immu_enable('orders')") != 1) die("immu_enable: table id is not 1");
  snprintf(notes, sizeof notes, "WAL synchronous=FULL (set by registration) unsigned; register_ms=%.3f", reg_ms);

  ins = prep(db, "INSERT INTO orders (id, customer, total) VALUES (?1, ?2, ?3)");
  for (i = 0; i < g_n1; i++) {
    bind_row(ins, ++id);
    t0 = now_s();
    step_done(db, ins);
    lat[i] = now_s() - t0;
  }
  report("insert_single", lat, g_n1, notes);

  st = prep(db, "BEGIN");
  upd = prep(db, "COMMIT");
  for (b = 0; b < g_batches; b++) {
    t0 = now_s();
    step_done(db, st);
    for (i = 0; i < g_batch_size; i++) {
      bind_row(ins, ++id);
      step_done(db, ins);
    }
    step_done(db, upd);
    lat[b] = now_s() - t0;
  }
  report("insert_batch", lat, g_batches, notes);
  sqlite3_finalize(st);
  sqlite3_finalize(upd);
  sqlite3_finalize(ins);

  upd = prep(db, "UPDATE orders SET total = total + 1 WHERE id = ?1");
  for (i = 0; i < g_n1; i++) {
    sqlite3_bind_int64(upd, 1, i + 1);
    t0 = now_s();
    step_done(db, upd);
    lat[i] = now_s() - t0;
  }
  sqlite3_finalize(upd);
  report("update_single", lat, g_n1, notes);

  st = prep(db, "SELECT immu_state()");
  for (i = 0; i < g_proofs; i++) {
    int rc;
    t0 = now_s();
    rc = sqlite3_step(st);
    (void)sqlite3_column_blob(st, 0);
    lat[i] = now_s() - t0;
    if (rc != SQLITE_ROW || sqlite3_column_type(st, 0) != SQLITE_BLOB) die("immu_state: %s", sqlite3_errmsg(db));
    sqlite3_reset(st);
  }
  sqlite3_finalize(st);
  report("state", lat, g_proofs, notes);

  {
    long nrows, upto;
    ledger_shape(db, &nrows, &upto);
    free_proofs(gen_proofs(db, nrows, upto, lat));
    report("prove_row", lat, g_proofs, notes);
  }
  if (sqlite3_close(db) != SQLITE_OK) die("close: %s", sqlite3_errmsg(db));
  free(lat);
}

/* ---- mode register -------------------------------------------------------------------- */

static void point_read(sqlite3 *db, long id) {
  sqlite3_stmt *st = prep(db, "SELECT customer, total FROM orders WHERE id = ?1");
  sqlite3_bind_int64(st, 1, id);
  if (sqlite3_step(st) != SQLITE_ROW) die("point read %ld: %s", id, sqlite3_errmsg(db));
  sqlite3_finalize(st);
}

static void first_state(sqlite3 *db) {
  sqlite3_stmt *st = prep(db, "SELECT immu_state()");
  if (sqlite3_step(st) != SQLITE_ROW || sqlite3_column_type(st, 0) != SQLITE_BLOB)
    die("immu_state: %s", sqlite3_errmsg(db));
  sqlite3_finalize(st);
}

static void mode_register(void) {
  enum { OPEN, REG, CHECK, STATE1, STATE2, READ, CLOSE, CYCLE, P_OPEN, P_READ, P_CLOSE, P_CYCLE, NM };
  static const char *const names[NM] = {"open",        "register",    "immu_check",  "first_state",
                                        "second_state", "point_read",  "close",       "cycle_immu",
                                        "plain_open",   "plain_point_read", "plain_close", "cycle_plain"};
  double *lat[NM], t[8];
  long i, k, nrows, upto;
  sqlite3 *db;
  if (!g_db) die("-db is required");
  db = open_db(g_db, SQLITE_OPEN_READWRITE);
  do_register(db);
  ledger_shape(db, &nrows, &upto);
  sqlite3_close(db);
  for (k = 0; k < NM; k++)
    if (!(lat[k] = malloc((size_t)g_iters * sizeof(double)))) die("out of memory");
  g_rng = PROOF_SEED;
  for (i = 0; i < g_iters; i++) {
    long id = (long)(splitmix64() % (uint64_t)nrows) + 1;
    /* plain */
    t[0] = now_s();
    db = open_db(g_db, SQLITE_OPEN_READWRITE);
    t[1] = now_s();
    point_read(db, id);
    t[2] = now_s();
    if (sqlite3_close(db) != SQLITE_OK) die("close");
    t[3] = now_s();
    lat[P_OPEN][i] = t[1] - t[0];
    lat[P_READ][i] = t[2] - t[1];
    lat[P_CLOSE][i] = t[3] - t[2];
    lat[P_CYCLE][i] = t[3] - t[0];
    /* immu */
    t[0] = now_s();
    db = open_db(g_db, SQLITE_OPEN_READWRITE);
    t[1] = now_s();
    do_register(db);
    t[2] = now_s();
    if (one_int(db, "SELECT count(*) FROM immu_check") != 0) die("immu_check reports problems");
    t[3] = now_s();
    first_state(db);
    t[4] = now_s();
    first_state(db);
    t[5] = now_s();
    point_read(db, id);
    t[6] = now_s();
    if (sqlite3_close(db) != SQLITE_OK) die("close: open statements");
    t[7] = now_s();
    lat[OPEN][i] = t[1] - t[0];
    lat[REG][i] = t[2] - t[1];
    lat[CHECK][i] = t[3] - t[2];
    lat[STATE1][i] = t[4] - t[3];
    lat[STATE2][i] = t[5] - t[4];
    lat[READ][i] = t[6] - t[5];
    lat[CLOSE][i] = t[7] - t[6];
    lat[CYCLE][i] = t[7] - t[0];
  }
  for (k = 0; k < NM; k++) {
    char notes[256];
    snprintf(notes, sizeof notes, "ledger rows=%ld; immu cycle = open, register, immu_check, 2x immu_state, point read, close", nrows);
    report(names[k], lat[k], g_iters, notes);
    free(lat[k]);
  }
}

/* ---- mode schema ---------------------------------------------------------------------- */

#ifndef P5_LOADABLE
static void mode_schema(void) {
  double *l1[3], *l2[3], t0;
  static const char *const what[3] = {"state", "prove_row", "plain_point_read"};
  long i, k, nrows, upto, ddl = 0;
  sqlite3 *db;
  sqlite3_stmt *st[3];
  if (!g_db) die("-db is required");
  db = open_db(g_db, SQLITE_OPEN_READWRITE);
  do_register(db);
  ledger_shape(db, &nrows, &upto);
  st[0] = prep(db, "SELECT immu_state()");
  st[1] = prep(db, "SELECT immu_verifiable_sql_get('orders', ?1, 0)");
  st[2] = prep(db, "SELECT customer, total FROM orders WHERE id = ?1");
  for (k = 0; k < 3; k++)
    if (!(l1[k] = malloc((size_t)g_iters * sizeof(double))) || !(l2[k] = malloc((size_t)g_iters * sizeof(double))))
      die("out of memory");
  g_rng = PROOF_SEED;
  /* warm up: one call of each */
  for (k = 0; k < 3; k++) {
    sqlite3_bind_int64(st[k], 1, 1);
    if (sqlite3_step(st[k]) != SQLITE_ROW) die("%s: %s", what[k], sqlite3_errmsg(db));
    sqlite3_reset(st[k]);
  }
  for (i = 0; i < g_iters; i++) {
    long id = (long)(splitmix64() % (uint64_t)nrows) + 1;
    for (k = 0; k < 3; k++) {
      char sql[96];
      int pass;
      snprintf(sql, sizeof sql, "CREATE TABLE p5_schema_%ld (x)", ++ddl);
      exec_or_die(db, sql);
      for (pass = 0; pass < 2; pass++) {
        if (k) sqlite3_bind_int64(st[k], 1, id);
        t0 = now_s();
        if (sqlite3_step(st[k]) != SQLITE_ROW) die("%s: %s", what[k], sqlite3_errmsg(db));
        (pass ? l2 : l1)[k][i] = now_s() - t0;
        sqlite3_reset(st[k]);
      }
    }
  }
  for (k = 0; k < 3; k++) sqlite3_finalize(st[k]);
  /* leave the file as it was */
  exec_or_die(db, "BEGIN");
  for (i = 1; i <= ddl; i++) {
    char sql[96];
    snprintf(sql, sizeof sql, "DROP TABLE p5_schema_%ld", i);
    exec_or_die(db, sql);
  }
  exec_or_die(db, "COMMIT");
  sqlite3_close(db);
  for (k = 0; k < 3; k++) {
    char w[64];
    snprintf(w, sizeof w, "%s_first_after_ddl", what[k]);
    report(w, l1[k], g_iters, "unsigned; first call after CREATE TABLE p5_schema_<k>(x) on the same connection");
    snprintf(w, sizeof w, "%s_second_after_ddl", what[k]);
    report(w, l2[k], g_iters, "unsigned; the next call, no schema change in between");
    free(l1[k]);
    free(l2[k]);
  }
}

/* ---- mode verify ---------------------------------------------------------------------- */

static void mode_verify(void) {
  sqlite3 *db;
  sqlite3_stmt *st;
  proof_t *pr;
  char **js;
  double *lc, *ls, t0;
  long i, r, nrows, upto;
  if (!g_db) die("-db is required");
  if (!immu_ecdsa_make_key(g_key.priv, g_key.pub)) die("immu_ecdsa_make_key");
  g_key.on = 1;
  db = open_db(g_db, SQLITE_OPEN_READWRITE);
  do_register(db);
  if (immu_set_signer(db, p5_signer, 0) != SQLITE_OK) die("immu_set_signer");
  ledger_shape(db, &nrows, &upto);
  pr = gen_proofs(db, nrows, upto, 0);
  js = malloc((size_t)g_proofs * sizeof *js);
  lc = malloc((size_t)(g_proofs * g_rounds) * sizeof *lc);
  ls = malloc((size_t)(g_proofs * g_rounds) * sizeof *ls);
  if (!js || !lc || !ls) die("out of memory");
  for (i = 0; i < g_proofs; i++) js[i] = expect_json(pr[i].id, upto);
  st = prep(db, "SELECT immu_verify_sql_entry(?1, ?2, ?3)");
  for (r = 0; r < g_rounds; r++) {
    immu_state trusted, next;
    expect_buf x;
    uint8_t prev[256];
    int prev_n = -1;
    memset(&trusted, 0, sizeof trusted);
    for (i = 0; i < g_proofs; i++) {
      int ok;
      build_expect(&x, pr[i].id, upto);
      t0 = now_s();
      ok = immu_verify_sql_entry(pr[i].pb, pr[i].n, &x.e, &trusted, &next);
      lc[r * g_proofs + i] = now_s() - t0;
      if (!ok) die("C verify %ld: %s", i, immu_verify_last_error());
      trusted = next;
    }
    for (i = 0; i < g_proofs; i++) {
      int rc;
      sqlite3_bind_blob(st, 1, pr[i].pb, (int)pr[i].n, SQLITE_STATIC);
      sqlite3_bind_text(st, 2, js[i], -1, SQLITE_STATIC);
      if (prev_n < 0) sqlite3_bind_null(st, 3);
      else sqlite3_bind_blob(st, 3, prev, prev_n, SQLITE_STATIC);
      t0 = now_s();
      rc = sqlite3_step(st);
      ls[r * g_proofs + i] = now_s() - t0;
      if (rc != SQLITE_ROW) die("SQL verify %ld: %s", i, sqlite3_errmsg(db));
      if (sqlite3_column_type(st, 0) != SQLITE_BLOB || sqlite3_column_bytes(st, 0) > (int)sizeof prev)
        die("SQL verify %ld (id %ld) returned NULL: %s", i, pr[i].id, js[i]);
      prev_n = sqlite3_column_bytes(st, 0);
      memcpy(prev, sqlite3_column_blob(st, 0), (size_t)prev_n);
      sqlite3_reset(st);
    }
  }
  sqlite3_finalize(st);
  sqlite3_close(db);
  report("verify_row_c", lc, g_proofs * g_rounds, "signed P-256, chained trusted state, expectation as C structs");
  report("verify_row_sql", ls, g_proofs * g_rounds,
         "signed P-256, chained trusted state, SELECT immu_verify_sql_entry(?1, ?2 JSON text, ?3 previous result)");
  for (i = 0; i < g_proofs; i++) free(js[i]);
  free(js);
  free(lc);
  free(ls);
  free_proofs(pr);
}
#endif

int main(int argc, char **argv) {
  parse_args(argc, argv);
  if (!strcmp(g_mode, "workloads")) mode_workloads();
  else if (!strcmp(g_mode, "register")) mode_register();
#ifndef P5_LOADABLE
  else if (!strcmp(g_mode, "schema")) mode_schema();
  else if (!strcmp(g_mode, "verify")) mode_verify();
#endif
  else die("mode %s not available in this build", g_mode);
  return 0;
}
