/* SPDX-License-Identifier: AGPL-3.0-only */
/* perf-research scratch driver: single-process TPC-C mix with per-type
   counters (CPU time, bytes written per file kind through a VFS shim, index
   counters). Includes the benchmark driver to reuse its transactions. */
#include <time.h>
#ifdef PR_FIXED_TIME
#define time(x) ((time_t)1700000000)
#endif
#define main tpcc_main
#include "tpcc.c"
#undef main
#include <sys/resource.h>

extern long long immu_idx_stat[8];
#ifdef IMMU_PR_FLUSH
/* prototype: apply the deferred tree before COMMIT (declared in tpcc.c) */
#endif

/* ---- VFS shim counting bytes written by file kind */
enum { K_MAIN, K_WAL, K_SUBJ, K_TEMP, K_OTHER, K_N };
static const char *KN[K_N] = { "main", "wal", "subj", "temp", "other" };
static long long g_wbytes[K_N], g_wcalls[K_N], g_rbytes[K_N], g_syncs;
static sqlite3_vfs *g_base, g_shim;
typedef struct { sqlite3_file base; int kind; sqlite3_file *real; } SF;
#define REAL(f) (((SF *)(f))->real)
static int sClose(sqlite3_file *f) { int rc = REAL(f)->pMethods ? REAL(f)->pMethods->xClose(REAL(f)) : 0; sqlite3_free(REAL(f)); return rc; }
static int sRead(sqlite3_file *f, void *p, int n, sqlite3_int64 o) { g_rbytes[((SF *)f)->kind] += n; return REAL(f)->pMethods->xRead(REAL(f), p, n, o); }
static FILE *g_pglog; static int g_txno;
static int sWrite(sqlite3_file *f, const void *p, int n, sqlite3_int64 o) {
  if (g_pglog && ((SF *)f)->kind == K_WAL && n == 24) { const unsigned char *b = p; fprintf(g_pglog, "%d %u\n", g_txno, (unsigned)b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3]); } g_wbytes[((SF *)f)->kind] += n; g_wcalls[((SF *)f)->kind]++; return REAL(f)->pMethods->xWrite(REAL(f), p, n, o); }
static int sTrunc(sqlite3_file *f, sqlite3_int64 s) { return REAL(f)->pMethods->xTruncate(REAL(f), s); }
static int sSync(sqlite3_file *f, int fl) { g_syncs++; return REAL(f)->pMethods->xSync(REAL(f), fl); }
static int sSize(sqlite3_file *f, sqlite3_int64 *s) { return REAL(f)->pMethods->xFileSize(REAL(f), s); }
static int sLock(sqlite3_file *f, int l) { return REAL(f)->pMethods->xLock(REAL(f), l); }
static int sUnlock(sqlite3_file *f, int l) { return REAL(f)->pMethods->xUnlock(REAL(f), l); }
static int sCRL(sqlite3_file *f, int *o) { return REAL(f)->pMethods->xCheckReservedLock(REAL(f), o); }
static int sFC(sqlite3_file *f, int op, void *a) { return REAL(f)->pMethods->xFileControl(REAL(f), op, a); }
static int sSS(sqlite3_file *f) { return REAL(f)->pMethods->xSectorSize(REAL(f)); }
static int sDC(sqlite3_file *f) { return REAL(f)->pMethods->xDeviceCharacteristics(REAL(f)); }
static int sShmMap(sqlite3_file *f, int a, int b, int c, void volatile **p) { return REAL(f)->pMethods->xShmMap(REAL(f), a, b, c, p); }
static int sShmLock(sqlite3_file *f, int a, int b, int c) { return REAL(f)->pMethods->xShmLock(REAL(f), a, b, c); }
static void sShmBarrier(sqlite3_file *f) { REAL(f)->pMethods->xShmBarrier(REAL(f)); }
static int sShmUnmap(sqlite3_file *f, int d) { return REAL(f)->pMethods->xShmUnmap(REAL(f), d); }
static int sFetch(sqlite3_file *f, sqlite3_int64 o, int n, void **p) { *p = 0; (void)f; (void)o; (void)n; return SQLITE_OK; }
static int sUnfetch(sqlite3_file *f, sqlite3_int64 o, void *p) { (void)f; (void)o; (void)p; return SQLITE_OK; }
static const sqlite3_io_methods SM = { 3, sClose, sRead, sWrite, sTrunc, sSync, sSize, sLock, sUnlock, sCRL, sFC, sSS, sDC, sShmMap, sShmLock, sShmBarrier, sShmUnmap, sFetch, sUnfetch };
static int sOpen(sqlite3_vfs *v, const char *name, sqlite3_file *f, int flags, int *out) {
  SF *s = (SF *)f; (void)v;
  s->real = sqlite3_malloc(g_base->szOsFile); memset(s->real, 0, g_base->szOsFile);
  s->kind = flags & SQLITE_OPEN_MAIN_DB ? K_MAIN : flags & SQLITE_OPEN_WAL ? K_WAL : flags & SQLITE_OPEN_SUBJOURNAL ? K_SUBJ : flags & (SQLITE_OPEN_TEMP_DB | SQLITE_OPEN_TEMP_JOURNAL | SQLITE_OPEN_TRANSIENT_DB) ? K_TEMP : K_OTHER;
  int rc = g_base->xOpen(g_base, name, s->real, flags, out);
  s->base.pMethods = rc == SQLITE_OK ? &SM : 0;
  if (rc != SQLITE_OK) { sqlite3_free(s->real); s->real = 0; }
  return rc;
}
static int sDelete(sqlite3_vfs *v, const char *n, int d) { (void)v; return g_base->xDelete(g_base, n, d); }
static int sAccess(sqlite3_vfs *v, const char *n, int f, int *o) { (void)v; return g_base->xAccess(g_base, n, f, o); }
static int sFull(sqlite3_vfs *v, const char *n, int k, char *o) { (void)v; return g_base->xFullPathname(g_base, n, k, o); }
static int sRand(sqlite3_vfs *v, int n, char *o) { (void)v; return g_base->xRandomness(g_base, n, o); }
static int sSleep(sqlite3_vfs *v, int n) { (void)v; return g_base->xSleep(g_base, n); }
static int sTime(sqlite3_vfs *v, double *o) { (void)v; return g_base->xCurrentTime(g_base, o); }
static int sTime64(sqlite3_vfs *v, sqlite3_int64 *o) { (void)v; return g_base->xCurrentTimeInt64(g_base, o); }
static int sErr(sqlite3_vfs *v, int n, char *o) { (void)v; return g_base->xGetLastError(g_base, n, o); }
static void shim_install(void) {
  g_base = sqlite3_vfs_find(0);
  memset(&g_shim, 0, sizeof g_shim);
  g_shim.iVersion = 2; g_shim.szOsFile = sizeof(SF); g_shim.mxPathname = g_base->mxPathname; g_shim.zName = "prshim";
  g_shim.xOpen = sOpen; g_shim.xDelete = sDelete; g_shim.xAccess = sAccess; g_shim.xFullPathname = sFull;
  g_shim.xRandomness = sRand; g_shim.xSleep = sSleep; g_shim.xCurrentTime = sTime; g_shim.xGetLastError = sErr; g_shim.xCurrentTimeInt64 = sTime64;
  sqlite3_vfs_register(&g_shim, 1);
}

static double cpu_s(void) { struct rusage u; getrusage(RUSAGE_SELF, &u); return u.ru_utime.tv_sec + u.ru_utime.tv_usec / 1e6 + u.ru_stime.tv_sec + u.ru_stime.tv_usec / 1e6; }

typedef struct { long n; double wall, cpu; long long w[K_N], st[8], spill; } Acc;
static void snap(long long *w, long long *st) { memcpy(w, g_wbytes, sizeof g_wbytes); memcpy(st, immu_idx_stat, sizeof immu_idx_stat); }

int main(int argc, char **argv) {
  int ntx = 2000, only = -1, cache = 0, flushmode = 0; const char *ts = NULL;
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
    if (!strcmp(a, "-db") && v) g_db = argv[++i];
    else if (!strcmp(a, "-engine") && v) g_engine = argv[++i];
    else if (!strcmp(a, "-warehouses") && v) g_wh = atoi(argv[++i]);
    else if (!strcmp(a, "-n") && v) ntx = atoi(argv[++i]);
    else if (!strcmp(a, "-only") && v) only = atoi(argv[++i]);
    else if (!strcmp(a, "-ts") && v) ts = argv[++i];
    else if (!strcmp(a, "-cache") && v) cache = atoi(argv[++i]);
    else if (!strcmp(a, "-flush")) flushmode = 1;
    else if (!strcmp(a, "-enable")) ntx = -1;
    else if (!strcmp(a, "-audit")) ntx = -2;
    else if (!strcmp(a, "-spill0")) sqlite3_config(SQLITE_CONFIG_STMTJRNL_SPILL, 0);
    else if (!strcmp(a, "-load")) { g_fullfsync = 0; }
    else { fprintf(stderr, "bad arg %s\n", a); return 2; }
  }
  g_fullfsync = 0;
  if (!strcmp(g_engine, "immu")) g_immu = 1; else if (!strcmp(g_engine, "immu-idx")) g_immu = 1, g_index = 1;
  shim_install();
#ifdef IMMU_PR_FLUSH
  immu_pr_defer = flushmode;
#endif
  if (ntx == -2) {
    sqlite3 *db = open_db(); sqlite3_stmt *s; double t0 = now_s();
    sqlite3_stmt *r = prep(db, "SELECT hex(hash) FROM _immu_index WHERE path = x'0001'");
    if (sqlite3_step(r) == SQLITE_ROW) printf("root %s\n", sqlite3_column_text(r, 0)); sqlite3_finalize(r);
    r = prep(db, "SELECT max(tx_id), hex(index_root) FROM _immu_tx WHERE index_root IS NOT NULL");
    if (sqlite3_step(r) == SQLITE_ROW) printf("last finalized tx %lld root %s\n", sqlite3_column_int64(r, 0), sqlite3_column_text(r, 1)); sqlite3_finalize(r);
    if (getenv("PR_NOAUDIT")) return 0;
    s = prep(db, "SELECT \"check\", table_name, tx_id, detail FROM immu_audit"); int n = 0;
    while (sqlite3_step(s) == SQLITE_ROW) { if (n++ < 5) printf("audit: %s %s %lld %s\n", sqlite3_column_text(s, 0), sqlite3_column_text(s, 1), sqlite3_column_int64(s, 2), sqlite3_column_text(s, 3)); }
    printf("audit rows %d (%.1f s): %s\n", n, now_s() - t0, sqlite3_errmsg(db)); sqlite3_finalize(s); sqlite3_close(db); return 0;
  }
  if (ntx == -1) { /* build the index on an existing ledger */
    sqlite3 *db = open_db(); double t0 = now_s(), c0 = cpu_s();
    ex(db, "SELECT immu_index_enable()"); ex(db, "PRAGMA wal_checkpoint(TRUNCATE)");
    printf("enable %.1f s wall %.1f s cpu\n", now_s() - t0, cpu_s() - c0); sqlite3_close(db); return 0;
  }
  if (ntx == 0) { /* load only, with counters */
    rs = 0xC0FFEEULL ^ (uint64_t)g_wh;
    double c0 = cpu_s(); double t = load(); double c1 = cpu_s();
    printf("load %.1f s wall, %.1f s cpu; bytes main %.0f MiB wal %.0f MiB subj %.0f MiB temp %.0f MiB; idx flushes %lld keys %lld chunkreads %lld ins %lld upd %lld hashes %lld stmts %lld\n",
      t, c1 - c0, g_wbytes[K_MAIN] / 1048576.0, g_wbytes[K_WAL] / 1048576.0, g_wbytes[K_SUBJ] / 1048576.0, g_wbytes[K_TEMP] / 1048576.0,
      immu_idx_stat[0], immu_idx_stat[1], immu_idx_stat[2], immu_idx_stat[3], immu_idx_stat[4], immu_idx_stat[5], immu_idx_stat[6]);
    return 0;
  }
  rs = 0x9E3779B97F4A7C15ULL;
  if (getenv("PR_PGLOG")) g_pglog = fopen(getenv("PR_PGLOG"), "w");
  W x = { 0 }; x.db = open_db(); prepare_all(&x);
  if (ts) { char q[64]; snprintf(q, sizeof q, "PRAGMA temp_store = %s", ts); ex(x.db, q); }
  if (cache) { char q[64]; snprintf(q, sizeof q, "PRAGMA cache_size = -%d", cache); ex(x.db, q); }
  Acc acc[T_N]; memset(acc, 0, sizeof acc);
  double ck_wall = 0, ck_cpu = 0, last_ck = now_s(); long long ck_w[K_N] = { 0 };
  int w = 1; long long w0[K_N], s0[8], w1[K_N], s1[8];
  double T0 = now_s(), C0 = cpu_s();
  for (int k = 0; k < ntx; k++) {
    int r = urand(1, 100), t = only >= 0 ? only : r <= 45 ? T_NEWORD : r <= 88 ? T_PAYMENT : r <= 92 ? T_OSTAT : r <= 96 ? T_DELIV : T_SLEV;
    int readonly = t == T_OSTAT || t == T_SLEV, rolled = 0, rc;
    int sp0 = 0, sp1 = 0, hw;
    sqlite3_db_status(x.db, SQLITE_DBSTATUS_CACHE_SPILL, &sp0, &hw, 0);
    snap(w0, s0); double t0 = now_s(), c0 = cpu_s();
    g_txno = k * 10 + t;
    ex(x.db, readonly ? "BEGIN" : "BEGIN IMMEDIATE");
    rc = t == T_NEWORD ? tx_neworder(&x, w, &rolled) : t == T_PAYMENT ? tx_payment(&x, w) : t == T_OSTAT ? tx_orderstatus(&x, w) : t == T_DELIV ? tx_delivery(&x, w) : tx_stocklevel(&x, w);
    reset_all(&x);
    if (rc != SQLITE_OK) { fprintf(stderr, "tx failed %d\n", rc); return 1; }
#ifdef IMMU_PR_FLUSH
    if (flushmode && !rolled && immu_pr_flush(x.db) != SQLITE_OK) { fprintf(stderr, "flush: %s\n", sqlite3_errmsg(x.db)); return 1; }
#endif
#ifdef IMMU_PR_FLUSH
    if (flushmode && rolled) immu_pr_drop();
#endif
    ex(x.db, rolled ? "ROLLBACK" : "COMMIT");
    double t1 = now_s(), c1 = cpu_s(); snap(w1, s1);
    sqlite3_db_status(x.db, SQLITE_DBSTATUS_CACHE_SPILL, &sp1, &hw, 0);
    Acc *a = &acc[t]; a->n++; a->wall += t1 - t0; a->cpu += c1 - c0; a->spill += sp1 - sp0;
    for (int i = 0; i < K_N; i++) a->w[i] += w1[i] - w0[i];
    for (int i = 0; i < 8; i++) a->st[i] += s1[i] - s0[i];
    if (t1 - last_ck >= 1.0) { /* the benchmark's checkpointer: PASSIVE once a second */
      long long b0 = g_wbytes[K_MAIN]; double a0 = now_s(), a1 = cpu_s();
      sqlite3_wal_checkpoint_v2(x.db, NULL, SQLITE_CHECKPOINT_PASSIVE, NULL, NULL);
      ck_wall += now_s() - a0; ck_cpu += cpu_s() - a1; ck_w[K_MAIN] += g_wbytes[K_MAIN] - b0; last_ck = now_s();
    }
  }
  double TT = now_s() - T0, CC = cpu_s() - C0;
  printf("engine %s ts %s cache %d flush %d: %d tx in %.2f s wall %.2f s cpu; checkpoints %.2f s wall %.2f s cpu, %.1f MiB to main; syncs %lld\n",
    g_engine, ts ? ts : "memory", cache, flushmode, ntx, TT, CC, ck_wall, ck_cpu, ck_w[K_MAIN] / 1048576.0, g_syncs);
  printf("%-12s %6s %9s %9s %9s %9s %8s %7s %7s %7s %7s %7s %7s\n", "type", "n", "wall_us", "cpu_us", "wal_KiB", "subj_KiB", "keys", "chunkrd", "n_ins", "n_upd", "hashes", "stmts", "spill");
  for (int t = 0; t < T_N; t++) { Acc *a = &acc[t]; if (!a->n) continue; double n = a->n;
    printf("%-12s %6ld %9.0f %9.0f %9.1f %9.1f %8.1f %7.1f %7.1f %7.1f %7.1f %7.1f %7.2f\n", TNAME[t], a->n, a->wall / n * 1e6, a->cpu / n * 1e6, a->w[K_WAL] / n / 1024, (a->w[K_SUBJ] + a->w[K_TEMP]) / n / 1024,
      a->st[7] / n, a->st[2] / n, a->st[3] / n, a->st[4] / n, a->st[5] / n, a->st[6] / n, a->spill / n); }
  sqlite3_close(x.db);
  return 0;
}
