/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Plan-change 52, crash test for group commit (docs/decisions/group-commit.md,
 * "The crash test").
 *
 * One run of a workload is recorded through crashvfs (tests/crash_vfs.h):
 * a writer that defers its flush, calls immu_flush() per batch and now and
 * then immu_checkpoint(), a publisher on a second connection, a
 * checkpointer on a third. Then, for
 * every recorded operation k and several seeds, the files a disk could hold
 * after a power loss at k are built and opened with the normal VFS.
 *
 * Violations, per image:
 *   OPEN    the file does not open, integrity_check is not ok, or immu_audit
 *           returns a row
 *   FLUSH   the head is below an id that immu_flush() had returned
 *   PUB     the head is below a transaction that a publication function had
 *           returned
 *   PREFIX  the file is not a prefix of the recorded history (the head's Alh
 *           differs, or the head is above the last commit before k)
 *   ROWS    the tables differ from their recorded content at the head
 *   WRITE   a new transaction after recovery fails, or the audit fails
 *           after it
 *
 * Modes:
 *   defer      the design; no violation is allowed
 *   ackfirst   negative control: the flushed id is noted before immu_flush()
 *              is called; FLUSH must be violated
 *   full       control of the model: the writer does not defer, every commit
 *              counts as flushed; no violation is allowed and nothing is lost
 * A build with -DIMMU_TEST_NO_PUBLICATION_SYNC is the second negative control (run
 * with --expect pub): PUB must be violated.
 *
 * Usage: test_crash_gc DIR [--mode M] [--expect none|flush|pub] [--index]
 *          [--txns N] [--seeds S] [--autockpt PAGES] [--run-seed X] [--basic]
 */
#include "crash_vfs.h"
#include "immu.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static int checks, failures;
#define CHECK(c, ...)                             \
  do {                                            \
    checks++;                                     \
    if (!(c)) {                                   \
      failures++;                                 \
      printf("FAIL %s:%d: ", __FILE__, __LINE__); \
      printf(__VA_ARGS__);                        \
      printf("\n");                               \
    }                                             \
  } while (0)

static int64_t ticking_clock(void *ctx) {
  int64_t *t = ctx;
  return (*t)++;
}
static int64_t clock_ref = 1763164800, clock_verify = 1900000000;

static int exec(sqlite3 *db, const char *sql, char **err) { return sqlite3_exec(db, sql, 0, 0, err); }

static void must(sqlite3 *db, const char *sql) {
  char *e = 0;
  int rc = exec(db, sql, &e);
  CHECK(rc == SQLITE_OK, "%s -> %s", sql, e ? e : sqlite3_errstr(rc));
  sqlite3_free(e);
}

static void must_fail(sqlite3 *db, const char *sql, const char *part) {
  char *e = 0;
  int rc = exec(db, sql, &e);
  CHECK(rc != SQLITE_OK && e && strstr(e, part), "%s -> expected an error with \"%s\", got %s", sql, part,
        rc == SQLITE_OK ? "success" : e ? e : "?");
  sqlite3_free(e);
  if (!sqlite3_get_autocommit(db)) exec(db, "ROLLBACK", 0);
}

/* First column of the first row; -1 without a row or on error. */
static sqlite3_int64 one_int(sqlite3 *db, const char *sql) {
  sqlite3_stmt *st;
  sqlite3_int64 v = -1;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) != SQLITE_OK) return -1;
  if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int64(st, 0);
  sqlite3_finalize(st);
  return v;
}

/* A blob result of n bytes into out; returns its length or -1. */
static int one_blob(sqlite3 *db, const char *sql, sqlite3_int64 arg, int has_arg, unsigned char *out, int cap) {
  sqlite3_stmt *st;
  int n = -1;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) != SQLITE_OK) return -1;
  if (has_arg) sqlite3_bind_int64(st, 1, arg);
  if (sqlite3_step(st) == SQLITE_ROW) {
    n = sqlite3_column_bytes(st, 0);
    if (n > cap) n = -2;
    else if (n > 0) memcpy(out, sqlite3_column_blob(st, 0), (size_t)n);
  }
  sqlite3_finalize(st);
  return n;
}

/* First column of the first row as text into out (cap bytes); "" without a row. */
static const char *one_text(sqlite3 *db, const char *sql, char *out, int cap) {
  sqlite3_stmt *st;
  out[0] = 0;
  if (sqlite3_prepare_v2(db, sql, -1, &st, 0) != SQLITE_OK) return out;
  if (sqlite3_step(st) == SQLITE_ROW && sqlite3_column_text(st, 0))
    snprintf(out, (size_t)cap, "%s", (const char *)sqlite3_column_text(st, 0));
  sqlite3_finalize(st);
  return out;
}

static int busy_calls;
static int count_busy(void *arg, int n) {
  (void)arg;
  (void)n;
  busy_calls++;
  return 0; /* give up at once */
}

static sqlite3 *open_db(const char *path, const char *vfs, int64_t *clock) {
  sqlite3 *db;
  if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_URI, vfs) != SQLITE_OK ||
      immu_register(db) != SQLITE_OK) {
    fprintf(stderr, "cannot open %s\n", path);
    exit(2);
  }
  immu_set_clock(db, ticking_clock, clock);
  sqlite3_busy_timeout(db, 0);
  return db;
}

static void remove_db(const char *path) {
  char p[1100];
  remove(path);
  snprintf(p, sizeof p, "%s-wal", path);
  remove(p);
  snprintf(p, sizeof p, "%s-shm", path);
  remove(p);
}

/* ---- the functions and their refusals ---------------------------------------- */

#define ROWS_2MIB "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 400)" \
                  " INSERT INTO t (v, b) SELECT i, randomblob(4000) FROM n"

/* immu_checkpoint (plan-change 53): refusals, the bound, a reader that holds
   the WAL, the busy timeout given back, a custom busy handler kept, deferred
   commits. */
static void basic_checkpoint(const char *dir) {
  char path[1024], r[256];
  sqlite3 *a, *b;
  sqlite3_stmt *st;
  time_t t0;

  snprintf(path, sizeof path, "%s/basic_ck.db", dir);
  remove_db(path);
  a = open_db(path, 0, &clock_ref);
  must_fail(a, "SELECT immu_checkpoint()", "needs WAL mode");
  must(a, "PRAGMA journal_mode = WAL; PRAGMA wal_autocheckpoint = 0; SELECT immu_init('b');"
          "CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER, b BLOB) STRICT; SELECT immu_enable('t');");
  must_fail(a, "SELECT immu_checkpoint(1, 2, 3, 4)", "immu_checkpoint([bound_mib");
  must_fail(a, "SELECT immu_checkpoint(-1)", "bound_mib must be an integer");
  must_fail(a, "SELECT immu_checkpoint('1')", "bound_mib must be an integer");
  must_fail(a, "SELECT immu_checkpoint(1, 11)", "rounds must be an integer");
  must_fail(a, "SELECT immu_checkpoint(1, 1, 60001)", "wait_ms must be an integer");
  must_fail(a, "BEGIN; SELECT immu_checkpoint();", "inside a transaction");
  must(a, "PRAGMA synchronous = OFF");
  must_fail(a, "SELECT immu_checkpoint()", "synchronous = NORMAL or above");
  must(a, "PRAGMA synchronous = FULL");

  /* Below the bound: one PASSIVE, no sync round, no RESTART. */
  must(a, ROWS_2MIB);
  one_text(a, "SELECT immu_checkpoint()", r, sizeof r);
  CHECK(strstr(r, "\"rounds\":0,\"restart\":\"no\",\"passive\":\"ok\"") != 0, "below the bound: %s", r);
  CHECK(one_int(a, "SELECT json_extract(immu_checkpoint(), '$.wal_frames')") > 400, "the WAL holds the rows");

  /* Above the bound: rounds, then RESTART; the next write starts the WAL over. */
  one_text(a, "SELECT immu_checkpoint(1)", r, sizeof r);
  CHECK(strstr(r, "\"rounds\":3,\"restart\":\"done\"") != 0, "above the bound: %s", r);
  must(a, "INSERT INTO t (v) VALUES (1)");
  CHECK(one_int(a, "SELECT json_extract(immu_checkpoint(), '$.wal_frames')") < 20, "the WAL started over");
  one_text(a, "SELECT immu_checkpoint(0, 0)", r, sizeof r);
  CHECK(strstr(r, "\"rounds\":0,\"restart\":\"done\"") != 0, "bound 0, no rounds: %s", r);

  /* A reader holds the WAL: RESTART gives up after wait_ms, the connection's
     own busy timeout comes back. */
  b = open_db(path, 0, &clock_ref);
  must(b, "BEGIN; SELECT count(*) FROM t;");
  must(a, ROWS_2MIB);
  must(a, "PRAGMA busy_timeout = 5000");
  t0 = time(0);
  one_text(a, "SELECT immu_checkpoint(1, 1, 100)", r, sizeof r);
  CHECK(strstr(r, "\"restart\":\"busy\"") != 0, "a reader holds the WAL: %s", r);
  CHECK(time(0) - t0 <= 2, "the RESTART waited about wait_ms, not the busy timeout (%lld s)", (long long)(time(0) - t0));
  CHECK(one_int(a, "PRAGMA busy_timeout") == 5000, "busy timeout given back");
  /* A custom busy handler is kept and decides. */
  sqlite3_busy_handler(a, count_busy, 0);
  busy_calls = 0;
  one_text(a, "SELECT immu_checkpoint(1, 0, 100)", r, sizeof r);
  CHECK(strstr(r, "\"restart\":\"busy\"") != 0 && busy_calls > 0, "custom handler called: %s, %d calls", r, busy_calls);
  busy_calls = 0;
  must(a, "INSERT INTO t (v) VALUES (2)");
  CHECK(busy_calls == 0, "custom handler still installed and not in the way");
  must(b, "COMMIT");
  sqlite3_busy_timeout(a, 0);
  one_text(a, "SELECT immu_checkpoint(1, 1, 100)", r, sizeof r);
  CHECK(strstr(r, "\"restart\":\"done\"") != 0, "the reader is gone: %s", r);

  /* A statement of this connection still reading: refused with the reason. */
  CHECK(sqlite3_prepare_v2(a, "SELECT id FROM t", -1, &st, 0) == SQLITE_OK && sqlite3_step(st) == SQLITE_ROW, "reader");
  must_fail(a, "SELECT immu_checkpoint(0)", "still reading");
  sqlite3_finalize(st);

  /* Deferred commits: the checkpoint syncs the WAL first; nothing is lost
     and the ledger stays intact. */
  must(a, "SELECT immu_group_commit('on'); SELECT immu_defer_flush(1);");
  must(a, ROWS_2MIB);
  one_text(a, "SELECT immu_checkpoint(1)", r, sizeof r);
  CHECK(strstr(r, "\"restart\":\"done\"") != 0, "with deferred commits: %s", r);
  CHECK(one_int(a, "SELECT immu_flush()") == one_int(a, "SELECT max(tx_id) FROM _immu_tx"), "flush after the checkpoint");
  CHECK(one_int(a, "SELECT count(*) FROM immu_audit") == 0, "audit is clean after the checkpoints");
  CHECK(one_int(a, "SELECT count(*) FROM t") == 1202, "all rows there");
  /* Not callable from a trigger or a view. */
  must(a, "SELECT immu_defer_flush(0); CREATE VIEW ck AS SELECT immu_checkpoint() AS r;");
  must_fail(a, "SELECT r FROM ck", "unsafe use of immu_checkpoint");
  /* The switch stays on when the file leaves WAL mode: publication must still work. */
  sqlite3_close(b);
  one_text(a, "PRAGMA journal_mode = DELETE", r, sizeof r);
  CHECK(!strcmp(r, "delete"), "left WAL mode: %s", r);
  must(a, "SELECT immu_state('unsigned')");
  sqlite3_close(a);
}

static void basic(const char *dir) {
  char path[1024], uri[1100];
  sqlite3 *a, *b;
  unsigned char head[40], st[256];

  /* Rollback journal: refused. */
  snprintf(path, sizeof path, "%s/basic_delete.db", dir);
  remove_db(path);
  a = open_db(path, 0, &clock_ref);
  must(a, "SELECT immu_init('b'); CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER) STRICT; SELECT immu_enable('t');");
  must_fail(a, "SELECT immu_group_commit('on')", "WAL mode");
  must_fail(a, "SELECT immu_defer_flush(1)", "WAL mode");
  must_fail(a, "SELECT immu_group_commit('yes')", "'on' | 'off'");
  CHECK(one_int(a, "SELECT immu_flush()") == one_int(a, "SELECT max(tx_id) FROM _immu_tx"), "flush without WAL returns the head");
  sqlite3_close(a);

  /* psow=0: refused. */
  snprintf(path, sizeof path, "%s/basic_psow.db", dir);
  remove_db(path);
  snprintf(uri, sizeof uri, "file:%s?psow=0", path);
  a = open_db(uri, 0, &clock_ref);
  must(a, "PRAGMA journal_mode = WAL; SELECT immu_init('b');");
  must_fail(a, "SELECT immu_group_commit('on')", "power-safe overwrite");
  sqlite3_close(a);

  snprintf(path, sizeof path, "%s/basic.db", dir);
  remove_db(path);
  a = open_db(path, 0, &clock_ref);
  must(a, "PRAGMA journal_mode = WAL; SELECT immu_init('b');"
          "CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER) STRICT; SELECT immu_enable('t');");
  b = open_db(path, 0, &clock_ref);

  /* Switch off: NORMAL fails as today, the connection switch is refused. */
  must_fail(b, "SELECT immu_defer_flush(1)", "group commit is off");
  must(b, "PRAGMA synchronous = NORMAL");
  must_fail(b, "INSERT INTO t VALUES (1, 1)", "require PRAGMA synchronous = FULL");
  must(b, "PRAGMA synchronous = FULL");
  must_fail(a, "BEGIN; SELECT immu_group_commit('on');", "inside a transaction");
  must(a, "PRAGMA synchronous = NORMAL");
  must_fail(a, "SELECT immu_group_commit('on')", "requires PRAGMA synchronous = FULL");
  must(a, "PRAGMA synchronous = FULL");
  CHECK(one_int(a, "SELECT count(*) FROM _immu_meta WHERE key = 'deferred_flush'") == 0, "no key before the switch");
  /* 'off' on a file that never had the switch changes nothing. */
  must(a, "SELECT immu_group_commit('off')");
  CHECK(one_int(a, "SELECT count(*) FROM _immu_meta WHERE key IN ('deferred_flush', 'required_features')") == 0,
        "'off' on a fresh file adds no key");
  CHECK(one_int(a, "SELECT instr(sql, 'deferred_flush') FROM sqlite_schema WHERE name = '_immu_meta_bu'") == 0,
        "a file without the switch keeps the original trigger");
  CHECK(one_int(a, "SELECT count(*) FROM immu_audit") == 0, "audit is clean before the switch");

  must(a, "SELECT immu_group_commit('on')");
  CHECK(one_int(a, "SELECT instr(sql, 'deferred_flush') FROM sqlite_schema WHERE name = '_immu_meta_bu'") > 0,
        "'on' replaces the trigger");
  CHECK(one_int(a, "SELECT value FROM _immu_meta WHERE key = 'required_features'") == 1, "'on' sets the required feature");
  must_fail(a, "UPDATE _immu_meta SET value = 0 WHERE key = 'required_features'", "only allows changing");
  must_fail(a, "UPDATE _immu_meta SET value = 'x' WHERE key = 'db_name'", "only allows changing");
  CHECK(one_int(a, "SELECT value FROM _immu_meta WHERE key = 'deferred_flush'") == 1, "key is 1");
  CHECK(one_int(a, "SELECT count(*) FROM immu_audit") == 0, "audit is clean with the switch on");

  /* Switch on, connection not marked: NORMAL still fails. */
  must(b, "PRAGMA synchronous = NORMAL");
  must_fail(b, "INSERT INTO t VALUES (1, 1)", "require PRAGMA synchronous = FULL");
  must(b, "PRAGMA synchronous = FULL");

  /* The marked connection. */
  must_fail(b, "BEGIN; SELECT immu_defer_flush(1);", "inside a transaction");
  must_fail(b, "SELECT immu_defer_flush(2)", "(1 | 0)");
  must(b, "SELECT immu_defer_flush(1)");
  CHECK(one_int(b, "PRAGMA synchronous") == 1, "defer sets NORMAL");
  must(b, "INSERT INTO t VALUES (1, 10)");
  must(b, "INSERT INTO t VALUES (2, 20)");
  must_fail(b, "SELECT immu_state()", "publication requires PRAGMA synchronous = FULL");
  must_fail(b, "SELECT immu_head()", "publication requires PRAGMA synchronous = FULL");
  must_fail(b, "SELECT immu_enable('t')", "defers its flush");
  must_fail(b, "SELECT immu_group_commit('off')", "defers its flush");
  must_fail(b, "SELECT immu_freeze('x')", "defers its flush");
  must_fail(b, "BEGIN IMMEDIATE; SELECT immu_flush();", "inside a write transaction");
  CHECK(one_int(b, "SELECT immu_flush()") == one_int(b, "SELECT max(tx_id) FROM _immu_tx"), "flush returns the head");
  /* FULL for a single commit on a marked connection. */
  must(b, "PRAGMA synchronous = FULL; INSERT INTO t VALUES (3, 30); PRAGMA synchronous = NORMAL;");
  /* OFF is never accepted. */
  must(b, "PRAGMA synchronous = OFF");
  must_fail(b, "INSERT INTO t VALUES (4, 40)", "require PRAGMA synchronous = FULL");
  must(b, "PRAGMA synchronous = NORMAL");

  /* Publication on the other connection sees the deferred commits. */
  CHECK(one_blob(a, "SELECT immu_head()", 0, 0, head, 40) == 40, "head");
  CHECK(head[7] == (unsigned char)one_int(b, "SELECT max(tx_id) FROM _immu_tx"), "head is the last commit");
  CHECK(one_blob(a, "SELECT immu_state()", 0, 0, st, sizeof st) > 32, "state");
  must_fail(a, "BEGIN IMMEDIATE; SELECT immu_state();", "write transaction");

  /* Switch off while the writer defers: its next ledgered write fails. */
  must(a, "SELECT immu_group_commit('off')");
  must_fail(b, "INSERT INTO t VALUES (5, 50)", "switched off");
  must_fail(b, "SELECT immu_defer_flush(1)", "group commit is off");
  must(b, "SELECT immu_defer_flush(0)");
  CHECK(one_int(b, "PRAGMA synchronous") == 2, "defer(0) sets FULL");
  must(b, "INSERT INTO t VALUES (5, 50)");
  must(b, "SELECT immu_defer_flush(0)");

  /* Frozen: refused. */
  must(a, "SELECT immu_freeze('test')");
  must_fail(a, "SELECT immu_group_commit('on')", "frozen");
  must_fail(b, "SELECT immu_defer_flush(1)", "frozen");
  CHECK(one_int(a, "SELECT count(*) FROM immu_audit") == 0, "audit is clean at the end");
  sqlite3_close(a);
  sqlite3_close(b);

  /* A deferring connection that leaves WAL mode: its next ledgered write fails. */
  snprintf(path, sizeof path, "%s/basic_mode.db", dir);
  remove_db(path);
  a = open_db(path, 0, &clock_ref);
  must(a, "PRAGMA journal_mode = WAL; SELECT immu_init('b');"
          "CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER) STRICT; SELECT immu_enable('t');"
          "SELECT immu_group_commit('on'); SELECT immu_defer_flush(1); INSERT INTO t VALUES (1, 1);");
  must(a, "PRAGMA journal_mode = DELETE");
  must_fail(a, "INSERT INTO t VALUES (2, 2)", "needs WAL mode");
  /* Switching off works without WAL mode. */
  must(a, "SELECT immu_defer_flush(0); SELECT immu_group_commit('off'); INSERT INTO t VALUES (2, 2);");
  CHECK(one_int(a, "SELECT count(*) FROM immu_audit") == 0, "audit is clean after leaving WAL mode");
  sqlite3_close(a);

  /* A file that requires a feature this build does not know: no ledgered
     write, no publication. Reads and the audit still work. */
  snprintf(path, sizeof path, "%s/basic_feature.db", dir);
  remove_db(path);
  a = open_db(path, 0, &clock_ref);
  must(a, "SELECT immu_init('b'); CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER) STRICT; SELECT immu_enable('t');"
          "INSERT INTO t VALUES (1, 1);");
  must(a, "INSERT INTO _immu_meta (key, value) VALUES ('required_features', 2)");
  must_fail(a, "INSERT INTO t VALUES (2, 2)", "requires a feature");
  must_fail(a, "SELECT immu_state()", "requires a feature");
  must_fail(a, "SELECT immu_head()", "requires a feature");
  must_fail(a, "SELECT immu_export_tx(1)", "requires a feature");
  CHECK(one_int(a, "SELECT count(*) FROM t") == 1, "plain reads work");
  sqlite3_close(a);

  basic_checkpoint(dir);
}

/* ---- the recorded run ----------------------------------------------------------- */

typedef struct {
  size_t pos; /* operations recorded when the result was in hand */
  sqlite3_int64 tx;
} marker;

typedef struct {
  unsigned char alh[32];
  sqlite3_int64 cnt, sum, mix, plain;
  size_t pos; /* operations recorded when the commit returned */
} tx_ref;

static marker *flushes, *pubs;
static size_t nflush, npub, flush_cap, pub_cap;
static tx_ref *ref; /* by tx id */
static sqlite3_int64 nref, ref_cap;

static void add_marker(marker **m, size_t *n, size_t *cap, sqlite3_int64 tx) {
  if (*n == *cap) {
    *cap = *cap ? *cap * 2 : 256;
    *m = realloc(*m, *cap * sizeof **m);
    if (!*m) exit(2);
  }
  (*m)[*n].pos = crashvfs_nops();
  (*m)[*n].tx = tx;
  (*n)++;
}

static uint64_t run_rng;
static unsigned rnd(unsigned n) {
  run_rng ^= run_rng >> 12;
  run_rng ^= run_rng << 25;
  run_rng ^= run_rng >> 27;
  return (unsigned)((run_rng * 0x2545F4914F6CDD1DULL) >> 33) % n;
}

static const char *SUMMARY_SQL =
    "SELECT count(*), coalesce(sum(v), 0), coalesce(sum(id * 31 + v + length(s)), 0),"
    " (SELECT coalesce(sum(n), 0) FROM plain) FROM t";

static void summary(sqlite3 *db, tx_ref *r) {
  sqlite3_stmt *st;
  r->cnt = r->sum = r->mix = r->plain = -1;
  if (sqlite3_prepare_v2(db, SUMMARY_SQL, -1, &st, 0) != SQLITE_OK) return;
  if (sqlite3_step(st) == SQLITE_ROW) {
    r->cnt = sqlite3_column_int64(st, 0);
    r->sum = sqlite3_column_int64(st, 1);
    r->mix = sqlite3_column_int64(st, 2);
    r->plain = sqlite3_column_int64(st, 3);
  }
  sqlite3_finalize(st);
}

/* Note the state after a commit of the writer; returns its tx id. */
static sqlite3_int64 note_commit(sqlite3 *w) {
  sqlite3_int64 tx = one_int(w, "SELECT max(tx_id) FROM _immu_tx"), i;
  if (tx + 1 > ref_cap) {
    ref_cap = (tx + 1) * 2;
    ref = realloc(ref, (size_t)ref_cap * sizeof *ref);
    if (!ref) exit(2);
  }
  for (i = nref; i <= tx; i++) memset(&ref[i], 0, sizeof ref[i]);
  if (tx + 1 > nref) nref = tx + 1;
  summary(w, &ref[tx]);
  ref[tx].pos = crashvfs_nops();
  return tx;
}

/* ImmutableState: field 2 (varint) is the tx id. The db name comes first. */
static sqlite3_int64 state_tx(const unsigned char *p, int n) {
  int i = 0;
  while (i < n) {
    int tag = p[i++], shift = 0;
    uint64_t v = 0;
    if ((tag & 7) == 0) {
      while (i < n) {
        v |= (uint64_t)(p[i] & 0x7f) << shift;
        shift += 7;
        if (!(p[i++] & 0x80)) break;
      }
      if (tag >> 3 == 2) return (sqlite3_int64)v;
    } else if ((tag & 7) == 2) {
      while (i < n) {
        v |= (uint64_t)(p[i] & 0x7f) << shift;
        shift += 7;
        if (!(p[i++] & 0x80)) break;
      }
      i += (int)v;
    } else {
      return -1;
    }
  }
  return -1;
}

enum { MODE_DEFER, MODE_ACKFIRST, MODE_FULL };

static void record_run(const char *dir, int mode, int with_index, int txns, int autockpt, size_t *setup_ops) {
  char path[1024], sql[512];
  sqlite3 *w, *p, *c;
  sqlite3_int64 next_id = 1, last = 0;
  int i, pending = 0, batch = 1 + (int)rnd(16);
  unsigned char buf[4096];

  snprintf(path, sizeof path, "%s/ref", dir);
  mkdir(path, 0777);
  snprintf(path, sizeof path, "%s/ref/crash.db", dir);
  remove_db(path);
  crashvfs_reset();
  crashvfs_record(1);
  w = open_db(path, "crashvfs", &clock_ref);
  must(w, "PRAGMA journal_mode = WAL");
  snprintf(sql, sizeof sql, "PRAGMA wal_autocheckpoint = %d", autockpt);
  must(w, sql);
  must(w, "SELECT immu_init('crash');"
          "CREATE TABLE t (id INTEGER PRIMARY KEY, v INTEGER NOT NULL, s TEXT NOT NULL) STRICT;"
          "CREATE TABLE plain (id INTEGER PRIMARY KEY, n INTEGER NOT NULL);"
          "INSERT INTO plain VALUES (1, 0);"
          "SELECT immu_enable('t');");
  if (with_index) must(w, "SELECT immu_index_enable()");
  must(w, "SELECT immu_group_commit('on')");
  p = open_db(path, "crashvfs", &clock_ref);
  c = open_db(path, "crashvfs", &clock_ref);
  must(c, "PRAGMA wal_autocheckpoint = 0");
  must(p, "PRAGMA wal_autocheckpoint = 0");
  must(w, "INSERT INTO t VALUES (0, 0, 'first')");
  last = note_commit(w);
  if (mode != MODE_FULL) must(w, "SELECT immu_defer_flush(1)");
  *setup_ops = crashvfs_nops();

  for (i = 0; i < txns; i++) {
    int nst = 1 + (int)rnd(3), s, full_once = mode != MODE_FULL && rnd(20) == 0;

    if (full_once) must(w, "PRAGMA synchronous = FULL");
    must(w, "BEGIN IMMEDIATE");
    for (s = 0; s < nst; s++) {
      unsigned k = rnd(10);
      if (k < 5 || next_id < 4) {
        snprintf(sql, sizeof sql, "INSERT INTO t VALUES (%lld, %u, 'row %u')", (long long)next_id, rnd(100000), rnd(1000));
        next_id++;
      } else if (k < 9) {
        snprintf(sql, sizeof sql, "UPDATE t SET v = %u, s = 'upd %u' WHERE id = %u", rnd(100000), rnd(1000), rnd((unsigned)next_id));
      } else {
        snprintf(sql, sizeof sql, "DELETE FROM t WHERE id = %u", 1 + rnd((unsigned)next_id - 1));
      }
      must(w, sql);
    }
    must(w, "UPDATE plain SET n = n + 1 WHERE id = 1");
    /* A ledgered change in every transaction, also when the statements
       above matched no row. */
    snprintf(sql, sizeof sql, "UPDATE t SET v = %d WHERE id = 0", i + 1);
    must(w, sql);
    must(w, "COMMIT");
    last = note_commit(w);
    pending++;
    if (full_once) {
      /* SQLite flushed this commit, and with it everything before it. */
      add_marker(&flushes, &nflush, &flush_cap, last);
      pending = 0;
      must(w, "PRAGMA synchronous = NORMAL");
    }
    if (mode == MODE_FULL) {
      add_marker(&flushes, &nflush, &flush_cap, last);
      pending = 0;
    } else if (pending >= batch) {
      sqlite3_int64 n;
      if (mode == MODE_ACKFIRST) add_marker(&flushes, &nflush, &flush_cap, last); /* too early: the control */
      n = one_int(w, "SELECT immu_flush()");
      CHECK(n == last, "immu_flush returned %lld, last commit is %lld", (long long)n, (long long)last);
      if (mode != MODE_ACKFIRST) add_marker(&flushes, &nflush, &flush_cap, n);
      pending = 0;
      batch = 1 + (int)rnd(16);
    }

    if (rnd(10) < 3) { /* the publisher */
      unsigned k = rnd(4);
      sqlite3_int64 tx = -1;
      int n;
      if (k == 0) {
        n = one_blob(p, "SELECT immu_state()", 0, 0, buf, sizeof buf);
        CHECK(n > 0, "immu_state");
        if (n > 0) tx = state_tx(buf, n);
      } else if (k == 1) {
        n = one_blob(p, "SELECT immu_head()", 0, 0, buf, sizeof buf);
        CHECK(n == 40, "immu_head");
        if (n == 40) {
          int j;
          for (tx = 0, j = 0; j < 8; j++) tx = (tx << 8) | buf[j];
        }
      } else if (k == 2) {
        tx = one_int(p, "SELECT max(tx_id) FROM _immu_tx"); /* an ordinary read: not publication */
        n = one_blob(p, "SELECT immu_tx_alh(?1)", tx, 1, buf, sizeof buf);
        CHECK(n == 32, "immu_tx_alh");
      } else {
        tx = one_int(p, "SELECT max(tx_id) FROM _immu_tx");
        n = one_blob(p, "SELECT immu_export_tx(?1)", tx, 1, buf, sizeof buf);
        CHECK(n > 0, "immu_export_tx(%lld) -> %d", (long long)tx, n);
      }
      CHECK(tx == last, "publication saw tx %lld, the last commit is %lld", (long long)tx, (long long)last);
      if (tx > 0) add_marker(&pubs, &npub, &pub_cap, tx);
    }
    if (rnd(100) < 5) /* the writer runs the checkpoint policy itself (plan-change 53), also with unflushed commits */
      must(w, rnd(2) ? "SELECT immu_checkpoint(0)" : "SELECT immu_checkpoint(0, 1, 0)");
    if (rnd(100) < 8) { /* the checkpointer */
      static const char *const ck[] = {"PRAGMA wal_checkpoint(PASSIVE)", "PRAGMA wal_checkpoint(RESTART)",
                                       "PRAGMA wal_checkpoint(TRUNCATE)"};
      must(c, ck[rnd(3)]);
    }
    if (mode != MODE_FULL && i == txns / 3) { /* the writer stops deferring, then starts again */
      must(w, "SELECT immu_defer_flush(0)");
      add_marker(&flushes, &nflush, &flush_cap, last);
      pending = 0;
      must(w, "SELECT immu_defer_flush(1)");
    }
    if (mode != MODE_FULL && i == txns / 2) { /* the file switch goes off under the writer */
      must(p, "SELECT immu_group_commit('off')");
      add_marker(&flushes, &nflush, &flush_cap, last);
      pending = 0;
      must_fail(w, "BEGIN IMMEDIATE; UPDATE t SET v = v + 1 WHERE id = 0;", "switched off");
      must(p, "SELECT immu_group_commit('on')");
    }
  }
  if (mode != MODE_FULL) {
    sqlite3_int64 n = one_int(w, "SELECT immu_flush()");
    add_marker(&flushes, &nflush, &flush_cap, n);
  }
  crashvfs_record(0);

  /* The recorded history: Alh of every transaction, from the intact file. */
  {
    sqlite3_int64 tx;
    for (tx = 1; tx < nref; tx++) CHECK(one_blob(p, "SELECT immu_tx_alh(?1)", tx, 1, ref[tx].alh, 32) == 32, "alh of tx %lld", (long long)tx);
  }
  CHECK(one_int(p, "SELECT count(*) FROM immu_audit") == 0, "the recorded run's file passes the audit");
  sqlite3_close(w);
  sqlite3_close(p);
  sqlite3_close(c);
}

/* ---- the images --------------------------------------------------------------- */

enum { V_OPEN = 1, V_FLUSH = 2, V_PUB = 4, V_PREFIX = 8, V_ROWS = 16, V_WRITE = 32 };

/* Open the image and check it. *head is its head (or -1). */
static int check_image(const char *path, size_t k, sqlite3_int64 max_flush, sqlite3_int64 max_pub, sqlite3_int64 *head) {
  sqlite3 *db;
  sqlite3_stmt *st;
  unsigned char hb[40];
  sqlite3_int64 h = -1, last_commit = 0, tx;
  tx_ref got;
  int v = 0, ok = 0;

  *head = -1;
  if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, 0) != SQLITE_OK || immu_register(db) != SQLITE_OK) {
    sqlite3_close(db);
    return V_OPEN;
  }
  immu_set_clock(db, ticking_clock, &clock_verify);
  if (sqlite3_prepare_v2(db, "PRAGMA integrity_check", -1, &st, 0) == SQLITE_OK) {
    if (sqlite3_step(st) == SQLITE_ROW) {
      const char *t = (const char *)sqlite3_column_text(st, 0);
      ok = t && !strcmp(t, "ok");
    }
    sqlite3_finalize(st);
  }
  if (!ok || one_int(db, "SELECT count(*) FROM immu_audit") != 0) v |= V_OPEN;
  if (one_blob(db, "SELECT immu_head()", 0, 0, hb, 40) == 40) {
    int j;
    for (h = 0, j = 0; j < 8; j++) h = (h << 8) | hb[j];
  }
  *head = h;
  if (h < 0) {
    sqlite3_close(db);
    return v | V_OPEN;
  }
  if (h < max_flush) v |= V_FLUSH;
  if (h < max_pub) v |= V_PUB;
  for (tx = nref - 1; tx >= 1; tx--)
    if (ref[tx].pos && ref[tx].pos <= k) {
      last_commit = tx;
      break;
    }
  /* The setup's transactions (before the first noted commit) are below every
     crash point; the head can exceed last_commit only by a commit whose
     COMMIT had not returned at k, which is tx last_commit + 1. */
  if (h >= nref || h > last_commit + 1 || (h >= 1 && memcmp(hb + 8, ref[h].alh, 32) != 0)) v |= V_PREFIX;
  else if (ref[h].pos) {
    summary(db, &got);
    if (got.cnt != ref[h].cnt || got.sum != ref[h].sum || got.mix != ref[h].mix || got.plain != ref[h].plain) v |= V_ROWS;
  }
  /* The ledger goes on after recovery. */
  if (sqlite3_exec(db, "INSERT INTO t VALUES (-1, 1, 'after the crash')", 0, 0, 0) != SQLITE_OK ||
      one_int(db, "SELECT max(tx_id) FROM _immu_tx") != h + 1 || one_int(db, "SELECT count(*) FROM immu_audit") != 0)
    v |= V_WRITE;
  sqlite3_close(db);
  return v;
}

int main(int argc, char **argv) {
  const char *dir, *expect = "none";
  char img[1024], path[1100], shm[1120];
  int mode = MODE_DEFER, with_index = 0, txns = 150, seeds = 6, autockpt = 0, do_basic = 0, i;
  size_t setup_ops = 0, total, k, fi = 0, pi = 0, nw, nt, ns;
  sqlite3_int64 max_flush = 0, max_pub = 0;
  long long images = 0, lost = 0, viol[6] = {0, 0, 0, 0, 0, 0}, bad_images = 0, pieces = 0, applied = 0;
  crash_replay *r;
  int shown = 0;

  if (argc < 2) {
    fprintf(stderr, "usage: test_crash_gc DIR [--mode defer|ackfirst|full] [--expect none|flush|pub] [--index]"
                    " [--txns N] [--seeds S] [--autockpt PAGES] [--run-seed X] [--basic]\n");
    return 2;
  }
  dir = argv[1];
  run_rng = 0x9E3779B97F4A7C15ULL;
  for (i = 2; i < argc; i++) {
    if (!strcmp(argv[i], "--index")) with_index = 1;
    else if (!strcmp(argv[i], "--basic")) do_basic = 1;
    else if (i + 1 < argc && !strcmp(argv[i], "--mode")) {
      const char *m = argv[++i];
      mode = !strcmp(m, "defer") ? MODE_DEFER : !strcmp(m, "ackfirst") ? MODE_ACKFIRST : !strcmp(m, "full") ? MODE_FULL : -1;
    } else if (i + 1 < argc && !strcmp(argv[i], "--expect")) expect = argv[++i];
    else if (i + 1 < argc && !strcmp(argv[i], "--txns")) txns = atoi(argv[++i]);
    else if (i + 1 < argc && !strcmp(argv[i], "--seeds")) seeds = atoi(argv[++i]);
    else if (i + 1 < argc && !strcmp(argv[i], "--autockpt")) autockpt = atoi(argv[++i]);
    else if (i + 1 < argc && !strcmp(argv[i], "--run-seed")) run_rng ^= (uint64_t)strtoull(argv[++i], 0, 10) * 0xD1B54A32D192ED03ULL;
    else mode = -1;
  }
  if (mode < 0 || txns < 1 || seeds < 1 || (strcmp(expect, "none") && strcmp(expect, "flush") && strcmp(expect, "pub"))) {
    fprintf(stderr, "test_crash_gc: bad arguments\n");
    return 2;
  }
  mkdir(dir, 0777);
  if (crashvfs_register() != SQLITE_OK) return 2;

  if (do_basic) {
    basic(dir);
    printf("basic: %d checks, %d failures\n", checks, failures);
    if (failures) return 1;
  }

  record_run(dir, mode, with_index, txns, autockpt, &setup_ops);
  total = crashvfs_nops();
  crashvfs_counts(&nw, &nt, &ns);
  printf("recorded run: mode %s, index %s, writer autocheckpoint %d, %d transactions (head %lld)\n",
         mode == MODE_DEFER ? "defer" : mode == MODE_ACKFIRST ? "ackfirst" : "full", with_index ? "on" : "off", autockpt, txns,
         (long long)nref - 1);
  printf("  %zu operations (%zu writes, %zu truncates, %zu syncs), %zu in the setup; %zu flush marks, %zu publications\n",
         total, nw, nt, ns, setup_ops, nflush, npub);
  if (failures) {
    printf("the recorded run failed: %d of %d checks\n", failures, checks);
    return 1;
  }

  snprintf(img, sizeof img, "%s/img", dir);
  mkdir(img, 0777);
  snprintf(path, sizeof path, "%s/crash.db", img);
  snprintf(shm, sizeof shm, "%s-shm", path);
  r = crash_replay_new();
  for (k = setup_ops; k <= total; k++) {
    int s;
    crash_replay_advance(r, k);
    while (fi < nflush && flushes[fi].pos <= k) {
      if (flushes[fi].tx > max_flush) max_flush = flushes[fi].tx;
      fi++;
    }
    while (pi < npub && pubs[pi].pos <= k) {
      if (pubs[pi].tx > max_pub) max_pub = pubs[pi].tx;
      pi++;
    }
    for (s = 0; s < seeds; s++) {
      crash_image_info info;
      sqlite3_int64 head, last_commit = 0, tx;
      int v, b;
      remove(shm);
      if (crash_replay_image(r, (unsigned)s, img, &info) != 0) {
        fprintf(stderr, "cannot write the image\n");
        return 2;
      }
      v = check_image(path, k, max_flush, max_pub, &head);
      images++;
      pieces += (long long)info.pieces;
      applied += (long long)info.applied;
      for (tx = nref - 1; tx >= 1; tx--)
        if (ref[tx].pos && ref[tx].pos <= k) {
          last_commit = tx;
          break;
        }
      if (head >= 0 && head < last_commit) lost++;
      if (v) {
        bad_images++;
        for (b = 0; b < 6; b++)
          if (v & (1 << b)) viol[b]++;
        if (shown < 5) {
          shown++;
          printf("  violation at operation %zu, seed %d: %s%s%s%s%s%s(head %lld, flushed %lld, published %lld, last commit %lld)\n",
                 k, s, v & V_OPEN ? "OPEN " : "", v & V_FLUSH ? "FLUSH " : "", v & V_PUB ? "PUB " : "",
                 v & V_PREFIX ? "PREFIX " : "", v & V_ROWS ? "ROWS " : "", v & V_WRITE ? "WRITE " : "", (long long)head,
                 (long long)max_flush, (long long)max_pub, (long long)last_commit);
        }
      }
    }
  }
  crash_replay_free(r);
  remove_db(path);

  printf("crash points: %zu (every operation after the setup, and the end), %d seeds each: %lld images\n",
         total - setup_ops + 1, seeds, images);
  printf("  unsynced pieces offered %lld, written to images %lld; images that lost a committed transaction: %lld\n", pieces,
         applied, lost);
  printf("  violations: OPEN %lld, FLUSH %lld, PUB %lld, PREFIX %lld, ROWS %lld, WRITE %lld (images with any: %lld)\n", viol[0],
         viol[1], viol[2], viol[3], viol[4], viol[5], bad_images);

  if (!strcmp(expect, "none")) {
    int ok = bad_images == 0 && (mode != MODE_FULL || lost == 0);
    /* A model that never loses anything would prove nothing. */
    if (mode == MODE_DEFER && lost == 0) {
      printf("FAIL: no image lost an unflushed transaction; the model is too kind\n");
      ok = 0;
    }
    printf("%s: no violation expected\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
  }
  {
    int want = !strcmp(expect, "flush") ? 1 : 2; /* index into viol */
    int ok = viol[want] > 0 && viol[0] == 0 && viol[3] == 0 && viol[4] == 0 && viol[5] == 0 && viol[3 - want] == 0;
    printf("%s: negative control, %s violations expected and nothing else\n", ok ? "PASS" : "FAIL",
           want == 1 ? "FLUSH" : "PUB");
    return ok ? 0 : 1;
  }
}
