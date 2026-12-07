/* SPDX-License-Identifier: AGPL-3.0-only
 *
 * Plan-change 52, write tail on Linux: does a sync of one file delay the sync
 * of another file on the same file system? No SQLite here, two files only.
 *
 *   log file   one thread overwrites 32 KiB in a preallocated file and syncs it,
 *              in a loop (the WAL of a writer in synchronous=FULL)
 *   data file  another thread, once a second, writes PAGES random 4 KiB pages
 *              and syncs the file (the checkpointer's sync of the database)
 *
 * twofile DIR [-seconds N] [-pages N] [-wsync fsync|fdatasync] [-dsync fsync|fdatasync|range|none]
 *             [-grow N] [-wgrow 0|1] [-chunk N] [-wkib N]
 *   -grow N    the data thread also appends N new pages per round (the file grows)
 *   -wgrow 1   the log file is not preallocated: every write extends it
 *   -dsync range   sync_file_range(WRITE|WAIT) over the file, then fdatasync
 *   -wkib N    size of one log write (default 32 KiB)
 *   -chunk N   sync the data file after every N pages instead of once per round
 * Prints the latency of the log sync, split by whether a data sync was running.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int g_secs = 30, g_pages = 16384, g_grow = 0, g_wgrow = 0, g_chunk = 0, g_wkib = 32;
static const char *g_wsync = "fsync", *g_dsync = "fsync";
static char g_dir[4000];
static _Atomic int g_stop, g_insync;
#define MAXS 2000000
static double *g_lat; static char *g_in; static int g_n;
static double g_ds[100000]; static int g_nd;

static void do_sync(int fd, const char *how) {
  int rc = 0;
  if (!strcmp(how, "fsync")) rc = fsync(fd);
  else if (!strcmp(how, "fdatasync")) rc = fdatasync(fd);
  else if (!strcmp(how, "range")) { rc = sync_file_range(fd, 0, 0, SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER); if (!rc) rc = fdatasync(fd); }
  if (rc) { perror("sync"); exit(2); }
}
static void *data_thread(void *arg) {
  (void)arg; char p[4100], pg[4096]; snprintf(p, sizeof p, "%s/data", g_dir);
  int fd = open(p, O_RDWR); if (fd < 0) { perror("data"); exit(2); }
  off_t size = lseek(fd, 0, SEEK_END); long npg = size / 4096; unsigned s = 12345;
  memset(pg, 7, sizeof pg);
  while (!atomic_load(&g_stop)) {
    double t0 = now(); int since = 0;
    for (int i = 0; i < g_pages + g_grow; i++) {
      long at = i < g_pages ? (long)(rand_r(&s) % npg) : npg++;
      pg[0] = (char)i; if (pwrite(fd, pg, 4096, at * 4096) != 4096) { perror("pwrite data"); exit(2); }
      if (g_chunk && ++since >= g_chunk && strcmp(g_dsync, "none")) { since = 0; atomic_store(&g_insync, 1); double a = now(); do_sync(fd, g_dsync); if (g_nd < 100000) g_ds[g_nd++] = now() - a; atomic_store(&g_insync, 0); }
    }
    if (strcmp(g_dsync, "none")) { atomic_store(&g_insync, 1); double a = now(); do_sync(fd, g_dsync); if (g_nd < 100000) g_ds[g_nd++] = now() - a; atomic_store(&g_insync, 0); }
    double left = 1.0 - (now() - t0); if (left > 0) usleep((useconds_t)(left * 1e6));
  }
  close(fd); return NULL;
}
static int cmp(const void *a, const void *b) { double x = *(const double *)a, y = *(const double *)b; return x < y ? -1 : x > y; }
static void dist(const char *name, double *v, int n) {
  if (!n) { printf("  %-34s none\n", name); return; }
  qsort(v, n, sizeof *v, cmp); int o50 = 0, o100 = 0; for (int i = 0; i < n; i++) { o50 += v[i] >= 0.05; o100 += v[i] >= 0.1; }
  printf("  %-34s n %6d  median %7.2f  p90 %7.2f  p99 %7.2f  max %7.2f ms  >=50 ms %d  >=100 ms %d\n", name, n,
         1e3 * v[n / 2], 1e3 * v[(int)(0.9 * (n - 1))], 1e3 * v[(int)(0.99 * (n - 1))], 1e3 * v[n - 1], o50, o100);
}
int main(int argc, char **argv) {
  if (argc < 2) { fprintf(stderr, "usage: twofile DIR [options]\n"); return 2; }
  snprintf(g_dir, sizeof g_dir, "%s", argv[1]);
  for (int i = 2; i + 1 < argc; i += 2) {
    const char *a = argv[i], *v = argv[i + 1];
    if (!strcmp(a, "-seconds")) g_secs = atoi(v); else if (!strcmp(a, "-pages")) g_pages = atoi(v);
    else if (!strcmp(a, "-wsync")) g_wsync = v; else if (!strcmp(a, "-dsync")) g_dsync = v;
    else if (!strcmp(a, "-grow")) g_grow = atoi(v); else if (!strcmp(a, "-wgrow")) g_wgrow = atoi(v);
    else if (!strcmp(a, "-chunk")) g_chunk = atoi(v); else if (!strcmp(a, "-wkib")) g_wkib = atoi(v);
    else { fprintf(stderr, "unknown option %s\n", a); return 2; }
  }
  char p[4100], buf[32768]; memset(buf, 3, sizeof buf);
  /* data file: 1 GiB, written and synced once */
  snprintf(p, sizeof p, "%s/data", g_dir); int fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644); if (fd < 0) { perror(p); return 2; }
  for (long i = 0; i < 32768; i++) if (write(fd, buf, sizeof buf) != (ssize_t)sizeof buf) { perror("write"); return 2; }
  fsync(fd); close(fd);
  /* log file: 256 MiB, written and synced once, unless -wgrow */
  long logsz = 256L << 20;
  snprintf(p, sizeof p, "%s/log", g_dir); int lf = open(p, O_RDWR | O_CREAT | O_TRUNC, 0644); if (lf < 0) { perror(p); return 2; }
  if (!g_wgrow) { for (long i = 0; i < logsz / (long)sizeof buf; i++) if (write(lf, buf, sizeof buf) != (ssize_t)sizeof buf) { perror("write"); return 2; } }
  fsync(lf); sync();
  g_lat = malloc(MAXS * sizeof *g_lat); g_in = malloc(MAXS);
  pthread_t th; pthread_create(&th, NULL, data_thread, NULL);
  double end = now() + g_secs; long off = 0; size_t wn = (size_t)g_wkib * 1024; char *wb = malloc(wn); memset(wb, 5, wn);
  while (now() < end && g_n < MAXS) {
    if (!g_wgrow && off + (long)wn > logsz) off = 0;
    if (pwrite(lf, wb, wn, off) != (ssize_t)wn) { perror("pwrite log"); return 2; }
    off += wn;
    int in0 = atomic_load(&g_insync); double a = now(); do_sync(lf, g_wsync); double d = now() - a;
    g_lat[g_n] = d; g_in[g_n++] = (char)(in0 || atomic_load(&g_insync));
  }
  atomic_store(&g_stop, 1); pthread_join(th, NULL);
  double *x = malloc(g_n * sizeof *x), *y = malloc(g_n * sizeof *y); int nx = 0, ny = 0;
  for (int i = 0; i < g_n; i++) { if (g_in[i]) x[nx++] = g_lat[i]; else y[ny++] = g_lat[i]; }
  printf("log %d KiB %s%s, data %s, %d pages per round%s", g_wkib, g_wsync, g_wgrow ? " (file grows)" : "", g_dsync, g_pages, "");
  if (g_grow) printf(" + %d new", g_grow);
  if (g_chunk) printf(", sync every %d pages", g_chunk);
  printf(", %d s: %.0f log syncs per second\n", g_secs, g_n / (double)g_secs);
  dist("data sync", g_ds, g_nd);
  dist("log sync during a data sync", x, nx);
  dist("log sync otherwise", y, ny);
  snprintf(p, sizeof p, "%s/data", g_dir); unlink(p); snprintf(p, sizeof p, "%s/log", g_dir); unlink(p);
  return 0;
}
