/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * Power-loss model for tests (docs/decisions/group-commit.md, "The crash
 * test").
 *
 * "crashvfs" wraps the default VFS and records every write, truncate and
 * sync of database and WAL files, in order. From the record, the replay
 * builds the files a disk could hold if power was lost after the first k
 * operations:
 *
 *   - everything written before the file's last sync is there, unchanged;
 *   - of the writes after that sync, any subset is there, in pieces of
 *     CRASH_SECTOR bytes, chosen from a seed; bytes outside a write are
 *     never changed (power-safe overwrite);
 *   - a truncate after the last sync has happened or not;
 *   - the -shm file is lost (it is never written to the image).
 *
 * Not modelled: a disk that reports a sync and loses it, a failing sync, a
 * torn write inside a sector, lost directory entries.
 *
 * Single-threaded use only: there is one global record.
 */
#ifndef CRASH_VFS_H
#define CRASH_VFS_H

#include <stddef.h>

#include "sqlite3.h"

#define CRASH_SECTOR 512

/* Register "crashvfs" (not as the default VFS). */
int crashvfs_register(void);
/* Start or stop recording; crashvfs_reset drops the record. */
void crashvfs_record(int on);
void crashvfs_reset(void);
/* Operations recorded so far: the position of "now" in the record. */
size_t crashvfs_nops(void);
/* Counts by kind, for reports. */
void crashvfs_counts(size_t *writes, size_t *truncates, size_t *syncs);

typedef struct crash_replay crash_replay;
typedef struct {
  size_t pieces;  /* pieces of unsynced writes at this point */
  size_t applied; /* of them, written to the image */
} crash_image_info;

crash_replay *crash_replay_new(void);
void crash_replay_free(crash_replay *r);
/* Move to "power lost after the first k operations"; k never goes back. */
int crash_replay_advance(crash_replay *r, size_t k);
/* Write the image for this point into dir (which exists), one file per
   recorded file under its base name. Seed 0: synced bytes only. Seed 1:
   every write (as after a killed process). Seed 2 mod 4: the unsynced
   writes up to a random cut. Other seeds: a random subset. Returns 0 or -1. */
int crash_replay_image(crash_replay *r, unsigned seed, const char *dir, crash_image_info *info);

#endif /* CRASH_VFS_H */
