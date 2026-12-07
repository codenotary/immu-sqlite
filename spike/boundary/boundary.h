/* SPDX-License-Identifier: AGPL-3.0-only */
/* Gate D spike: transaction boundary detection. Throwaway. */
#ifndef BOUNDARY_H
#define BOUNDARY_H

#include "sqlite3.h"

/* BOUNDARY_HOOKS: the plan's mechanism. A per-connection in-transaction flag
   cleared by commit/rollback hooks; immu_record() re-registers both hooks on
   every call and poisons the connection if SQLite returns a pArg that is
   not ours.
   BOUNDARY_DATA_VERSION: alternative for comparison. No hooks; the
   transaction row remembers SQLITE_FCNTL_DATA_VERSION of the main database,
   which changes only when a commit becomes final. */
enum { BOUNDARY_HOOKS = 1, BOUNDARY_DATA_VERSION = 2 };

int bd_init_schema(sqlite3 *db);
int bd_register(sqlite3 *db, int mode);

/* The plan's chaining function: the host's commit hook, run by ours. A
   non-zero return from the host turns the commit into a rollback, as with
   sqlite3_commit_hook. Returns the previously chained pArg. */
void *immu_chain_commit_hook(sqlite3 *db, int (*fn)(void *), void *arg);

#endif
