/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Plan-change 52, step 2: prototype of immu_group_commit, immu_defer_flush
 * and immu_flush (docs/decisions/group-commit.md). make_prototype.py inserts
 * this file into a copy of src/immu.c; src/ itself is not changed.
 *
 * -DIMMU_PC52_NO_PUB_SYNC builds the negative control: publication without
 * the sync. The crash test must fail against that build.
 *
 * Not done here, left for step 3: the "features required" check; replacing
 * the _immu_meta_bu trigger of a file made by an older build; the audit
 * accepting the old trigger body; skipping the sync at an unchanged data
 * version; a journal-mode check on every deferred write.
 */

#define GC_META_KEY "deferred_flush"

/* 1 if main is in WAL mode. */
static int gc_is_wal(sqlite3 *db) {
  sqlite3_stmt *st;
  int wal = 0;
  if (sqlite3_prepare_v2(db, "SELECT journal_mode FROM pragma_journal_mode", -1, &st, 0) != SQLITE_OK) return 0;
  if (sqlite3_step(st) == SQLITE_ROW) {
    const char *m = (const char *)sqlite3_column_text(st, 0);
    wal = m && sqlite3_stricmp(m, "wal") == 0;
  }
  sqlite3_finalize(st);
  return wal;
}

/* 1 if the storage of main reports power-safe overwrite. */
static int gc_psow(sqlite3 *db) {
  sqlite3_file *fd = 0;
  if (sqlite3_file_control(db, "main", SQLITE_FCNTL_FILE_POINTER, &fd) != SQLITE_OK || !fd || !fd->pMethods) return 0;
  return (fd->pMethods->xDeviceCharacteristics(fd) & SQLITE_IOCAP_POWERSAFE_OVERWRITE) != 0;
}

/* Sync the WAL file of main. The connection must have read the database
   before (the WAL is opened by the first read). */
static int gc_wal_sync(sqlite3 *db) {
  sqlite3_file *fd = 0;
  int rc = sqlite3_file_control(db, "main", SQLITE_FCNTL_JOURNAL_POINTER, &fd);
  if (rc != SQLITE_OK) return rc;
  if (!fd || !fd->pMethods) return SQLITE_IOERR_FSYNC;
  return fd->pMethods->xSync(fd, SQLITE_SYNC_FULL);
}

static int gc_synchronous(sqlite3 *db) {
  sqlite3_stmt *st;
  int v = -1;
  if (sqlite3_prepare_v2(db, "SELECT synchronous FROM pragma_synchronous('main')", -1, &st, 0) != SQLITE_OK) return -1;
  if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int(st, 0);
  sqlite3_finalize(st);
  return v;
}

/* Reasons that refuse both switches; NULL if none. */
static const char *gc_refusal(immu_conn *cs) {
  sqlite3 *db = cs->db;
  if (!sqlite3_get_autocommit(db)) return "immu: group commit cannot be changed inside a transaction (COMMIT first)";
  if (!is_initialized(cs)) return "immu: the file is not initialised; run SELECT immu_init('<name>') first";
  if (meta_int(cs, "frozen", 1) != 0) return "immu: the ledger is frozen; group commit cannot be changed";
  if (!gc_is_wal(db))
    return "immu: group commit needs WAL mode (PRAGMA journal_mode = WAL): with a rollback journal a deferred"
           " flush can corrupt the file on power loss";
  if (!gc_psow(db))
    return "immu: group commit needs storage with power-safe overwrite; this file was opened with psow=0 or"
           " its file system does not report it";
  return 0;
}

/* immu_group_commit('on' | 'off'): the file switch. */
static void fn_group_commit(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  const char *a = (const char *)sqlite3_value_text(argv[0]), *err;
  int on, rc, sync;
  (void)argc;
  if (!a || (strcmp(a, "on") && strcmp(a, "off"))) {
    sqlite3_result_error(ctx, "immu: immu_group_commit('on' | 'off')", -1);
    return;
  }
  on = strcmp(a, "on") == 0;
  if (cs->defer) {
    sqlite3_result_error(ctx, "immu: immu_group_commit is not available on a connection that defers its flush"
                              " (run SELECT immu_defer_flush(0) first)", -1);
    return;
  }
  if ((err = gc_refusal(cs)) != 0) {
    sqlite3_result_error(ctx, err, -1);
    return;
  }
  sync = gc_synchronous(db);
  if (sync != 2 && sync != 3) {
    sqlite3_result_error(ctx, "immu: immu_group_commit requires PRAGMA synchronous = FULL or EXTRA on its own"
                              " connection: its commit flushes everything before it", -1);
    return;
  }
  rc = exec_args(cs, "INSERT OR IGNORE INTO main._immu_meta (key, value) VALUES ('" GC_META_KEY "', 0)", 0);
  if (rc == SQLITE_OK) rc = exec_args(cs, "UPDATE main._immu_meta SET value = ?1 WHERE key = '" GC_META_KEY "'", "i", (sqlite3_int64)on);
  if (rc != SQLITE_OK) {
    admin_error(ctx, db, rc, 0);
    return;
  }
  sqlite3_result_int(ctx, on);
}

/* immu_flush() without the result: last tx id, then the sync. */
static int gc_flush(immu_conn *cs, sqlite3_int64 *last) {
  *last = last_tx_id(cs);
  if (*last < 0) return SQLITE_ERROR;
  if (!gc_is_wal(cs->db)) return SQLITE_OK; /* every commit was flushed by SQLite */
  return gc_wal_sync(cs->db);
}

/* immu_flush(): the id of the last transaction that is on disk for certain. */
static void fn_flush(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3_int64 last = 0;
  int rc;
  (void)argc;
  (void)argv;
  if (sqlite3_txn_state(cs->db, "main") == SQLITE_TXN_WRITE) {
    sqlite3_result_error(ctx, "immu: immu_flush is not allowed inside a write transaction (COMMIT first)", -1);
    return;
  }
  rc = gc_flush(cs, &last);
  if (rc != SQLITE_OK) {
    char *m = sqlite3_mprintf("immu: immu_flush failed (%s); do not acknowledge", last < 0 ? "not initialised" : sqlite3_errstr(rc));
    sqlite3_result_error(ctx, m, -1);
    sqlite3_free(m);
    return;
  }
  sqlite3_result_int64(ctx, last);
}

/* immu_defer_flush(1 | 0): the connection switch. */
static void fn_defer_flush(sqlite3_context *ctx, int argc, sqlite3_value **argv) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3 *db = sqlite3_context_db_handle(ctx);
  sqlite3_int64 v = sqlite3_value_int64(argv[0]), last = 0;
  const char *err;
  int rc;
  (void)argc;
  if (sqlite3_value_type(argv[0]) != SQLITE_INTEGER || (v != 0 && v != 1)) {
    sqlite3_result_error(ctx, "immu: immu_defer_flush(1 | 0)", -1);
    return;
  }
  if (v == 1) {
    if ((err = gc_refusal(cs)) != 0) {
      sqlite3_result_error(ctx, err, -1);
      return;
    }
    if (meta_int(cs, GC_META_KEY, 0) != 1) {
      sqlite3_result_error(ctx, "immu: group commit is off for this file; an administrator runs"
                                " SELECT immu_group_commit('on') first", -1);
      return;
    }
    rc = sqlite3_exec(db, "PRAGMA main.synchronous = NORMAL", 0, 0, 0);
    if (rc != SQLITE_OK || gc_synchronous(db) != 1) {
      sqlite3_result_error(ctx, "immu: immu_defer_flush could not set PRAGMA synchronous = NORMAL", -1);
      return;
    }
    cs->defer = 1;
    sqlite3_result_int(ctx, 1);
    return;
  }
  if (!sqlite3_get_autocommit(db)) {
    sqlite3_result_error(ctx, "immu: immu_defer_flush cannot be changed inside a transaction (COMMIT first)", -1);
    return;
  }
  if (cs->defer) {
    rc = gc_flush(cs, &last);
    if (rc == SQLITE_OK) rc = sqlite3_exec(db, "PRAGMA main.synchronous = FULL", 0, 0, 0);
    if (rc != SQLITE_OK || gc_synchronous(db) != 2) {
      sqlite3_result_error(ctx, "immu: immu_defer_flush(0) failed to flush or to set PRAGMA synchronous = FULL", -1);
      return;
    }
    cs->defer = 0;
  }
  sqlite3_result_int(ctx, 0);
}

typedef void (*gc_fn)(sqlite3_context *, int, sqlite3_value **);

/* Publication with the file switch on: hold a read snapshot, sync the WAL,
   then let the function read. Everything in the snapshot was written to the
   WAL before the sync began. */
static void gc_pub_call(sqlite3_context *ctx, int argc, sqlite3_value **argv, gc_fn fn) {
  immu_conn *cs = sqlite3_user_data(ctx);
  sqlite3_stmt *hold = 0;
  int held = 0;
  if (sqlite3_txn_state(cs->db, "main") != SQLITE_TXN_WRITE &&
      sqlite3_prepare_v2(cs->db, "SELECT value FROM main._immu_meta WHERE key = '" GC_META_KEY "'", -1, &hold, 0) == SQLITE_OK &&
      sqlite3_step(hold) == SQLITE_ROW && sqlite3_column_int64(hold, 0) == 1) {
    /* hold stays on its row until the function returns: the read transaction
       stays open, and the function's statements read the same snapshot. */
    held = 1;
#ifndef IMMU_PC52_NO_PUB_SYNC
    {
      int rc = gc_wal_sync(cs->db);
      if (rc != SQLITE_OK) {
        char *m = sqlite3_mprintf("immu: publication refused: the WAL could not be flushed (%s)", sqlite3_errstr(rc));
        sqlite3_finalize(hold);
        sqlite3_result_error(ctx, m, -1);
        sqlite3_free(m);
        return;
      }
    }
#endif
  }
  if (!held) {
    sqlite3_finalize(hold);
    hold = 0;
  }
  fn(ctx, argc, argv);
  sqlite3_finalize(hold);
}

/* Admin functions refuse on a connection that defers its flush. */
static void gc_admin_call(sqlite3_context *ctx, int argc, sqlite3_value **argv, gc_fn fn) {
  immu_conn *cs = sqlite3_user_data(ctx);
  if (cs->defer) {
    sqlite3_result_error(ctx, "immu: admin functions are not available on a connection that defers its flush"
                              " (run SELECT immu_defer_flush(0) first, or use another connection)", -1);
    return;
  }
  fn(ctx, argc, argv);
}
