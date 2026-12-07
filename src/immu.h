/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * immu-sqlite: tamper-evident, immudb wire compatible SQLite tables.
 * Design: docs/plan.md. SQL API: docs/plan.md "SQL API" and README.md.
 *
 * Requires SQLite 3.37.0 or later (STRICT tables), with the JSON functions
 * (built in from 3.38; SQLITE_ENABLE_JSON1 on 3.37). Registration checks the
 * running library and refuses an older one with a message.
 */
#ifndef IMMU_H
#define IMMU_H

/* Release version (semver; 0.x until the licence question is settled). The
   ledger format has its own version (format_version in _immu_meta). */
#define IMMU_VERSION "0.1.0"

#include <stddef.h>
#include <stdint.h>

#include "sqlite3.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register the extension's SQL functions on a connection, turn on
   PRAGMA recursive_triggers and set PRAGMA main.synchronous = FULL unless it
   is EXTRA (not done inside an open transaction or while another connection
   holds the file locked; ledgered writes then report it). Static linking: call immu_register(db) after every open.
   Loadable extension: SQLite calls sqlite3_immu_init. Idempotent: a second
   call on the same connection keeps the existing state (signer, clock).
   Returns SQLITE_ERROR on a SQLite older than 3.37.0 (or without JSON
   functions); sqlite3_immu_init then sets *pzErrMsg, and both write the
   reason to sqlite3_log. */
int immu_register(sqlite3 *db);
int sqlite3_immu_init(sqlite3 *db, char **pzErrMsg, const struct sqlite3_api_routines *pApi);

/* Override the clock used for transaction timestamps (unix seconds) on this
   connection; NULL restores time(). For tests and deterministic replays. */
int immu_set_clock(sqlite3 *db, int64_t (*clock)(void *ctx), void *ctx);

/* Signing (plan, "Signing is configured from C"). The callback signs the
   32-byte digest immudb signs for an ImmutableState,
   sha256(len(db)(4) || db || txId(8) || txHash), with ECDSA P-256. It writes
   the ASN.1 DER signature (at most 72 bytes) to sig and its length to
   *sig_len, and the signer's public key as a 65-byte uncompressed point to
   pub. It returns 0 on success. The extension checks every signature it gets
   before publishing it. States and proofs are unsigned while no signer is set
   on the connection. NULL removes the signer. Returns SQLITE_MISUSE before
   immu_register. Hosts without C can sign from SQL instead:
   immu_state_digest(immu_state('unsigned')), then immu_attach_signature. */
typedef int (*immu_signer_fn)(void *ctx, const uint8_t digest[32], uint8_t *sig, size_t *sig_len,
                              uint8_t pub[65]);
int immu_set_signer(sqlite3 *db, immu_signer_fn sign, void *ctx);

/* Defaults, from immudb's defaults at the pinned commit. */
#define IMMU_DEFAULT_MAX_ENTRIES 1024
#define IMMU_DEFAULT_MAX_KEY_LEN 1024
#define IMMU_DEFAULT_MAX_VALUE_LEN 4096

/* immu_record() operation codes, as used by the generated triggers. */
#define IMMU_OP_INSERT 1
#define IMMU_OP_UPDATE 2
#define IMMU_OP_DELETE 3

#ifdef __cplusplus
}
#endif

#endif /* IMMU_H */
