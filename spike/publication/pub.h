/* SPDX-License-Identifier: AGPL-3.0-only */
/* Gate C spike: minimal write + publication functions. Throwaway. */
#ifndef PUB_H
#define PUB_H

#include "sqlite3.h"

/* Creates the two shadow tables if missing. */
int pub_init_schema(sqlite3 *db);

/* Registers immu_record(value) and immu_state() on this connection and
   installs the commit and rollback hooks. */
int pub_register(sqlite3 *db);

#endif
