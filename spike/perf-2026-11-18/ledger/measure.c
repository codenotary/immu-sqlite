/* SPDX-License-Identifier: AGPL-3.0-only */
/* Research driver: single process, deterministic TPC-C mix from bench/tpcc/tpcc.c,
   per-transaction counts (statements run, VM steps, WAL frames, pages written,
   ledger entries) and CPU time. Not part of the project. */
#include <time.h>
#include <sys/stat.h>
static time_t g_fixed_time = 0;
static time_t fixed_time(time_t *p) { time_t t = g_fixed_time ? g_fixed_time : (time)(NULL); if (p) *p = t; return t; }
#define time(x) fixed_time(x)
#define main tpcc_main
#include "../../../bench/tpcc/tpcc.c"
#undef main
#undef time
static int64_t fixed_clock(void *c) { (void)c; return 1700000000; }
#include <sys/resource.h>

static double usr_s(void) { struct rusage u; getrusage(RUSAGE_SELF, &u); return u.ru_utime.tv_sec + u.ru_utime.tv_usec / 1e6; }
static double cpu_s(void) {
  struct rusage u; getrusage(RUSAGE_SELF, &u);
  return u.ru_utime.tv_sec + u.ru_utime.tv_usec / 1e6 + u.ru_stime.tv_sec + u.ru_stime.tv_usec / 1e6;
}
static long long wal_bytes(void) { char p[4200]; struct stat s; snprintf(p, sizeof p, "%s-wal", g_db); return stat(p, &s) ? 0 : (long long)s.st_size; }
static void stmt_counts(sqlite3 *db, long long *runs, long long *steps, long long *nstmts, int verbose) {
  sqlite3_stmt *s = NULL; *runs = *steps = *nstmts = 0;
  while ((s = sqlite3_next_stmt(db, s)) != NULL) {
    int r = sqlite3_stmt_status(s, SQLITE_STMTSTATUS_RUN, 1), v = sqlite3_stmt_status(s, SQLITE_STMTSTATUS_VM_STEP, 1);
    if (verbose && r) fprintf(stderr, "  %8d runs %10d steps  %.150s\n", r, v, sqlite3_sql(s));
    *runs += r; *steps += v; (*nstmts)++;
  }
}

int main(int argc, char **argv) {
  int n = 5000, ckpt = 1000, only = -1, verbose = 0, cache_kib = 0;
  g_fullfsync = 0; g_wh = 4;
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
    if (!strcmp(a, "-db") && v) g_db = argv[++i];
    else if (!strcmp(a, "-engine") && v) g_engine = argv[++i];
    else if (!strcmp(a, "-n") && v) n = atoi(argv[++i]);
    else if (!strcmp(a, "-ckpt") && v) ckpt = atoi(argv[++i]);
    else if (!strcmp(a, "-only") && v) only = atoi(argv[++i]);
    else if (!strcmp(a, "-v")) verbose = 1;
    else if (!strcmp(a, "-fixed")) g_fixed_time = 1700000000;
    else if (!strcmp(a, "-cache") && v) cache_kib = atoi(argv[++i]);
    else { fprintf(stderr, "usage\n"); return 2; }
  }
  if (!strcmp(g_engine, "immu")) g_immu = 1; else if (!strcmp(g_engine, "immu-idx")) g_immu = 1, g_index = 1;
  rs = 0xABCDEF12345ULL;
  W x = { 0 }; x.db = open_db(); prepare_all(&x);
  sqlite3 *db = x.db;
  if (g_fixed_time && g_immu) immu_set_clock(db, fixed_clock, NULL);
  if (cache_kib) { char q[64]; snprintf(q, sizeof q, "PRAGMA cache_size = -%d", cache_kib); ex(db, q); }
  sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_TRUNCATE, NULL, NULL);
  long long runs, steps, ns; stmt_counts(db, &runs, &steps, &ns, 0);
  long cnt[T_N] = { 0 }; double cpu[T_N] = { 0 }; long long frames[T_N] = { 0 }, pw[T_N] = { 0 }, sr[T_N] = { 0 }, vs[T_N] = { 0 }, chg[T_N] = { 0 };
  long long ents[T_N] = { 0 }, miss[T_N] = { 0 }, hit[T_N] = { 0 }; double ucpu = 0;
  double ck_cpu = 0; long ck_n = 0; long long ck_frames = 0;
  int64_t last_tx = g_immu ? one_int(db, "SELECT coalesce(max(tx_id),0) FROM _immu_tx") : 0;
  sqlite3_stmt *lt = g_immu ? prep(db, "SELECT tx_id, n_entries FROM _immu_tx ORDER BY tx_id DESC LIMIT 1") : NULL;
  double t_all0 = cpu_s(), wall0 = now_s(), u0 = usr_s();
  for (int k = 0; k < n; k++) {
    int r = urand(1, 100), t = r <= 45 ? T_NEWORD : r <= 88 ? T_PAYMENT : r <= 92 ? T_OSTAT : r <= 96 ? T_DELIV : T_SLEV;
    if (only >= 0) t = only;
    int w = urand(1, g_wh), readonly = t == T_OSTAT || t == T_SLEV, rolled = 0, dummy;
    long long wb0 = wal_bytes(); int cw0 = 0, hw; sqlite3_db_status(db, SQLITE_DBSTATUS_CACHE_WRITE, &cw0, &hw, 1); sqlite3_db_status(db, SQLITE_DBSTATUS_CACHE_MISS, &cw0, &hw, 1); sqlite3_db_status(db, SQLITE_DBSTATUS_CACHE_HIT, &cw0, &hw, 1);
    int64_t ch0 = sqlite3_total_changes64(db);
    double c0 = cpu_s();
    sqlite3_exec(db, readonly ? "BEGIN" : "BEGIN IMMEDIATE", NULL, NULL, NULL);
    int rc = t == T_NEWORD ? tx_neworder(&x, w, &rolled) : t == T_PAYMENT ? tx_payment(&x, w) : t == T_OSTAT ? tx_orderstatus(&x, w) : t == T_DELIV ? tx_delivery(&x, w) : tx_stocklevel(&x, w);
    reset_all(&x);
    int64_t ch1 = sqlite3_total_changes64(db);
    if (rc == SQLITE_OK && !rolled) rc = sqlite3_exec(db, "COMMIT", NULL, NULL, NULL); else sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    double c1 = cpu_s();
    if (rc != SQLITE_OK) { fprintf(stderr, "tx failed %d %s\n", rc, sqlite3_errmsg(db)); return 2; }
    int cw = 0, cm = 0, ch = 0; sqlite3_db_status(db, SQLITE_DBSTATUS_CACHE_WRITE, &cw, &hw, 1); sqlite3_db_status(db, SQLITE_DBSTATUS_CACHE_MISS, &cm, &hw, 1); sqlite3_db_status(db, SQLITE_DBSTATUS_CACHE_HIT, &ch, &hw, 1); miss[t] += cm; hit[t] += ch;
    long long wb1 = wal_bytes();
    stmt_counts(db, &runs, &steps, &ns, 0);
    (void)dummy;
    cnt[t]++; cpu[t] += c1 - c0; frames[t] += (wb1 - wb0) / (4096 + 24); pw[t] += cw; sr[t] += runs; vs[t] += steps; chg[t] += ch1 - ch0;
    if (lt && !rolled) { if (sqlite3_step(lt) == SQLITE_ROW && sqlite3_column_int64(lt, 0) != last_tx) { last_tx = sqlite3_column_int64(lt, 0); ents[t] += sqlite3_column_int64(lt, 1); } sqlite3_reset(lt); }
    if (ckpt && (k + 1) % ckpt == 0) {
      double a = cpu_s(); int logf = 0, ckd = 0;
      sqlite3_wal_checkpoint_v2(db, "main", SQLITE_CHECKPOINT_TRUNCATE, &logf, &ckd);
      ck_cpu += cpu_s() - a; ck_n++; ck_frames += ckd; fprintf(stderr, "progress %d %.3f %.3f\n", k + 1, now_s(), cpu_s());
    }
  }
  double t_all = cpu_s() - t_all0, wall = now_s() - wall0; ucpu = usr_s() - u0;
  long tot = 0; double tcpu = 0; long long tf = 0, tr = 0, tch = 0, te = 0;
  printf("engine=%s n=%d user=%.2fs cpu_total=%.2fs wall=%.2fs ckpt: %ld runs cpu=%.2fs frames=%lld\n", g_engine, n, ucpu, t_all, wall, ck_n, ck_cpu, ck_frames);
  printf("%-13s %6s %9s %9s %9s %9s %10s %9s %9s %8s %8s\n", "type", "count", "cpu_us", "walfr", "pgwrite", "stmtruns", "vmsteps", "userchg", "entries", "miss", "hit");
  for (int t = 0; t < T_N; t++) {
    if (!cnt[t]) continue;
    printf("%-13s %6ld %9.1f %9.2f %9.2f %9.1f %10.0f %9.2f %9.2f %8.1f %8.1f\n", TNAME[t], cnt[t], cpu[t] / cnt[t] * 1e6, (double)frames[t] / cnt[t], (double)pw[t] / cnt[t], (double)sr[t] / cnt[t], (double)vs[t] / cnt[t], (double)chg[t] / cnt[t], (double)ents[t] / cnt[t], (double)miss[t] / cnt[t], (double)hit[t] / cnt[t]);
    tot += cnt[t]; tcpu += cpu[t]; tf += frames[t]; tr += sr[t]; tch += chg[t]; te += ents[t];
  }
  printf("%-13s %6ld %9.1f %9.2f %9s %9.1f %10s %9.2f %9.2f\n", "ALL", tot, tcpu / tot * 1e6, (double)tf / tot, "", (double)tr / tot, "", (double)tch / tot, (double)te / tot);
  if (verbose) { /* per-statement breakdown over one more batch of 1000 */
    stmt_counts(db, &runs, &steps, &ns, 0);
    for (int k = 0; k < 1000; k++) {
      int r = urand(1, 100), t = r <= 45 ? T_NEWORD : r <= 88 ? T_PAYMENT : r <= 92 ? T_OSTAT : r <= 96 ? T_DELIV : T_SLEV; int w = urand(1, g_wh), rolled = 0;
      if (only >= 0) t = only;
      sqlite3_exec(db, (t == T_OSTAT || t == T_SLEV) ? "BEGIN" : "BEGIN IMMEDIATE", NULL, NULL, NULL);
      int rc = t == T_NEWORD ? tx_neworder(&x, w, &rolled) : t == T_PAYMENT ? tx_payment(&x, w) : t == T_OSTAT ? tx_orderstatus(&x, w) : t == T_DELIV ? tx_delivery(&x, w) : tx_stocklevel(&x, w);
      reset_all(&x);
      if (rc == SQLITE_OK && !rolled) sqlite3_exec(db, "COMMIT", NULL, NULL, NULL); else sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
    }
    fprintf(stderr, "per-statement over 1000 tx:\n");
    stmt_counts(db, &runs, &steps, &ns, 1);
  }
  if (g_immu) { sqlite3_stmt *h = prep(db, "SELECT tx_id, hex(alh) FROM _immu_tx WHERE tx_id = (SELECT max(tx_id) - 1 FROM _immu_tx)"); if (sqlite3_step(h) == SQLITE_ROW) printf("last finalized tx %lld alh %s\n", sqlite3_column_int64(h, 0), sqlite3_column_text(h, 1)); sqlite3_finalize(h); }
  sqlite3_close(db);
  return 0;
}
