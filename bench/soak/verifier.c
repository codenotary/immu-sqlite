/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * verifier: the external verifier of the phase 6 soak (docs/phase6-soak.md,
 * section 10, piece C). It reads a run directory that soakd writes, keeps a
 * trusted state, and every interval checks what the database claims against
 * what immu_verify.h can prove. It never writes to immu.db.
 *
 * Build (from the repository root, the same rule as soakd in the Makefile):
 *
 *   cc -std=c99 -O2 -g -Wall -Wextra -Werror -DSQLITE_CORE -Isrc -I build/sqlite-amalgamation-3540100 src/immu.c src/immu_verify.c bench/soak/verifier.c build/soak/sqlite3-mt.o -lpthread -o build/soak/verifier
 *
 * Run:
 *
 *   build/soak/verifier -dir DIR -interval SECONDS -duration SECONDS [-seed N]
 *
 * -duration 0 runs until SIGTERM. The exit code is 0 after SIGTERM or after
 * the duration, and 2 if the harness itself fails (missing database, corrupt
 * state file, an oracle line that does not follow the soakd format, a
 * catalog that does not match the oracle). Rejections are recorded and never
 * stop the run.
 *
 * Connection. DIR/immu.db is opened with SQLITE_OPEN_READONLY, then
 * immu_register() (it sets the connection's synchronous to FULL and
 * recursive_triggers, which are connection settings, not file writes). The
 * publication functions refuse only inside a write transaction, so a read
 * transaction is enough. Every call here runs inside BEGIN ... COMMIT (a
 * deferred read) or as a single read, and the reads of one key check share one
 * transaction.
 *
 * Trusted state. DIR/verifier.state holds {"tx_id":N,"alh":"HEX"}, the newest
 * state the verifier has verified. Without the file the trusted state is tx 0
 * (trust on first use: no dual proof, as the verifier contract says). It is
 * written atomically (temp file, fsync, rename, fsync of DIR) and only ever
 * advanced to a state a proof verified, never back.
 *
 * One cycle (each interval):
 *  1. Oracle. Read the new complete lines of DIR/oracle-*.jsonl (a partial
 *     last line is left for the next cycle) and keep, per key, the last op,
 *     its hash (SHA-256 of the rendered row, soakd's rendering) and the time
 *     of its line.
 *  2. Head. immu_state('unsigned') gives the head H the prover claims. If H
 *     is below the trusted tx, that is a backwards violation: the cycle makes
 *     no proof checks and the state is not advanced.
 *  3. Transaction. One random tx T in (trusted, H] (or T = H when they are
 *     equal) is fetched with immu_verifiable_tx(T, trusted) and verified with
 *     immu_verify_tx. When T = H the Alh it derives must equal the Alh that
 *     immu_state gave.
 *  4. Keys. Five random keys from the oracle, skipping keys whose last line is
 *     under 2 s old. For each key one read transaction holds: the live row
 *     (rendered and hashed like soakd does), and, for a live key,
 *     immu_verifiable_sql_get(table, pk, trusted), and for every key
 *     immu_verifiable_latest(table, pk, trusted). After COMMIT both proofs are
 *     verified. The expectation is the live row, accepted only if its hash
 *     equals the oracle hash of the key's last op (for a delete: the row must
 *     be absent). The proof never supplies the expectation.
 *
 * Oracle lag. soakd writes its oracle line after COMMIT returned, so a read
 * transaction can contain a commit whose line the verifier has not read. On a
 * mismatch the verifier re-reads the oracle and takes a new read transaction,
 * every 50 ms for at most 2 s. A mismatch that persists for 2 s is an
 * expectation mismatch (a violation), and the key is not verified.
 *
 * Sql_get is not checked for a deleted key: the entry of a delete holds the
 * deleted row's values, which the oracle keeps only as a hash, so there is
 * nothing to expect. immu_verifiable_latest does check every deleted key
 * (DELETED, value not compared).
 *
 * Publication errors (a SQL error from a publication function, for example
 * a database that became unreadable) count as rejected: the verifier could
 * not verify. A ledger with no committed transaction yet is recorded as
 * "waiting" and counts nothing.
 *
 * Output. DIR/verifier.jsonl, one line per cycle:
 *   {"t":NS,"trusted_tx":N,"head_tx":N,"tx":N,"keys":N,"sampled":[..],"verify_us":[..],"checked":N,
 *    "rejected":N,"violations":N,"backwards":0|1,"detail":[...]}
 * detail holds one object per rejection, violation or backwards event, with
 * "class", "check", the table and pk, the tx and the reason where they apply.
 * On exit the totals are printed to stdout.
 */

#define _POSIX_C_SOURCE 200809L

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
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

#define NSAMPLE 5
#define DRAW_MAX 64
#define MAX_TABLES 8
#define MAX_COLS 32
#define MAX_FILES 64
#define NAME_LEN 128
#define PATH_LEN 1024
#define SKIP_RECENT_NS 2000000000LL
#define RETRY_NS 50000000LL
#define RETRY_MAX 40 /* 40 x 50 ms = 2 s */
#define SLICE_NS 50000000LL
#define NO_TX UINT64_MAX

typedef struct {
  unsigned char *p;
  size_t len, cap;
} buf_t;

typedef struct {
  char name[NAME_LEN];
  uint32_t table_id;
  int ncol;
  char col_name[MAX_COLS][NAME_LEN];
  uint32_t col_id[MAX_COLS];
  int col_is_int[MAX_COLS];
  char pk_name[NAME_LEN];
  uint32_t pk_col_id;
} table_t;

/* The last op of one key, as the oracle files say. */
typedef struct {
  int tab;
  int64_t pk;
  char op; /* i, u or d */
  uint8_t hash[IMMU_HASH_SIZE];
  int64_t t; /* unix ns of the newest oracle line of the key */
} okey_t;

typedef struct {
  char path[PATH_LEN];
  long long off; /* bytes of complete lines already read */
} ofile_t;

/* The live row of one key, read in a read transaction. */
typedef struct {
  int present;
  int ncol;
  uint32_t cid[MAX_COLS];
  int type[MAX_COLS]; /* immu_value_type; IMMU_V_NULL for NULL */
  int64_t ival[MAX_COLS];
  double fval[MAX_COLS];
  size_t voff[MAX_COLS], vlen[MAX_COLS];
  uint8_t hash[IMMU_HASH_SIZE];
} live_t;

typedef enum { KC_MATCH, KC_MISMATCH, KC_ERROR, KC_STOP } kc_t;

typedef enum { EV_REJECTED, EV_VIOLATION, EV_BACKWARDS, EV_WAITING } ev_t;

typedef struct {
  sqlite3 *db;
  sqlite3_stmt *st_state, *st_vtx, *st_sqlget, *st_latest, *st_live[MAX_TABLES];
  char dir[PATH_LEN];
  char dbname[NAME_LEN];
  size_t dbname_len;
  FILE *jsonl;

  table_t tabs[MAX_TABLES];
  int ntab;

  ofile_t *files;
  size_t nfiles, capfiles;
  okey_t *keys;
  size_t nkeys, capkeys;
  size_t *slots; /* open addressing: key index + 1, 0 = empty */
  size_t cap_slots;
  char *line;
  size_t line_cap;

  immu_state trusted;
  uint64_t rng;

  /* totals */
  unsigned long long cycles, checked, rejected, violations, backwards;
  unsigned long long skipped_recent, skipped_deleted_sql, retried;
  /* this cycle */
  unsigned long long c_checked, c_rejected, c_violations;
  int c_backwards;
  int c_keys;
  buf_t detail;
  immu_state next_max; /* highest state a proof verified this cycle */

  /* scratch, valid within one call */
  buf_t render, vbytes, pb_head, pb_vtx, pb_sql, pb_latest;
  live_t mm; /* the live row of the last mismatch, for its report */
  char errbuf[512];
} verif_t;

static volatile sig_atomic_t g_stop;

/* ---- plumbing --------------------------------------------------------------- */

static void die(const char *fmt, ...) {
  va_list ap;
  fprintf(stderr, "verifier: ");
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fprintf(stderr, "\n");
  exit(2);
}

static void buf_add(buf_t *b, const void *d, size_t n) {
  if (b->len + n > b->cap) {
    size_t nc = b->cap ? b->cap : 256;
    unsigned char *np;
    while (nc < b->len + n) nc *= 2;
    np = realloc(b->p, nc);
    if (!np) die("out of memory");
    b->p = np;
    b->cap = nc;
  }
  if (n) memcpy(b->p + b->len, d, n);
  b->len += n;
}

static void buf_str(buf_t *b, const char *s) { buf_add(b, s, strlen(s)); }

static void buf_fmt(buf_t *b, const char *fmt, ...) {
  char tmp[160];
  va_list ap;
  int n;
  va_start(ap, fmt);
  n = vsnprintf(tmp, sizeof tmp, fmt, ap);
  va_end(ap);
  if (n < 0) die("format error");
  if ((size_t)n >= sizeof tmp) die("format too long");
  buf_add(b, tmp, (size_t)n);
}

/* A JSON string literal, escaped. */
static void buf_jstr(buf_t *b, const char *s) {
  const char *p;
  buf_str(b, "\"");
  for (p = s; *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c == '"' || c == '\\') {
      buf_add(b, "\\", 1);
      buf_add(b, p, 1);
    } else if (c < 0x20) {
      buf_fmt(b, "\\u%04x", (unsigned)c);
    } else {
      buf_add(b, p, 1);
    }
  }
  buf_str(b, "\"");
}

static int64_t clock_ns(clockid_t id) {
  struct timespec ts;
  clock_gettime(id, &ts);
  return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static int64_t mono_ns(void) { return clock_ns(CLOCK_MONOTONIC); }
static int64_t real_ns(void) { return clock_ns(CLOCK_REALTIME); }

/* Verify timings of the current cycle in microseconds (docs/phase6-soak.md
 * section 5, proof cost growth), written as "verify_us" and reset per line. */
static int64_t g_vus[64];
static int g_nvus;
static void vus_add(int64_t ns) {
  if (g_nvus < (int)(sizeof g_vus / sizeof g_vus[0])) g_vus[g_nvus++] = ns / 1000;
}

static void nap_ns(int64_t ns) {
  struct timespec ts;
  ts.tv_sec = (time_t)(ns / 1000000000LL);
  ts.tv_nsec = (long)(ns % 1000000000LL);
  while (!g_stop) {
    if (nanosleep(&ts, &ts) == 0) break;
    if (errno != EINTR) break;
  }
}

static uint64_t rnd_next(verif_t *v) {
  /* xorshift64*: deterministic for a given -seed. */
  uint64_t x = v->rng;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  v->rng = x;
  return x * 0x2545F4914F6CDD1DULL;
}

static uint64_t rnd_below(verif_t *v, uint64_t n) { return n ? rnd_next(v) % n : 0; }

static void on_signal(int sig) {
  (void)sig;
  g_stop = 1;
}

static int hexval(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

/* ---- protobuf: ImmutableState (fields: 1 db, 2 txId, 3 txHash, 4 signature) ---- */

static void hex_str(const uint8_t *h, char out[2 * IMMU_HASH_SIZE + 1]) {
  static const char hx[] = "0123456789abcdef";
  int i;
  for (i = 0; i < IMMU_HASH_SIZE; i++) {
    out[2 * i] = hx[h[i] >> 4];
    out[2 * i + 1] = hx[h[i] & 15];
  }
  out[2 * IMMU_HASH_SIZE] = 0;
}

static int pb_varint(const unsigned char **p, const unsigned char *end, uint64_t *v) {
  int shift = 0;
  *v = 0;
  while (*p < end) {
    unsigned char c = *(*p)++;
    if (shift > 63) return 0;
    *v |= (uint64_t)(c & 0x7f) << shift;
    if (!(c & 0x80)) return 1;
    shift += 7;
  }
  return 0;
}

/* Reads tx id and Alh of an unsigned or signed ImmutableState. */
static int decode_state(const unsigned char *p, size_t n, immu_state *s) {
  const unsigned char *end = p + n;
  int have_tx = 0, have_alh = 0;
  memset(s, 0, sizeof *s);
  while (p < end) {
    uint64_t key, v, len;
    unsigned field, wt;
    if (!pb_varint(&p, end, &key)) return 0;
    field = (unsigned)(key >> 3);
    wt = (unsigned)(key & 7);
    if (wt == 0) {
      if (!pb_varint(&p, end, &v) || field != 2) return 0;
      s->tx_id = v;
      have_tx = 1;
    } else if (wt == 2) {
      if (!pb_varint(&p, end, &len) || len > (uint64_t)(end - p)) return 0;
      if (field == 3) {
        if (len != IMMU_HASH_SIZE) return 0;
        memcpy(s->alh, p, IMMU_HASH_SIZE);
        have_alh = 1;
      } else if (field != 1 && field != 4) {
        return 0;
      }
      p += len;
    } else {
      return 0;
    }
  }
  return have_tx && have_alh && s->tx_id > 0;
}

/* ---- catalog ----------------------------------------------------------------- */

static void prepare(sqlite3 *db, sqlite3_stmt **st, const char *sql) {
  if (sqlite3_prepare_v2(db, sql, -1, st, NULL) != SQLITE_OK) die("prepare failed: %s: %s", sql, sqlite3_errmsg(db));
}

static void load_catalog(verif_t *v) {
  sqlite3_stmt *st = NULL;
  const char *sql_tables = "SELECT table_id, name FROM _immu_tables WHERE disabled_tx IS NULL ORDER BY table_id";
  const char *sql_cols = "SELECT col_id, name, type, pk_pos FROM _immu_columns "
                         "WHERE table_id = ?1 AND to_tx IS NULL AND dropped = 0 ORDER BY col_id";
  sqlite3_stmt *sc = NULL;
  prepare(v->db, &st, sql_tables);
  prepare(v->db, &sc, sql_cols);
  while (sqlite3_step(st) == SQLITE_ROW) {
    table_t *t;
    int pk_seen = 0;
    if (v->ntab == MAX_TABLES) die("more than %d ledgered tables", MAX_TABLES);
    t = &v->tabs[v->ntab];
    memset(t, 0, sizeof *t);
    t->table_id = (uint32_t)sqlite3_column_int64(st, 0);
    snprintf(t->name, sizeof t->name, "%s", (const char *)sqlite3_column_text(st, 1));
    sqlite3_reset(sc);
    sqlite3_bind_int64(sc, 1, (sqlite3_int64)t->table_id);
    while (sqlite3_step(sc) == SQLITE_ROW) {
      int i = t->ncol;
      const char *type;
      if (i == MAX_COLS) die("table %s has more than %d columns", t->name, MAX_COLS);
      t->col_id[i] = (uint32_t)sqlite3_column_int64(sc, 0);
      snprintf(t->col_name[i], NAME_LEN, "%s", (const char *)sqlite3_column_text(sc, 1));
      type = (const char *)sqlite3_column_text(sc, 2);
      t->col_is_int[i] = strcmp(type, "INTEGER") == 0;
      if (sqlite3_column_type(sc, 3) == SQLITE_INTEGER && sqlite3_column_int64(sc, 3) == 0) {
        if (!t->col_is_int[i]) die("table %s: primary key must be INTEGER (the harness supports integer keys)", t->name);
        snprintf(t->pk_name, NAME_LEN, "%s", t->col_name[i]);
        t->pk_col_id = t->col_id[i];
        pk_seen = 1;
      }
      t->ncol++;
    }
    if (!pk_seen) die("table %s has no single INTEGER primary key", t->name);
    v->ntab++;
  }
  sqlite3_finalize(st);
  sqlite3_finalize(sc);
  if (v->ntab == 0) die("no ledgered table in %s", v->dir);
}

static int find_table(const verif_t *v, const char *name, size_t n) {
  int i;
  for (i = 0; i < v->ntab; i++)
    if (strlen(v->tabs[i].name) == n && memcmp(v->tabs[i].name, name, n) == 0) return i;
  return -1;
}

/* ---- oracle ------------------------------------------------------------------ */

static size_t key_slot_for(const verif_t *v, int tab, int64_t pk) {
  uint64_t h = (uint64_t)pk * 0x9E3779B97F4A7C15ULL ^ ((uint64_t)tab << 56);
  size_t i = (size_t)(h ^ (h >> 29)) & (v->cap_slots - 1);
  while (v->slots[i]) {
    const okey_t *k = &v->keys[v->slots[i] - 1];
    if (k->tab == tab && k->pk == pk) break;
    i = (i + 1) & (v->cap_slots - 1);
  }
  return i;
}

static void rehash(verif_t *v, size_t newcap) {
  size_t i;
  size_t *ns = calloc(newcap, sizeof *ns);
  if (!ns) die("out of memory");
  free(v->slots);
  v->slots = ns;
  v->cap_slots = newcap;
  for (i = 0; i < v->nkeys; i++) {
    size_t s = key_slot_for(v, v->keys[i].tab, v->keys[i].pk);
    v->slots[s] = i + 1;
  }
}

static void update_key(verif_t *v, int tab, int64_t pk, char op, const uint8_t hash[IMMU_HASH_SIZE], int64_t t) {
  size_t s = key_slot_for(v, tab, pk);
  okey_t *k;
  if (v->slots[s]) {
    k = &v->keys[v->slots[s] - 1];
  } else {
    if (v->nkeys == v->capkeys) {
      size_t nc = v->capkeys ? v->capkeys * 2 : 1024;
      okey_t *nk = realloc(v->keys, nc * sizeof *nk);
      if (!nk) die("out of memory");
      v->keys = nk;
      v->capkeys = nc;
    }
    k = &v->keys[v->nkeys];
    memset(k, 0, sizeof *k);
    k->tab = tab;
    k->pk = pk;
    v->nkeys++;
    v->slots[s] = v->nkeys;
    if (v->nkeys * 2 > v->cap_slots) {
      rehash(v, v->cap_slots * 2);
      s = key_slot_for(v, tab, pk);
    }
  }
  k->op = op;
  memcpy(k->hash, hash, IMMU_HASH_SIZE);
  k->t = t;
}

/* Parses one complete oracle line (soakd's format, NUL-terminated). Any
   deviation from the format stops the harness: the oracle is the expectation. */
static void apply_line(verif_t *v, const char *s, const char *file) {
  const char *p, *q, *end;
  int64_t t;
  if (!(p = strstr(s, "\"t\":"))) die("%s: oracle line without t", file);
  t = (int64_t)strtoll(p + 4, (char **)&end, 10);
  if (end == p + 4) die("%s: oracle line with a bad t", file);
  if (!(q = strstr(end, "\"ops\":["))) die("%s: oracle line without ops", file);
  p = q + 7;
  for (;;) {
    const char *name;
    size_t nlen;
    long long pk;
    char op;
    uint8_t hash[IMMU_HASH_SIZE];
    int i, tab;
    while (*p == ',') p++;
    if (*p == ']') break;
    if (*p != '[' || p[1] != '"') die("%s: oracle op does not start with [\"table\"", file);
    p += 2;
    name = p;
    while (*p && *p != '"') p++;
    if (*p != '"') die("%s: oracle table name not closed", file);
    nlen = (size_t)(p - name);
    p++;
    if (p[0] != ',') die("%s: oracle op: expected ','", file);
    pk = strtoll(p + 1, (char **)&end, 10);
    if (end == p + 1) die("%s: oracle op: bad pk", file);
    p = end;
    if (p[0] != ',' || p[1] != '"' || (p[2] != 'i' && p[2] != 'u' && p[2] != 'd') || p[3] != '"' || p[4] != ',' ||
        p[5] != '"')
      die("%s: oracle op: bad op field", file);
    op = p[2];
    p += 6;
    for (i = 0; i < IMMU_HASH_SIZE; i++) {
      int hi = hexval((unsigned char)p[2 * i]), lo = hexval((unsigned char)p[2 * i + 1]);
      if (hi < 0 || lo < 0) die("%s: oracle hash is not 64 hex digits", file);
      hash[i] = (uint8_t)(hi << 4 | lo);
    }
    p += 2 * IMMU_HASH_SIZE;
    if (p[0] != '"' || p[1] != ']') die("%s: oracle op: bad hash end", file);
    p += 2;
    tab = find_table(v, name, nlen);
    if (tab < 0) die("%s: oracle names table %.*s, which the catalog does not have", file, (int)nlen, name);
    update_key(v, tab, (int64_t)pk, op, hash, t);
  }
}

static void add_file(verif_t *v, const char *path) {
  size_t i;
  for (i = 0; i < v->nfiles; i++)
    if (strcmp(v->files[i].path, path) == 0) return;
  if (v->nfiles == MAX_FILES) die("more than %d oracle files", MAX_FILES);
  if (v->nfiles == v->capfiles) {
    size_t nc = v->capfiles ? v->capfiles * 2 : 8;
    ofile_t *nf = realloc(v->files, nc * sizeof *nf);
    if (!nf) die("out of memory");
    v->files = nf;
    v->capfiles = nc;
  }
  snprintf(v->files[v->nfiles].path, PATH_LEN, "%s", path);
  v->files[v->nfiles].off = 0;
  v->nfiles++;
}

/* Reads every oracle file from its last complete line on. */
static void scan_oracle(verif_t *v) {
  DIR *d = opendir(v->dir);
  struct dirent *de;
  size_t i;
  if (!d) die("cannot read %s: %s", v->dir, strerror(errno));
  while ((de = readdir(d)) != NULL) {
    size_t n = strlen(de->d_name);
    char path[PATH_LEN];
    if (strncmp(de->d_name, "oracle-", 7) != 0 || n < 13 || strcmp(de->d_name + n - 6, ".jsonl") != 0) continue;
    snprintf(path, sizeof path, "%s/%s", v->dir, de->d_name);
    add_file(v, path);
  }
  closedir(d);
  if (v->nfiles == 0) return;
  if (v->cap_slots == 0) rehash(v, 4096);
  for (i = 0; i < v->nfiles; i++) {
    ofile_t *f = &v->files[i];
    FILE *fp = fopen(f->path, "r");
    if (!fp) {
      if (errno == ENOENT) continue;
      die("cannot open %s: %s", f->path, strerror(errno));
    }
    if (fseek(fp, (long)f->off, SEEK_SET) != 0) die("cannot seek %s", f->path);
    for (;;) {
      ssize_t n = getline(&v->line, &v->line_cap, fp);
      if (n < 0) break;
      if (n == 0 || v->line[n - 1] != '\n') break; /* partial line: read it next cycle */
      v->line[n - 1] = 0;
      apply_line(v, v->line, f->path);
      v->line[n - 1] = '\n';
      f->off += n;
    }
    fclose(fp);
  }
}

/* ---- events and the output line ------------------------------------------------ */

static void event(verif_t *v, ev_t cls, const char *check, int tab, int64_t pk, uint64_t tx, const char *reason) {
  static const char *const names[] = {"rejected", "violation", "backwards", "waiting"};
  if (v->detail.len) buf_str(&v->detail, ",");
  buf_str(&v->detail, "{\"class\":");
  buf_jstr(&v->detail, names[cls]);
  buf_str(&v->detail, ",\"check\":");
  buf_jstr(&v->detail, check);
  if (tab >= 0) {
    buf_str(&v->detail, ",\"table\":");
    buf_jstr(&v->detail, v->tabs[tab].name);
    buf_fmt(&v->detail, ",\"pk\":%lld", (long long)pk);
  }
  if (tx != NO_TX) buf_fmt(&v->detail, ",\"tx\":%llu", (unsigned long long)tx);
  if (reason) {
    buf_str(&v->detail, ",\"reason\":");
    buf_jstr(&v->detail, reason);
  }
  buf_str(&v->detail, "}");
  if (cls == EV_REJECTED) {
    v->c_rejected++;
    v->rejected++;
  } else if (cls == EV_VIOLATION) {
    v->c_violations++;
    v->violations++;
  } else if (cls == EV_BACKWARDS) {
    v->c_backwards = 1;
    v->backwards++;
  }
}

static void accepted(verif_t *v, const immu_state *nx) {
  v->c_checked++;
  v->checked++;
  if (nx->tx_id > v->next_max.tx_id) v->next_max = *nx;
}

/* ---- state file --------------------------------------------------------------- */

static void load_state(verif_t *v) {
  char path[PATH_LEN], buf[512];
  FILE *f;
  size_t n;
  const char *p;
  int i;
  snprintf(path, sizeof path, "%s/verifier.state", v->dir);
  f = fopen(path, "r");
  if (!f) {
    if (errno == ENOENT) return;
    die("cannot read %s: %s", path, strerror(errno));
  }
  n = fread(buf, 1, sizeof buf - 1, f);
  fclose(f);
  buf[n] = 0;
  /* Accepts the compact form save_state writes and the same with spaces. */
  p = strstr(buf, "\"tx_id\"");
  if (!p) die("%s: no tx_id", path);
  p += 7;
  while (*p == ' ' || *p == ':') p++;
  if (*p < '0' || *p > '9') die("%s: tx_id is not a number", path);
  v->trusted.tx_id = strtoull(p, NULL, 10);
  p = strstr(buf, "\"alh\"");
  if (!p) die("%s: no alh", path);
  p += 5;
  while (*p == ' ' || *p == ':') p++;
  if (*p != '"') die("%s: alh is not a string", path);
  p++;
  for (i = 0; i < IMMU_HASH_SIZE; i++) {
    int hi = hexval((unsigned char)p[2 * i]), lo = hexval((unsigned char)p[2 * i + 1]);
    if (hi < 0 || lo < 0) die("%s: alh is not 64 hex digits", path);
    v->trusted.alh[i] = (uint8_t)(hi << 4 | lo);
  }
}

/* Atomic: temp file, fsync, rename, fsync of the directory. */
static void save_state(verif_t *v) {
  char tmp[PATH_LEN], fin[PATH_LEN];
  FILE *f;
  int i, fd;
  snprintf(tmp, sizeof tmp, "%s/verifier.state.tmp", v->dir);
  snprintf(fin, sizeof fin, "%s/verifier.state", v->dir);
  f = fopen(tmp, "w");
  if (!f) die("cannot write %s: %s", tmp, strerror(errno));
  fprintf(f, "{\"tx_id\":%llu,\"alh\":\"", (unsigned long long)v->trusted.tx_id);
  for (i = 0; i < IMMU_HASH_SIZE; i++) fprintf(f, "%02x", v->trusted.alh[i]);
  fprintf(f, "\"}\n");
  if (fflush(f) != 0 || fsync(fileno(f)) != 0) die("cannot fsync %s", tmp);
  if (fclose(f) != 0) die("cannot close %s", tmp);
  if (rename(tmp, fin) != 0) die("cannot rename %s: %s", tmp, strerror(errno));
  fd = open(v->dir, O_RDONLY);
  if (fd >= 0) {
    fsync(fd);
    close(fd);
  }
}

/* ---- publication and verification ------------------------------------------------ */

/* Reads the current blob of a one-value statement into dst. Returns 0 on a SQL error. */
static int fetch_blob(sqlite3_stmt *st, sqlite3 *db, buf_t *dst, char *err, size_t errn) {
  int rc = sqlite3_step(st);
  int ok = 0;
  dst->len = 0;
  if (rc == SQLITE_ROW && sqlite3_column_type(st, 0) == SQLITE_BLOB) {
    const void *p = sqlite3_column_blob(st, 0);
    int n = sqlite3_column_bytes(st, 0);
    buf_add(dst, p, (size_t)n);
    ok = 1;
  } else {
    snprintf(err, errn, "%s", rc == SQLITE_ROW ? "publication returned no blob" : sqlite3_errmsg(db));
  }
  sqlite3_reset(st);
  return ok;
}

static void check_state_head(verif_t *v, immu_state *head, int *ok) {
  char err[512];
  sqlite3_stmt *st = v->st_state;
  *ok = 0;
  if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) == SQLITE_BLOB) {
    const unsigned char *p = sqlite3_column_blob(st, 0);
    int n = sqlite3_column_bytes(st, 0);
    v->pb_head.len = 0;
    buf_add(&v->pb_head, p, (size_t)n);
    sqlite3_reset(st);
    if (!decode_state(v->pb_head.p, v->pb_head.len, head)) {
      event(v, EV_REJECTED, "head: immu_state('unsigned') does not decode", -1, 0, NO_TX, NULL);
      return;
    }
    *ok = 1;
    return;
  }
  snprintf(err, sizeof err, "%s", sqlite3_errmsg(v->db));
  sqlite3_reset(st);
  if (strstr(err, "no committed transactions")) {
    event(v, EV_WAITING, "head", -1, 0, NO_TX, err);
    return;
  }
  event(v, EV_REJECTED, "publish: immu_state('unsigned')", -1, 0, NO_TX, err);
}

static void verify_tx(verif_t *v, const immu_state *head, uint64_t tx) {
  char err[512];
  immu_expect e;
  immu_state nx;
  sqlite3_bind_int64(v->st_vtx, 1, (sqlite3_int64)tx);
  sqlite3_bind_int64(v->st_vtx, 2, (sqlite3_int64)v->trusted.tx_id);
  if (!fetch_blob(v->st_vtx, v->db, &v->pb_vtx, err, sizeof err)) {
    event(v, EV_REJECTED, "publish: immu_verifiable_tx", -1, 0, tx, err);
    return;
  }
  memset(&e, 0, sizeof e);
  e.db_name = v->dbname;
  int64_t vt_ = mono_ns();
  int vok_ = immu_verify_tx(v->pb_vtx.p, v->pb_vtx.len, &e, tx, &v->trusted, &nx);
  vus_add(mono_ns() - vt_);
  if (!vok_) {
    event(v, EV_REJECTED, "immu_verify_tx", -1, 0, tx, immu_verify_last_error());
    return;
  }
  if (nx.tx_id != tx) {
    event(v, EV_REJECTED, "immu_verify_tx: target is not the requested tx", -1, 0, tx, NULL);
    return;
  }
  if (tx == head->tx_id && memcmp(nx.alh, head->alh, IMMU_HASH_SIZE) != 0) {
    event(v, EV_REJECTED, "immu_verify_tx: Alh of the head differs from immu_state", -1, 0, tx, NULL);
    return;
  }
  accepted(v, &nx);
}

/* Reads the live row of key (tab, pk) into *L; bytes go to v->vbytes and
   the rendering to v->render, as soakd renders a row. Returns 1 present,
   0 absent, -1 SQL error. */
static int read_live(verif_t *v, int tab, int64_t pk, live_t *L) {
  sqlite3_stmt *st = v->st_live[tab];
  const table_t *t = &v->tabs[tab];
  int i, n, rc;
  L->present = 0;
  L->ncol = 0;
  v->vbytes.len = 0;
  v->render.len = 0;
  sqlite3_bind_int64(st, 1, (sqlite3_int64)pk);
  rc = sqlite3_step(st);
  if (rc == SQLITE_DONE) {
    sqlite3_reset(st);
    return 0;
  }
  if (rc != SQLITE_ROW) {
    snprintf(v->errbuf, sizeof v->errbuf, "%s", sqlite3_errmsg(v->db));
    sqlite3_reset(st);
    return -1;
  }
  n = sqlite3_column_count(st);
  if (n != t->ncol) die("table %s: %d live columns, catalog has %d", t->name, n, t->ncol);
  for (i = 0; i < n; i++) {
    const char *cname = (const char *)sqlite3_column_name(st, i);
    int j, found = -1;
    for (j = 0; j < t->ncol; j++)
      if (strcmp(t->col_name[j], cname) == 0) found = j;
    if (found < 0) die("table %s: live column %s is not in the catalog", t->name, cname);
    L->cid[i] = t->col_id[found];
    switch (sqlite3_column_type(st, i)) {
    case SQLITE_INTEGER: {
      long long x = (long long)sqlite3_column_int64(st, i);
      buf_fmt(&v->render, "i%lld;", x);
      L->type[i] = IMMU_V_INTEGER;
      L->ival[i] = (int64_t)x;
      break;
    }
    case SQLITE_FLOAT: {
      double d = sqlite3_column_double(st, i);
      uint64_t bits;
      memcpy(&bits, &d, sizeof bits);
      buf_fmt(&v->render, "r%016llx;", (unsigned long long)bits);
      L->type[i] = IMMU_V_FLOAT;
      L->fval[i] = d;
      break;
    }
    case SQLITE_TEXT: {
      const unsigned char *p = sqlite3_column_text(st, i);
      int len = sqlite3_column_bytes(st, i);
      buf_fmt(&v->render, "t%d:", len);
      if (len > 0) buf_add(&v->render, p, (size_t)len);
      L->type[i] = IMMU_V_VARCHAR;
      L->voff[i] = v->vbytes.len;
      L->vlen[i] = (size_t)len;
      if (len > 0) buf_add(&v->vbytes, p, (size_t)len);
      break;
    }
    case SQLITE_BLOB: {
      const void *p = sqlite3_column_blob(st, i);
      int len = sqlite3_column_bytes(st, i);
      buf_fmt(&v->render, "b%d:", len);
      if (len > 0) buf_add(&v->render, p, (size_t)len);
      L->type[i] = IMMU_V_BLOB;
      L->voff[i] = v->vbytes.len;
      L->vlen[i] = (size_t)len;
      if (len > 0) buf_add(&v->vbytes, p, (size_t)len);
      break;
    }
    default:
      buf_add(&v->render, "n;", 2);
      L->type[i] = IMMU_V_NULL;
      break;
    }
  }
  sqlite3_reset(st);
  L->ncol = n;
  L->present = 1;
  immu_sha256(v->render.p, v->render.len, L->hash);
  return 1;
}

/* The expectation's row: every non-NULL column of the live row. */
static size_t build_row(const verif_t *v, const live_t *L, immu_column_value *cv) {
  size_t n = 0;
  int i;
  for (i = 0; i < L->ncol; i++) {
    immu_value *x;
    if (L->type[i] == IMMU_V_NULL) continue;
    memset(&cv[n], 0, sizeof cv[n]);
    cv[n].col_id = L->cid[i];
    x = &cv[n].v;
    x->type = (immu_value_type)L->type[i];
    if (x->type == IMMU_V_INTEGER) x->i = L->ival[i];
    if (x->type == IMMU_V_FLOAT) x->f = L->fval[i];
    if (x->type == IMMU_V_VARCHAR || x->type == IMMU_V_BLOB) {
      x->n = L->vlen[i];
      x->p = v->vbytes.p ? v->vbytes.p + L->voff[i] : NULL;
    }
    n++;
  }
  return n;
}

static void expect_key(const verif_t *v, int tab, int64_t pk, immu_expect *e, immu_key_column *kc, immu_value *pkv,
                       const immu_column_value *row, size_t nrow, int deleted) {
  memset(e, 0, sizeof *e);
  memset(kc, 0, sizeof *kc);
  memset(pkv, 0, sizeof *pkv);
  kc->col_id = v->tabs[tab].pk_col_id;
  kc->type = IMMU_V_INTEGER;
  pkv->type = IMMU_V_INTEGER;
  pkv->i = pk;
  e->db_name = v->dbname;
  e->public_key = NULL; /* unsigned deployment: the signatures must be absent */
  e->public_key_len = 0;
  e->db_id = 1;
  e->table_id = v->tabs[tab].table_id;
  e->pk_cols = kc;
  e->pk = pkv;
  e->pk_count = 1;
  /* A delete's expectation has no row (row NULL): the deleted value is not
     compared, which the verifier contract allows. */
  e->row = nrow ? row : NULL;
  e->row_count = nrow;
  e->deleted = deleted;
  e->cache = NULL;
}

static void verify_latest(verif_t *v, int tab, int64_t pk, char op, const immu_column_value *row, size_t nrow) {
  immu_expect e;
  immu_key_column kc;
  immu_value pkv;
  immu_state nx;
  immu_latest_result out;
  immu_latest_status want = op == 'd' ? IMMU_LATEST_DELETED : IMMU_LATEST_PRESENT;
  expect_key(v, tab, pk, &e, &kc, &pkv, row, nrow, op == 'd');
  int64_t vt_ = mono_ns();
  int vok_ = immu_verify_latest(v->pb_latest.p, v->pb_latest.len, &e, IMMU_REQUIRE_PROOF, &v->trusted, &nx, &out);
  vus_add(mono_ns() - vt_);
  if (!vok_) {
    event(v, EV_REJECTED, "immu_verify_latest", tab, pk, NO_TX, immu_verify_last_error());
    return;
  }
  if (out.status != want) {
    event(v, EV_REJECTED, "immu_verify_latest: status differs from the oracle", tab, pk, out.entry_tx,
          op == 'd' ? "expected DELETED" : "expected PRESENT");
    return;
  }
  accepted(v, &nx);
}

static void verify_sql(verif_t *v, int tab, int64_t pk, const immu_column_value *row, size_t nrow) {
  immu_expect e;
  immu_key_column kc;
  immu_value pkv;
  immu_state nx;
  expect_key(v, tab, pk, &e, &kc, &pkv, row, nrow, 0);
  int64_t vt_ = mono_ns();
  int vok_ = immu_verify_sql_entry(v->pb_sql.p, v->pb_sql.len, &e, &v->trusted, &nx);
  vus_add(mono_ns() - vt_);
  if (!vok_) {
    event(v, EV_REJECTED, "immu_verify_sql_entry", tab, pk, NO_TX, immu_verify_last_error());
    return;
  }
  accepted(v, &nx);
}

/* One read transaction for one key. */
static kc_t check_once(verif_t *v, size_t idx) {
  okey_t k = v->keys[idx];
  live_t L;
  char err[512];
  int rc, ok, nrow = 0, want_sql, have_sql = 0, have_latest = 0;
  immu_column_value cv[MAX_COLS];
  sqlite3_stmt *st;
  memset(cv, 0, sizeof cv);
  if (sqlite3_exec(v->db, "BEGIN", NULL, NULL, NULL) != SQLITE_OK) {
    event(v, EV_REJECTED, "publish: BEGIN", k.tab, k.pk, NO_TX, sqlite3_errmsg(v->db));
    return KC_ERROR;
  }
  rc = read_live(v, k.tab, k.pk, &L);
  if (rc < 0) {
    sqlite3_exec(v->db, "ROLLBACK", NULL, NULL, NULL);
    event(v, EV_REJECTED, "publish: live row", k.tab, k.pk, NO_TX, v->errbuf);
    return KC_ERROR;
  }
  if (k.op == 'd')
    ok = !L.present;
  else
    ok = L.present && memcmp(L.hash, k.hash, IMMU_HASH_SIZE) == 0;
  if (!ok) {
    sqlite3_exec(v->db, "ROLLBACK", NULL, NULL, NULL);
    v->mm = L;
    return KC_MISMATCH;
  }
  want_sql = k.op != 'd';
  if (want_sql) {
    st = v->st_sqlget;
    sqlite3_bind_text(st, 1, v->tabs[k.tab].name, -1, SQLITE_STATIC);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)k.pk);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)v->trusted.tx_id);
    have_sql = fetch_blob(st, v->db, &v->pb_sql, err, sizeof err);
    if (!have_sql) event(v, EV_REJECTED, "publish: immu_verifiable_sql_get", k.tab, k.pk, NO_TX, err);
  } else {
    v->skipped_deleted_sql++;
  }
  st = v->st_latest;
  sqlite3_bind_text(st, 1, v->tabs[k.tab].name, -1, SQLITE_STATIC);
  sqlite3_bind_int64(st, 2, (sqlite3_int64)k.pk);
  sqlite3_bind_int64(st, 3, (sqlite3_int64)v->trusted.tx_id);
  have_latest = fetch_blob(st, v->db, &v->pb_latest, err, sizeof err);
  if (!have_latest) event(v, EV_REJECTED, "publish: immu_verifiable_latest", k.tab, k.pk, NO_TX, err);
  if (sqlite3_exec(v->db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
    sqlite3_exec(v->db, "ROLLBACK", NULL, NULL, NULL);
    event(v, EV_REJECTED, "publish: COMMIT of the read transaction", k.tab, k.pk, NO_TX, sqlite3_errmsg(v->db));
    return KC_ERROR;
  }
  /* The expectation: the live row (hash-checked against the oracle) or none. */
  if (k.op != 'd') nrow = (int)build_row(v, &L, cv);
  if (have_sql) verify_sql(v, k.tab, k.pk, cv, (size_t)nrow);
  if (have_latest) verify_latest(v, k.tab, k.pk, k.op, cv, (size_t)nrow);
  return KC_MATCH;
}

/* Checks one key: retries while the snapshot and the oracle disagree (see the
   oracle-lag note in the header), and records a violation if they still do
   after RETRY_MAX attempts. */
static void check_key(verif_t *v, size_t idx) {
  int attempt;
  for (attempt = 0; attempt < RETRY_MAX; attempt++) {
    kc_t r;
    okey_t k;
    if (attempt) {
      nap_ns(RETRY_NS);
      if (g_stop) return;
      scan_oracle(v);
    }
    k = v->keys[idx];
    if (real_ns() - k.t < SKIP_RECENT_NS) {
      v->skipped_recent++;
      return;
    }
    r = check_once(v, idx);
    if (r != KC_MISMATCH) {
      if (attempt) v->retried++; /* matched only after a re-read: oracle lag */
      v->c_keys++;
      return;
    }
  }
  {
    okey_t k = v->keys[idx];
    char why[256], oh[65], lh[65];
    hex_str(k.hash, oh);
    hex_str(v->mm.hash, lh);
    if (k.op == 'd')
      snprintf(why, sizeof why, "oracle last op is a delete; live row %s", v->mm.present ? "present" : "absent");
    else
      snprintf(why, sizeof why, "oracle last op %c hash %s; live row %s hash %s", k.op, oh,
               v->mm.present ? "present" : "absent", v->mm.present ? lh : "-");
    event(v, EV_VIOLATION, "expectation: live row differs from the oracle's last op", k.tab, k.pk, NO_TX, why);
    v->c_keys++;
  }
}

/* ---- cycle --------------------------------------------------------------------- */

static void cycle(verif_t *v) {
  immu_state head;
  int head_ok = 0;
  memset(&head, 0, sizeof head);
  uint64_t tx = NO_TX;
  size_t picked[NSAMPLE];
  int np = 0, draw;
  int64_t now;

  v->cycles++;
  v->c_checked = v->c_rejected = v->c_violations = 0;
  v->c_backwards = 0;
  v->c_keys = 0;
  v->detail.len = 0;
  v->next_max = v->trusted;

  scan_oracle(v);
  check_state_head(v, &head, &head_ok);
  if (head_ok) {
    if (head.tx_id < v->trusted.tx_id) {
      char why[128];
      snprintf(why, sizeof why, "head tx %llu is below the trusted tx %llu", (unsigned long long)head.tx_id,
               (unsigned long long)v->trusted.tx_id);
      event(v, EV_BACKWARDS, "head", -1, 0, head.tx_id, why);
    } else {
      /* 1. one transaction */
      if (v->trusted.tx_id < head.tx_id)
        tx = v->trusted.tx_id + 1 + rnd_below(v, head.tx_id - v->trusted.tx_id);
      else
        tx = head.tx_id;
      verify_tx(v, &head, tx);
      /* 2. five keys that are at least 2 s quiet */
      now = real_ns();
      for (draw = 0; draw < DRAW_MAX && np < NSAMPLE && v->nkeys; draw++) {
        size_t i = (size_t)rnd_below(v, v->nkeys);
        int dup = 0, j;
        for (j = 0; j < np; j++)
          if (picked[j] == i) dup = 1;
        if (dup) continue;
        if (now - v->keys[i].t < SKIP_RECENT_NS) {
          v->skipped_recent++;
          continue;
        }
        picked[np++] = i;
      }
      for (draw = 0; draw < np; draw++) check_key(v, picked[draw]);
    }
  }

  /* Advance the trusted state to the highest verified state (never back). */
  if (v->next_max.tx_id > v->trusted.tx_id) {
    v->trusted = v->next_max;
    save_state(v);
  }

  {
    buf_t line;
    char head_txt[32];
    int i;
    memset(&line, 0, sizeof line);
    if (head_ok)
      snprintf(head_txt, sizeof head_txt, "%llu", (unsigned long long)head.tx_id);
    else
      snprintf(head_txt, sizeof head_txt, "null");
    buf_fmt(&line, "{\"t\":%lld,\"trusted_tx\":%llu,\"head_tx\":%s,\"tx\":", (long long)real_ns(),
            (unsigned long long)v->trusted.tx_id, head_txt);
    if (tx == NO_TX)
      buf_str(&line, "null");
    else
      buf_fmt(&line, "%llu", (unsigned long long)tx);
    buf_fmt(&line, ",\"keys\":%d,\"sampled\":[", v->c_keys);
    for (i = 0; i < np; i++) {
      const okey_t *k = &v->keys[picked[i]];
      if (i) buf_str(&line, ",");
      buf_str(&line, "{\"table\":");
      buf_jstr(&line, v->tabs[k->tab].name);
      buf_fmt(&line, ",\"pk\":%lld,\"op\":\"%c\"}", (long long)k->pk, k->op);
    }
    buf_str(&line, "],\"verify_us\":[");
    for (i = 0; i < g_nvus; i++) buf_fmt(&line, i ? ",%lld" : "%lld", (long long)g_vus[i]);
    g_nvus = 0;
    buf_fmt(&line, "],\"checked\":%llu,\"rejected\":%llu,\"violations\":%llu,\"backwards\":%d,\"detail\":[",
            v->c_checked, v->c_rejected, v->c_violations, v->c_backwards);
    buf_add(&line, v->detail.p, v->detail.len);
    buf_str(&line, "]}\n");
    fwrite(line.p, 1, line.len, v->jsonl);
    fflush(v->jsonl);
    fsync(fileno(v->jsonl));
    free(line.p);
  }
}

/* ---- setup and main ------------------------------------------------------------- */

static void open_db(verif_t *v) {
  char path[PATH_LEN];
  struct stat sb;
  int rc;
  snprintf(path, sizeof path, "%s/immu.db", v->dir);
  if (stat(path, &sb) != 0) die("no database at %s", path);
  rc = sqlite3_open_v2(path, &v->db, SQLITE_OPEN_READONLY, NULL);
  if (rc != SQLITE_OK) die("cannot open %s read-only: %s", path, sqlite3_errmsg(v->db));
  if (immu_register(v->db) != SQLITE_OK) die("immu_register: %s", sqlite3_errmsg(v->db));
  sqlite3_busy_timeout(v->db, 5000);
}

static void prepare_all(verif_t *v) {
  int i;
  char sql[512];
  prepare(v->db, &v->st_state, "SELECT immu_state('unsigned')");
  prepare(v->db, &v->st_vtx, "SELECT immu_verifiable_tx(?1, ?2)");
  prepare(v->db, &v->st_sqlget, "SELECT immu_verifiable_sql_get(?1, ?2, ?3)");
  prepare(v->db, &v->st_latest, "SELECT immu_verifiable_latest(?1, ?2, ?3)");
  for (i = 0; i < v->ntab; i++) {
    snprintf(sql, sizeof sql, "SELECT * FROM \"%s\" WHERE \"%s\" = ?1", v->tabs[i].name, v->tabs[i].pk_name);
    prepare(v->db, &v->st_live[i], sql);
  }
}

static void load_db_name(verif_t *v) {
  sqlite3_stmt *st = NULL;
  prepare(v->db, &st, "SELECT value FROM _immu_meta WHERE key = 'db_name'");
  if (sqlite3_step(st) != SQLITE_ROW) die("no db_name in _immu_meta");
  {
    const unsigned char *txt = sqlite3_column_text(st, 0); /* text before bytes, as SQLite requires */
    v->dbname_len = (size_t)sqlite3_column_bytes(st, 0);
    if (v->dbname_len == 0 || v->dbname_len >= sizeof v->dbname) die("db_name has a bad length");
    memcpy(v->dbname, txt, v->dbname_len);
  }
  v->dbname[v->dbname_len] = 0;
  sqlite3_finalize(st);
}

static void usage(void) {
  fprintf(stderr, "usage: verifier -dir DIR [-interval SECONDS] [-duration SECONDS] [-seed N]\n");
  exit(2);
}

int main(int argc, char **argv) {
  verif_t v;
  double interval = 10.0, duration = 0.0;
  int64_t interval_ns, duration_ns, start;
  uint64_t seed = 0;
  int have_seed = 0, i;
  char path[PATH_LEN];
  struct sigaction sa;

  memset(&v, 0, sizeof v);
  v.dir[0] = 0;
  for (i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-dir") == 0 && i + 1 < argc) {
      snprintf(v.dir, sizeof v.dir, "%s", argv[++i]);
    } else if (strcmp(argv[i], "-interval") == 0 && i + 1 < argc) {
      interval = atof(argv[++i]);
    } else if (strcmp(argv[i], "-duration") == 0 && i + 1 < argc) {
      duration = atof(argv[++i]);
    } else if (strcmp(argv[i], "-seed") == 0 && i + 1 < argc) {
      seed = strtoull(argv[++i], NULL, 10);
      have_seed = 1;
    } else {
      usage();
    }
  }
  if (!v.dir[0] || interval <= 0 || duration < 0) usage();
  interval_ns = (int64_t)(interval * 1e9);
  duration_ns = (int64_t)(duration * 1e9);
  if (!have_seed) seed = (uint64_t)real_ns();
  v.rng = seed ? seed : 0x9E3779B97F4A7C15ULL;

  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_signal;
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGINT, &sa, NULL);

  open_db(&v);
  load_catalog(&v);
  load_db_name(&v);
  prepare_all(&v);
  load_state(&v);

  snprintf(path, sizeof path, "%s/verifier.jsonl", v.dir);
  v.jsonl = fopen(path, "a");
  if (!v.jsonl) die("cannot append to %s: %s", path, strerror(errno));

  printf("verifier: %s, seed %llu, interval %.3g s, duration %.3g s, trusted tx %llu\n", v.dir,
         (unsigned long long)seed, interval, duration, (unsigned long long)v.trusted.tx_id);
  fflush(stdout);

  start = mono_ns();
  while (!g_stop) {
    int64_t cycle_start = mono_ns(), until;
    if (duration_ns > 0 && cycle_start - start >= duration_ns) break;
    cycle(&v);
    until = cycle_start + interval_ns;
    while (!g_stop && mono_ns() < until) {
      if (duration_ns > 0 && mono_ns() - start >= duration_ns) break;
      nap_ns(SLICE_NS);
    }
  }

  printf("verifier: %llu cycles, checked %llu, rejected %llu, violations %llu, backwards %llu, "
         "skipped recent %llu, deleted keys checked (latest only) %llu, oracle-lag retries %llu, trusted tx %llu\n",
         v.cycles, v.checked, v.rejected, v.violations, v.backwards, v.skipped_recent, v.skipped_deleted_sql, v.retried,
         (unsigned long long)v.trusted.tx_id);
  fclose(v.jsonl);
  for (i = 0; i < v.ntab; i++) sqlite3_finalize(v.st_live[i]);
  sqlite3_finalize(v.st_state);
  sqlite3_finalize(v.st_vtx);
  sqlite3_finalize(v.st_sqlget);
  sqlite3_finalize(v.st_latest);
  sqlite3_close(v.db);
  return 0;
}
