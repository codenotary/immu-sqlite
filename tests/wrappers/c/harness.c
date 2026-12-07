/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Wrapper harness for C, static form (decisions phase5.md §2, W1 and W2).
 *
 *   harness MODE WRAPPERS_DIR WORK_DIR OUT_FILE NAME
 *
 * MODE
 *   register    immu_register(db) after every open (the documented C path)
 *   auto        sqlite3_auto_extension(sqlite3_immu_init) once (non-Apple only)
 *   apple-auto  negative case N4: on Apple's system SQLite the auto extension
 *               is ignored; asserts that immu_init is missing and that a
 *               ledgered write to WORK_DIR/NAME.db (made by a "register" run)
 *               fails. Writes nothing to OUT_FILE.
 *
 * Runs connect.sql + scenario.sql, every line of checks.tsv on a fresh
 * connection, then report.sql, and writes k=v lines to OUT_FILE.
 */
#include "immu.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *mode, *wdir;
static char db_path[4096];

static char *slurp(const char *name) {
  char path[4096];
  FILE *f;
  long n;
  char *s;
  snprintf(path, sizeof path, "%s/%s", wdir, name);
  f = fopen(path, "rb");
  if (!f) {
    fprintf(stderr, "cannot open %s\n", path);
    exit(2);
  }
  fseek(f, 0, SEEK_END);
  n = ftell(f);
  fseek(f, 0, SEEK_SET);
  s = malloc((size_t)n + 1);
  if (!s || fread(s, 1, (size_t)n, f) != (size_t)n) exit(2);
  s[n] = 0;
  fclose(f);
  return s;
}

static void must(sqlite3 *db, const char *sql) {
  char *err = 0;
  if (sqlite3_exec(db, sql, 0, 0, &err) != SQLITE_OK) {
    fprintf(stderr, "FAIL: %s\n  -> %s\n", sql, err ? err : "?");
    exit(1);
  }
}

static void auto_ext(int on) {
  /* The cast is the documented way to pass the entry point. */
  void (*entry)(void) = (void (*)(void))sqlite3_immu_init;
  if (on)
    sqlite3_auto_extension(entry);
  else
    sqlite3_cancel_auto_extension(entry);
}

static sqlite3 *connect(int with_ext) {
  sqlite3 *db;
  int is_auto = strcmp(mode, "auto") == 0;
  if (is_auto && !with_ext) auto_ext(0);
  if (sqlite3_open(db_path, &db) != SQLITE_OK) {
    fprintf(stderr, "open %s: %s\n", db_path, sqlite3_errmsg(db));
    exit(1);
  }
  if (is_auto && !with_ext) auto_ext(1);
  if (with_ext) {
    if (strcmp(mode, "register") == 0 && immu_register(db) != SQLITE_OK) {
      fprintf(stderr, "immu_register: %s\n", sqlite3_errmsg(db));
      exit(1);
    }
    must(db, slurp("connect.sql"));
  }
  return db;
}

static int apple_auto(void) {
  sqlite3 *db;
  char *err = 0;
  int ok = 1;
  auto_ext(1);
  if (sqlite3_open(":memory:", &db) != SQLITE_OK) return 1;
  if (sqlite3_exec(db, "SELECT immu_init('x')", 0, 0, &err) == SQLITE_OK || !err ||
      !strstr(err, "no such function: immu_init")) {
    printf("UNEXPECTED: immu_init on an auto-extension connection: %s\n", err ? err : "succeeded");
    ok = 0;
  } else
    printf("expected failure: SELECT immu_init('x') -> %s\n", err);
  sqlite3_free(err);
  err = 0;
  sqlite3_close(db);
  if (sqlite3_open(db_path, &db) != SQLITE_OK) return 1;
  if (sqlite3_exec(db, "INSERT INTO orders VALUES (12, 'auto', 1.0)", 0, 0, &err) == SQLITE_OK || !err ||
      !strstr(err, "no such function: immu_record")) {
    printf("UNEXPECTED: ledgered write on an auto-extension connection: %s\n", err ? err : "succeeded");
    ok = 0;
  } else
    printf("expected failure: ledgered write fails closed -> %s\n", err);
  sqlite3_free(err);
  sqlite3_close(db);
  return ok ? 0 : 1;
}

int main(int argc, char **argv) {
  const char *out_path;
  sqlite3 *db;
  sqlite3_stmt *st;
  char *checks, *line, *next;
  int total = 0, failed = 0;
  FILE *out;
  if (argc != 6) {
    fprintf(stderr, "usage: harness MODE WRAPPERS_DIR WORK_DIR OUT_FILE NAME\n");
    return 2;
  }
  mode = argv[1];
  wdir = argv[2];
  out_path = argv[4];
  snprintf(db_path, sizeof db_path, "%s/%s.db", argv[3], argv[5]);
  if (strcmp(mode, "apple-auto") == 0) return apple_auto();
  if (strcmp(mode, "register") != 0 && strcmp(mode, "auto") != 0) return 2;
  if (strcmp(mode, "auto") == 0) auto_ext(1);
  {
    const char *sfx[] = {"", "-wal", "-shm", "-journal"};
    char p[4200];
    for (int i = 0; i < 4; i++) {
      snprintf(p, sizeof p, "%s%s", db_path, sfx[i]);
      remove(p);
    }
  }

  db = connect(1);
  must(db, slurp("scenario.sql"));
  sqlite3_close(db);

  checks = slurp("checks.tsv");
  for (line = checks; line && *line; line = next) {
    char *conn, *expect, *sql, *t1, *t2, *err = 0;
    next = strchr(line, '\n');
    if (next) *next++ = 0;
    if (!*line || *line == '#') continue;
    t1 = strchr(line, '\t');
    t2 = t1 ? strchr(t1 + 1, '\t') : 0;
    if (!t2) {
      fprintf(stderr, "bad checks.tsv line: %s\n", line);
      return 2;
    }
    *t1 = *t2 = 0;
    conn = line;
    expect = t1 + 1 + strlen("error:");
    sql = t2 + 1;
    total++;
    db = connect(strcmp(conn, "ext") == 0);
    if (sqlite3_exec(db, sql, 0, 0, &err) == SQLITE_OK) {
      printf("CHECK FAIL (no error): %s\n", sql);
      failed++;
    } else if (!err || !strstr(err, expect)) {
      printf("CHECK FAIL (wrong error): %s -> %s\n", sql, err ? err : "?");
      failed++;
    } else
      printf("check ok: %s -> %s\n", sql, err);
    sqlite3_free(err);
    sqlite3_close(db);
  }

  db = connect(1);
  if (sqlite3_prepare_v2(db, slurp("report.sql"), -1, &st, 0) != SQLITE_OK) {
    fprintf(stderr, "report: %s\n", sqlite3_errmsg(db));
    return 1;
  }
  out = fopen(out_path, "w");
  if (!out) return 2;
  fprintf(out, "wrapper=C static, %s\nchecks=%d/%d\n", mode, total - failed, total);
  while (sqlite3_step(st) == SQLITE_ROW)
    fprintf(out, "%s=%s\n", (const char *)sqlite3_column_text(st, 0),
            sqlite3_column_text(st, 1) ? (const char *)sqlite3_column_text(st, 1) : "");
  if (sqlite3_finalize(st) != SQLITE_OK) {
    fprintf(stderr, "report: %s\n", sqlite3_errmsg(db));
    return 1;
  }
  fclose(out);
  sqlite3_close(db);
  return failed ? 1 : 0;
}
