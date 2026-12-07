/* SPDX-License-Identifier: AGPL-3.0-only */
/* Power-loss model for tests; see crash_vfs.h. */
#include "crash_vfs.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the record ------------------------------------------------------------- */

enum { OP_WRITE = 1, OP_TRUNCATE, OP_SYNC, OP_DELETE };

typedef struct {
  int type, fid;
  sqlite3_int64 off; /* write: offset; truncate: new size */
  int len;
  unsigned char *data;
} crash_op;

#define MAX_FILES 8
static struct {
  char *path[MAX_FILES];
  int nfiles;
  crash_op *ops;
  size_t nops, cap;
  size_t nwrite, ntrunc, nsync;
  int recording;
} g;

static void die(const char *what) {
  fprintf(stderr, "crashvfs: %s\n", what);
  exit(2);
}

static int file_id(const char *path) {
  int i;
  for (i = 0; i < g.nfiles; i++)
    if (!strcmp(g.path[i], path)) return i;
  if (g.nfiles == MAX_FILES) die("too many files");
  g.path[g.nfiles] = malloc(strlen(path) + 1);
  if (!g.path[g.nfiles]) die("out of memory");
  strcpy(g.path[g.nfiles], path);
  return g.nfiles++;
}

static void log_op(int type, int fid, sqlite3_int64 off, const void *data, int len) {
  crash_op *o;
  if (!g.recording || fid < 0) return;
  if (g.nops == g.cap) {
    g.cap = g.cap ? g.cap * 2 : 4096;
    g.ops = realloc(g.ops, g.cap * sizeof *g.ops);
    if (!g.ops) die("out of memory");
  }
  o = &g.ops[g.nops++];
  o->type = type;
  o->fid = fid;
  o->off = off;
  o->len = len;
  o->data = 0;
  if (type == OP_WRITE) {
    o->data = malloc(len ? (size_t)len : 1);
    if (!o->data) die("out of memory");
    memcpy(o->data, data, (size_t)len);
    g.nwrite++;
  } else if (type == OP_TRUNCATE) {
    g.ntrunc++;
  } else if (type == OP_SYNC) {
    g.nsync++;
  }
}

void crashvfs_record(int on) { g.recording = on; }
size_t crashvfs_nops(void) { return g.nops; }
void crashvfs_counts(size_t *w, size_t *t, size_t *s) {
  *w = g.nwrite;
  *t = g.ntrunc;
  *s = g.nsync;
}

void crashvfs_reset(void) {
  size_t i;
  int f;
  for (i = 0; i < g.nops; i++) free(g.ops[i].data);
  free(g.ops);
  for (f = 0; f < g.nfiles; f++) free(g.path[f]);
  memset(&g, 0, sizeof g);
}

/* ---- the VFS ---------------------------------------------------------------- */

typedef struct {
  sqlite3_file base;
  int fid;
  sqlite3_file *real;
} cfile;

static sqlite3_vfs *root;

static int cClose(sqlite3_file *f) {
  cfile *c = (cfile *)f;
  return c->real->pMethods->xClose(c->real);
}
static int cRead(sqlite3_file *f, void *b, int n, sqlite3_int64 o) {
  cfile *c = (cfile *)f;
  return c->real->pMethods->xRead(c->real, b, n, o);
}
static int cWrite(sqlite3_file *f, const void *b, int n, sqlite3_int64 o) {
  cfile *c = (cfile *)f;
  int rc = c->real->pMethods->xWrite(c->real, b, n, o);
  if (rc == SQLITE_OK) log_op(OP_WRITE, c->fid, o, b, n);
  return rc;
}
static int cTruncate(sqlite3_file *f, sqlite3_int64 size) {
  cfile *c = (cfile *)f;
  int rc = c->real->pMethods->xTruncate(c->real, size);
  if (rc == SQLITE_OK) log_op(OP_TRUNCATE, c->fid, size, 0, 0);
  return rc;
}
/* The sync is recorded, not passed on: the model decides what is on disk. */
static int cSync(sqlite3_file *f, int flags) {
  cfile *c = (cfile *)f;
  (void)flags;
  log_op(OP_SYNC, c->fid, 0, 0, 0);
  return SQLITE_OK;
}
static int cFileSize(sqlite3_file *f, sqlite3_int64 *p) {
  cfile *c = (cfile *)f;
  return c->real->pMethods->xFileSize(c->real, p);
}
static int cLock(sqlite3_file *f, int l) {
  cfile *c = (cfile *)f;
  return c->real->pMethods->xLock(c->real, l);
}
static int cUnlock(sqlite3_file *f, int l) {
  cfile *c = (cfile *)f;
  return c->real->pMethods->xUnlock(c->real, l);
}
static int cCheckReservedLock(sqlite3_file *f, int *p) {
  cfile *c = (cfile *)f;
  return c->real->pMethods->xCheckReservedLock(c->real, p);
}
static int cFileControl(sqlite3_file *f, int op, void *arg) {
  cfile *c = (cfile *)f;
  return c->real->pMethods->xFileControl(c->real, op, arg);
}
static int cSectorSize(sqlite3_file *f) {
  cfile *c = (cfile *)f;
  return c->real->pMethods->xSectorSize(c->real);
}
static int cDeviceCharacteristics(sqlite3_file *f) {
  cfile *c = (cfile *)f;
  return c->real->pMethods->xDeviceCharacteristics(c->real);
}
static int cShmMap(sqlite3_file *f, int pg, int sz, int ext, void volatile **pp) {
  cfile *c = (cfile *)f;
  return c->real->pMethods->xShmMap(c->real, pg, sz, ext, pp);
}
static int cShmLock(sqlite3_file *f, int off, int n, int flags) {
  cfile *c = (cfile *)f;
  return c->real->pMethods->xShmLock(c->real, off, n, flags);
}
static void cShmBarrier(sqlite3_file *f) {
  cfile *c = (cfile *)f;
  c->real->pMethods->xShmBarrier(c->real);
}
static int cShmUnmap(sqlite3_file *f, int del) {
  cfile *c = (cfile *)f;
  return c->real->pMethods->xShmUnmap(c->real, del);
}

/* Version 2: shared memory for WAL, no memory-mapped I/O (a mapped write
   would bypass xWrite and the record). */
static const sqlite3_io_methods c_methods = {
    2,       cClose,       cRead,           cWrite,                 cTruncate, cSync,    cFileSize,   cLock,     cUnlock,
    cCheckReservedLock, cFileControl, cSectorSize, cDeviceCharacteristics, cShmMap,   cShmLock, cShmBarrier, cShmUnmap, 0,
    0};

static int cOpen(sqlite3_vfs *v, sqlite3_filename name, sqlite3_file *f, int flags, int *out) {
  cfile *c = (cfile *)f;
  int rc;
  (void)v;
  c->real = (sqlite3_file *)(c + 1);
  c->fid = -1;
  rc = root->xOpen(root, name, c->real, flags, out);
  if (rc != SQLITE_OK) {
    c->base.pMethods = 0;
    return rc;
  }
  if (c->real->pMethods->iVersion < 2) die("the default VFS has no shared-memory methods");
  if (name && (flags & (SQLITE_OPEN_MAIN_DB | SQLITE_OPEN_WAL))) c->fid = file_id(name);
  c->base.pMethods = &c_methods;
  return SQLITE_OK;
}
static int cDelete(sqlite3_vfs *v, const char *name, int dirsync) {
  int i;
  (void)v;
  for (i = 0; i < g.nfiles; i++)
    if (!strcmp(g.path[i], name)) log_op(OP_DELETE, i, 0, 0, 0);
  return root->xDelete(root, name, dirsync);
}
static int cAccess(sqlite3_vfs *v, const char *name, int flags, int *res) {
  (void)v;
  return root->xAccess(root, name, flags, res);
}
static int cFullPathname(sqlite3_vfs *v, const char *name, int n, char *out) {
  (void)v;
  return root->xFullPathname(root, name, n, out);
}
static int cRandomness(sqlite3_vfs *v, int n, char *out) {
  (void)v;
  return root->xRandomness(root, n, out);
}
static int cSleep(sqlite3_vfs *v, int us) {
  (void)v;
  return root->xSleep(root, us);
}
static int cCurrentTime(sqlite3_vfs *v, double *p) {
  (void)v;
  return root->xCurrentTime(root, p);
}
static int cGetLastError(sqlite3_vfs *v, int n, char *out) {
  (void)v;
  return root->xGetLastError(root, n, out);
}
static int cCurrentTimeInt64(sqlite3_vfs *v, sqlite3_int64 *p) {
  (void)v;
  return root->xCurrentTimeInt64(root, p);
}

static sqlite3_vfs c_vfs;

int crashvfs_register(void) {
  root = sqlite3_vfs_find(0);
  if (!root || root->iVersion < 2) return SQLITE_ERROR;
  memset(&c_vfs, 0, sizeof c_vfs);
  c_vfs.iVersion = 2;
  c_vfs.szOsFile = (int)sizeof(cfile) + root->szOsFile;
  c_vfs.mxPathname = root->mxPathname;
  c_vfs.zName = "crashvfs";
  c_vfs.xOpen = cOpen;
  c_vfs.xDelete = cDelete;
  c_vfs.xAccess = cAccess;
  c_vfs.xFullPathname = cFullPathname;
  c_vfs.xRandomness = cRandomness;
  c_vfs.xSleep = cSleep;
  c_vfs.xCurrentTime = cCurrentTime;
  c_vfs.xGetLastError = cGetLastError;
  c_vfs.xCurrentTimeInt64 = cCurrentTimeInt64;
  return sqlite3_vfs_register(&c_vfs, 0);
}

/* ---- the replay ------------------------------------------------------------- */

typedef struct {
  unsigned char *dur; /* bytes on disk for certain */
  size_t dur_n, dur_cap;
  size_t *pend; /* operations since the file's last sync */
  size_t npend, pend_cap;
  int exists;
} rfile;

struct crash_replay {
  rfile f[MAX_FILES];
  size_t pos;
  unsigned char *img;
  size_t img_cap;
};

static uint64_t rng_next(uint64_t *s) {
  uint64_t x = *s;
  x ^= x >> 12;
  x ^= x << 25;
  x ^= x >> 27;
  *s = x;
  return x * 0x2545F4914F6CDD1DULL;
}

static void grow(unsigned char **p, size_t *cap, size_t need) {
  if (need <= *cap) return;
  while (*cap < need) *cap = *cap ? *cap * 2 : 65536;
  *p = realloc(*p, *cap);
  if (!*p) die("out of memory");
}

/* Write [off, off+len) into the buffer; a gap before off is filled with
   fill (zero or noise). */
static void put(unsigned char **p, size_t *n, size_t *cap, size_t off, const unsigned char *data, size_t len,
                uint64_t *noise) {
  grow(p, cap, off + len);
  if (off > *n) {
    size_t i;
    for (i = *n; i < off; i++) (*p)[i] = noise ? (unsigned char)rng_next(noise) : 0;
  }
  memcpy(*p + off, data, len);
  if (off + len > *n) *n = off + len;
}

crash_replay *crash_replay_new(void) {
  crash_replay *r = calloc(1, sizeof *r);
  if (!r) die("out of memory");
  return r;
}

void crash_replay_free(crash_replay *r) {
  int i;
  if (!r) return;
  for (i = 0; i < MAX_FILES; i++) {
    free(r->f[i].dur);
    free(r->f[i].pend);
  }
  free(r->img);
  free(r);
}

int crash_replay_advance(crash_replay *r, size_t k) {
  if (k < r->pos || k > g.nops) return -1;
  for (; r->pos < k; r->pos++) {
    const crash_op *o = &g.ops[r->pos];
    rfile *f = &r->f[o->fid];
    size_t i;
    f->exists = 1;
    switch (o->type) {
    case OP_WRITE:
    case OP_TRUNCATE:
      if (f->npend == f->pend_cap) {
        f->pend_cap = f->pend_cap ? f->pend_cap * 2 : 64;
        f->pend = realloc(f->pend, f->pend_cap * sizeof *f->pend);
        if (!f->pend) die("out of memory");
      }
      f->pend[f->npend++] = r->pos;
      break;
    case OP_SYNC:
      for (i = 0; i < f->npend; i++) {
        const crash_op *q = &g.ops[f->pend[i]];
        if (q->type == OP_WRITE) put(&f->dur, &f->dur_n, &f->dur_cap, (size_t)q->off, q->data, (size_t)q->len, 0);
        else if ((size_t)q->off < f->dur_n) f->dur_n = (size_t)q->off;
      }
      f->npend = 0;
      break;
    case OP_DELETE:
      f->dur_n = 0;
      f->npend = 0;
      f->exists = 0;
      break;
    }
  }
  return 0;
}

static const char *base_name(const char *path) {
  const char *s = strrchr(path, '/');
  return s ? s + 1 : path;
}

int crash_replay_image(crash_replay *r, unsigned seed, const char *dir, crash_image_info *info) {
  uint64_t rs = ((uint64_t)seed + 1) * 0x9E3779B97F4A7C15ULL ^ ((uint64_t)r->pos << 20) ^ 0xD1B54A32D192ED03ULL;
  uint64_t noise_state = rs ^ 0xABCDEF1234567ULL;
  int fi, mode = seed == 0 ? 0 : seed == 1 ? 1 : seed % 4 == 2 ? 2 : 3;
  unsigned prob = 64 + (unsigned)(rng_next(&rs) % 129); /* subset mode: 64..192 of 256 */
  int use_noise = seed >= 2 && (rng_next(&rs) & 1);
  size_t total = 0, cut = 0, seen = 0;
  if (info) info->pieces = info->applied = 0;

  /* Pieces over all files, for the cut mode. */
  for (fi = 0; fi < g.nfiles; fi++) {
    size_t i;
    for (i = 0; i < r->f[fi].npend; i++) {
      const crash_op *q = &g.ops[r->f[fi].pend[i]];
      if (q->type == OP_WRITE && q->len > 0)
        total += (size_t)((q->off + q->len - 1) / CRASH_SECTOR - q->off / CRASH_SECTOR + 1);
      else total++;
    }
  }
  if (mode == 2) cut = total ? (size_t)(rng_next(&rs) % (total + 1)) : 0;
  if (info) info->pieces = total;

  /* The cut follows the order of the record over all files, so walk the
     operations in that order; each file keeps its own image. */
  for (fi = 0; fi < g.nfiles; fi++) {
    rfile *f = &r->f[fi];
    char path[2048];
    FILE *out;
    size_t n = f->dur_n, i;
    grow(&r->img, &r->img_cap, n ? n : 1);
    if (n) memcpy(r->img, f->dur, n);
    /* Position of this file's pieces among all pieces, in record order. */
    for (i = 0; i < f->npend; i++) {
      const crash_op *q = &g.ops[f->pend[i]];
      size_t before = 0;
      int fj;
      /* Pieces of other files' operations recorded before this one. */
      for (fj = 0; fj < g.nfiles; fj++) {
        size_t j;
        if (fj == fi) continue;
        for (j = 0; j < r->f[fj].npend && r->f[fj].pend[j] < f->pend[i]; j++) {
          const crash_op *o2 = &g.ops[r->f[fj].pend[j]];
          before += o2->type == OP_WRITE && o2->len > 0
                        ? (size_t)((o2->off + o2->len - 1) / CRASH_SECTOR - o2->off / CRASH_SECTOR + 1)
                        : 1;
        }
      }
      if (q->type == OP_TRUNCATE) {
        size_t idx = seen + before;
        int apply = mode == 1 || (mode == 2 && idx < cut) || (mode == 3 && (rng_next(&rs) & 255) < prob);
        seen++;
        if (apply) {
          if ((size_t)q->off < n) n = (size_t)q->off;
          if (info) info->applied++;
        }
        continue;
      }
      {
        sqlite3_int64 a = q->off, end = q->off + q->len;
        while (a < end) {
          sqlite3_int64 b = (a / CRASH_SECTOR + 1) * CRASH_SECTOR;
          size_t idx = seen + before;
          int apply;
          if (b > end) b = end;
          apply = mode == 1 || (mode == 2 && idx < cut) || (mode == 3 && (rng_next(&rs) & 255) < prob);
          seen++;
          if (apply) {
            put(&r->img, &n, &r->img_cap, (size_t)a, q->data + (a - q->off), (size_t)(b - a), use_noise ? &noise_state : 0);
            if (info) info->applied++;
          }
          a = b;
        }
      }
    }
    seen = 0; /* per file: "before" adds the other files' share */
    snprintf(path, sizeof path, "%s/%s", dir, base_name(g.path[fi]));
    remove(path);
    if (!f->exists) continue;
    out = fopen(path, "wb");
    if (!out) return -1;
    if (n && fwrite(r->img, 1, n, out) != n) {
      fclose(out);
      return -1;
    }
    if (fclose(out) != 0) return -1;
  }
  return 0;
}
