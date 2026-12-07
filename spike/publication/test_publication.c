/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Gate C tests: committed-only publication.
 *
 * Usage: test_publication <scratch-dir>
 * Runs every case in journal_mode DELETE and journal_mode WAL. Prints one
 * line per check and exits non-zero if any check fails.
 */
#define _POSIX_C_SOURCE 200809L
#include "pub.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *g_dir;
static const char *g_mode; /* "delete" or "wal" */
static int g_fail, g_pass;

#define CHECK(cond, ...)                                  \
  do {                                                    \
    if (cond) {                                           \
      g_pass++;                                           \
      printf("  ok   [%s] ", g_mode);                     \
    } else {                                              \
      g_fail++;                                           \
      printf("  FAIL [%s] ", g_mode);                     \
    }                                                     \
    printf(__VA_ARGS__);                                  \
    printf("\n");                                         \
  } while (0)

static void path_for(char *buf, size_t n, const char *name) {
  snprintf(buf, n, "%s/%s-%s.db", g_dir, name, g_mode);
}

static void remove_db(const char *path) {
  char b[1024];
  unlink(path);
  snprintf(b, sizeof b, "%s-journal", path); unlink(b);
  snprintf(b, sizeof b, "%s-wal", path); unlink(b);
  snprintf(b, sizeof b, "%s-shm", path); unlink(b);
}

static long file_size(const char *path) {
  struct stat s;
  return stat(path, &s) == 0 ? (long)s.st_size : -1;
}

static int run(sqlite3 *db, const char *sql) {
  char *err = 0;
  int rc = sqlite3_exec(db, sql, 0, 0, &err);
  if (rc != SQLITE_OK) {
    fprintf(stderr, "    sql error (%s): %s\n", sql, err ? err : "?");
    sqlite3_free(err);
  }
  return rc;
}

static sqlite3 *open_conn(const char *path, const char *sync) {
  sqlite3 *db;
  char pragmas[256];
  if (sqlite3_open(path, &db) != SQLITE_OK) {
    fprintf(stderr, "open %s failed\n", path);
    exit(2);
  }
  pub_register(db);
  snprintf(pragmas, sizeof pragmas,
           "PRAGMA busy_timeout = 2000; PRAGMA journal_mode = %s; PRAGMA synchronous = %s;",
           g_mode, sync);
  run(db, pragmas);
  return db;
}

static sqlite3 *fresh(const char *name, char *path, size_t n) {
  sqlite3 *db;
  path_for(path, n, name);
  remove_db(path);
  db = open_conn(path, "FULL");
  pub_init_schema(db);
  run(db,
      "CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT NOT NULL UNIQUE) STRICT;"
      "CREATE TRIGGER t_ai AFTER INSERT ON t BEGIN SELECT immu_record(NEW.v); END;");
  return db;
}

/* Calls immu_state(). Returns 1 and fills out on success, 0 and fills err. */
static int state(sqlite3 *db, char *out, size_t n, char *err, size_t en) {
  sqlite3_stmt *st;
  int rc = sqlite3_prepare_v2(db, "SELECT immu_state()", -1, &st, 0);
  out[0] = err[0] = 0;
  if (rc == SQLITE_OK) rc = sqlite3_step(st);
  if (rc == SQLITE_ROW) {
    snprintf(out, n, "%s", (const char *)sqlite3_column_text(st, 0));
    sqlite3_finalize(st);
    return 1;
  }
  snprintf(err, en, "%s", sqlite3_errmsg(db));
  sqlite3_finalize(st);
  return 0;
}

static void expect_state(sqlite3 *db, const char *want, const char *label) {
  char out[4096], err[512];
  int ok = state(db, out, sizeof out, err, sizeof err);
  if (ok)
    CHECK(strcmp(out, want) == 0, "%s: state \"%s\" (want \"%s\")", label, out, want);
  else
    CHECK(0, "%s: state failed: %s (want \"%s\")", label, err, want);
}

static void expect_state_err(sqlite3 *db, const char *substr, const char *label) {
  char out[4096], err[512];
  int ok = state(db, out, sizeof out, err, sizeof err);
  CHECK(!ok && strstr(err, substr), "%s: %s", label, ok ? "unexpectedly succeeded" : err);
}

static void expect_exec_err(sqlite3 *db, const char *sql, const char *substr, const char *label) {
  char *err = 0;
  int rc = sqlite3_exec(db, sql, 0, 0, &err);
  CHECK(rc != SQLITE_OK && err && strstr(err, substr), "%s: %s", label,
        rc == SQLITE_OK ? "unexpectedly succeeded" : err);
  sqlite3_free(err);
}

/* ---- C1: fails inside a write transaction on the same connection ---- */
static void c1_same_connection(void) {
  char path[1024];
  sqlite3 *db = fresh("c1", path, sizeof path);
  printf(" C1 publication fails inside a write transaction on the same connection\n");
  run(db, "INSERT INTO t (v) VALUES ('a')");
  expect_state(db, "1:a", "after autocommit insert");

  run(db, "BEGIN; INSERT INTO t (v) VALUES ('b');");
  expect_state_err(db, "inside a write transaction", "BEGIN + insert, uncommitted");
  run(db, "COMMIT");
  expect_state(db, "1:a|2:b", "after COMMIT");

  run(db, "BEGIN IMMEDIATE");
  expect_state_err(db, "inside a write transaction", "BEGIN IMMEDIATE, nothing written yet");
  run(db, "ROLLBACK");

  run(db, "BEGIN");
  expect_state(db, "1:a|2:b", "deferred BEGIN with no write is a read transaction: allowed");
  run(db, "COMMIT");

  run(db, "CREATE TABLE sink (s TEXT)");
  expect_exec_err(db, "INSERT INTO sink SELECT immu_state()", "inside a write transaction",
                  "publication called from a writing statement");
  sqlite3_close(db);
}

/* ---- C2: a second connection sees only committed data ---- */
static void c2_second_connection(void) {
  char path[1024];
  sqlite3 *a = fresh("c2", path, sizeof path);
  sqlite3 *b = open_conn(path, "FULL");
  printf(" C2 a second connection sees only committed data\n");
  run(a, "INSERT INTO t (v) VALUES ('a')");
  run(a, "BEGIN; INSERT INTO t (v) VALUES ('b'), ('c');");
  expect_state(b, "1:a", "reader while writer holds uncommitted tx 2");
  run(a, "COMMIT");
  expect_state(b, "1:a|2:b,c", "reader after writer COMMIT");

  if (strcmp(g_mode, "wal") == 0) {
    /* WAL only: a reader's open snapshot keeps showing its point in time. */
    run(b, "BEGIN");
    expect_state(b, "1:a|2:b,c", "reader opens snapshot");
    run(a, "INSERT INTO t (v) VALUES ('d')");
    expect_state(b, "1:a|2:b,c", "reader inside its snapshot after another commit");
    run(b, "COMMIT");
    expect_state(b, "1:a|2:b,c|3:d", "reader after ending snapshot");
  }
  sqlite3_close(b);
  sqlite3_close(a);
}

/* ---- C3: fails when synchronous is below FULL ---- */
static void c3_synchronous(void) {
  char path[1024];
  sqlite3 *db = fresh("c3", path, sizeof path);
  printf(" C3 publication fails when PRAGMA synchronous is below FULL\n");
  run(db, "INSERT INTO t (v) VALUES ('a')");
  run(db, "PRAGMA synchronous = OFF");
  expect_state_err(db, "synchronous", "synchronous = OFF");
  run(db, "PRAGMA synchronous = NORMAL");
  expect_state_err(db, "synchronous", "synchronous = NORMAL");
  run(db, "PRAGMA synchronous = FULL");
  expect_state(db, "1:a", "synchronous = FULL");
  run(db, "PRAGMA synchronous = EXTRA");
  expect_state(db, "1:a", "synchronous = EXTRA");

  /* Probe, not counted: the rule checks the publishing connection only. A
     writer on another connection with synchronous = OFF commits without
     fsync, and a FULL connection can still publish that commit. */
  {
    sqlite3 *w = open_conn(path, "OFF");
    char out[4096], err[512];
    int ok;
    run(w, "INSERT INTO t (v) VALUES ('written-with-sync-off')");
    ok = state(db, out, sizeof out, err, sizeof err);
    printf("  PROBE [%s] writer synchronous=OFF, publisher FULL: %s \"%s\"\n", g_mode,
           ok ? "published" : "refused", ok ? out : err);
    sqlite3_close(w);
  }
  sqlite3_close(db);
}

/* ---- C4: rolled-back transactions and savepoints leave nothing ---- */
static void c4_rollback(void) {
  char path[1024];
  sqlite3 *db = fresh("c4", path, sizeof path);
  sqlite3 *rd = open_conn(path, "FULL");
  printf(" C4 rolled-back work is never published, including ROLLBACK TO\n");
  run(db, "INSERT INTO t (v) VALUES ('a')");

  run(db, "BEGIN; INSERT INTO t (v) VALUES ('b');");
  expect_state(rd, "1:a", "other connection during tx 2 (to be rolled back)");
  run(db, "ROLLBACK");
  expect_state(db, "1:a", "after ROLLBACK");
  run(db, "INSERT INTO t (v) VALUES ('c')");
  expect_state(db, "1:a|2:c", "next tx reuses id 2 and holds only its own entry");

  run(db, "BEGIN; SAVEPOINT s; INSERT INTO t (v) VALUES ('d'); ROLLBACK TO s;"
          "INSERT INTO t (v) VALUES ('e'); COMMIT;");
  expect_state(db, "1:a|2:c|3:e", "tx row created after savepoint, rolled back, recreated");

  run(db, "BEGIN; INSERT INTO t (v) VALUES ('f'); SAVEPOINT s; INSERT INTO t (v) VALUES ('g');"
          "ROLLBACK TO s; RELEASE s; COMMIT;");
  expect_state(db, "1:a|2:c|3:e|4:f", "entries after savepoint rolled back, earlier kept");

  run(db, "BEGIN; SAVEPOINT s; INSERT INTO t (v) VALUES ('h'); ROLLBACK TO s; COMMIT;");
  expect_state(db, "1:a|2:c|3:e|4:f", "only change rolled back to savepoint: no tx");

  run(db, "SAVEPOINT outer; INSERT INTO t (v) VALUES ('i'); ROLLBACK TO outer; RELEASE outer;");
  expect_state(db, "1:a|2:c|3:e|4:f", "SAVEPOINT used as BEGIN, rolled back");

  run(db, "BEGIN; SAVEPOINT s1; INSERT INTO t (v) VALUES ('j'); SAVEPOINT s2;"
          "INSERT INTO t (v) VALUES ('k'); ROLLBACK TO s1; INSERT INTO t (v) VALUES ('l');"
          "ROLLBACK;");
  expect_state(db, "1:a|2:c|3:e|4:f", "nested savepoints then full ROLLBACK");

  /* Failed statement in autocommit: the statement's transaction rolls back. */
  expect_exec_err(db, "INSERT INTO t (v) VALUES ('m'), ('a')", "UNIQUE", "autocommit multi-row insert fails on 2nd row");
  expect_state(db, "1:a|2:c|3:e|4:f", "after failed autocommit statement");

  /* Failed statement inside BEGIN: only that statement is undone, its tx row
     included; the next change must recreate the row. */
  run(db, "BEGIN");
  expect_exec_err(db, "INSERT INTO t (v) VALUES ('n'), ('a')", "UNIQUE", "multi-row insert fails inside BEGIN");
  run(db, "INSERT INTO t (v) VALUES ('o'); COMMIT;");
  expect_state(db, "1:a|2:c|3:e|4:f|5:o", "failed statement undone, next change recreates tx row");
  sqlite3_close(rd);
  sqlite3_close(db);
}

/* ---- C5: writer killed mid-transaction ---- */
static void c5_kill(int commit_first) {
  char path[1024], side[1100];
  int p[2];
  pid_t pid;
  sqlite3 *db = fresh(commit_first ? "c5c" : "c5k", path, sizeof path);
  long size_before, size_mid, side_mid;
  char c;

  printf(" C5 writer process killed with SIGKILL %s\n",
         commit_first ? "right after COMMIT returned" : "mid-transaction, changes spilled to disk");
  run(db, "INSERT INTO t (v) VALUES ('a')");
  expect_state(db, "1:a", "before");
  sqlite3_close(db);
  size_before = file_size(path);
  snprintf(side, sizeof side, "%s-%s", path, strcmp(g_mode, "wal") == 0 ? "wal" : "journal");

  if (pipe(p) != 0) { perror("pipe"); exit(2); }
  pid = fork();
  if (pid == 0) {
    sqlite3 *w = open_conn(path, "FULL");
    char sql[256], val[600];
    int i;
    close(p[0]);
    run(w, "PRAGMA cache_size = 10"); /* force pages out to disk mid-transaction */
    run(w, "BEGIN");
    memset(val, 'x', 500);
    val[500] = 0;
    for (i = 0; i < (commit_first ? 3 : 3000); i++) {
      /* Spill case: long values so pages leave the cache; commit case: short. */
      snprintf(sql, sizeof sql, "INSERT INTO t (v) VALUES ('k%05d%s%.*s')", i,
               commit_first ? "" : "-", commit_first ? 0 : 100, val);
      if (run(w, sql) != SQLITE_OK) _exit(3);
    }
    if (commit_first && run(w, "COMMIT") != SQLITE_OK) _exit(4);
    if (write(p[1], "r", 1) != 1) _exit(5);
    for (;;) pause();
  }
  close(p[1]);
  if (read(p[0], &c, 1) != 1) {
    CHECK(0, "child did not reach the kill point");
    return;
  }
  size_mid = file_size(path);
  side_mid = file_size(side);
  kill(pid, SIGKILL);
  waitpid(pid, 0, 0);
  close(p[0]);
  printf("    killed pid %d: db %ld -> %ld bytes, %s %ld bytes at kill\n", (int)pid,
         size_before, size_mid, strrchr(side, '-') + 1, side_mid);
  if (!commit_first) {
    if (strcmp(g_mode, "wal") == 0)
      CHECK(side_mid > 0, "uncommitted frames were in the WAL at kill time");
    else
      CHECK(side_mid > 0 && size_mid > size_before,
            "hot journal present and pages spilled into the db file at kill time");
  }

  db = open_conn(path, "FULL");
  {
    sqlite3_stmt *st;
    const char *ic = "?";
    if (sqlite3_prepare_v2(db, "PRAGMA integrity_check", -1, &st, 0) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW)
      ic = (const char *)sqlite3_column_text(st, 0);
    CHECK(strcmp(ic, "ok") == 0, "integrity_check after recovery: %s", ic);
    sqlite3_finalize(st);
  }
  if (commit_first) {
    char want[1024];
    snprintf(want, sizeof want, "1:a|2:k00000,k00001,k00002");
    expect_state(db, want, "committed tx survives the kill");
    run(db, "INSERT INTO t (v) VALUES ('after')");
    expect_state(db, strcat(want, "|3:after"), "next tx after recovery is 3");
  } else {
    expect_state(db, "1:a", "killed tx is absent, nothing partial");
    run(db, "INSERT INTO t (v) VALUES ('after')");
    expect_state(db, "1:a|2:after", "next tx after recovery reuses id 2");
  }
  sqlite3_close(db);
}

int main(int argc, char **argv) {
  const char *modes[] = {"delete", "wal"};
  int i;
  if (argc != 2) {
    fprintf(stderr, "usage: %s <scratch-dir>\n", argv[0]);
    return 2;
  }
  g_dir = argv[1];
  setvbuf(stdout, 0, _IONBF, 0);
  printf("SQLite %s (source %.20s)\n", sqlite3_libversion(), sqlite3_sourceid());
  for (i = 0; i < 2; i++) {
    g_mode = modes[i];
    printf("\n== journal_mode %s\n", g_mode);
    c1_same_connection();
    c2_second_connection();
    c3_synchronous();
    c4_rollback();
    c5_kill(0);
    c5_kill(1);
  }
  printf("\ngate C: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
