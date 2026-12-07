/* SPDX-License-Identifier: AGPL-3.0-only */
/*
 * TPC-C-style OLTP benchmark (HammerDB "TPROC-C" shape) for plain SQLite and
 * immu-sqlite. Not a TPC-C implementation and not comparable to published
 * TPC-C or HammerDB results: no terminals, no keying or think time, no
 * response-time constraints, one host.
 *
 *   build/bench_tpcc -db FILE -engine sqlite|immu|immu-idx [-warehouses W]
 *                    [-workers N] [-seconds S] [-warmup S] [-fullfsync 0|1]
 *
 * Schema: the nine TPC-C tables with composite primary keys, STRICT. With
 * immu-sqlite every table is enabled ('versioned'). Load: TPC-C's initial
 * population per warehouse (100,000 items, 100,000 stock, 30,000 customers,
 * orders and history rows, about 300,000 order lines, 9,000 new orders), in
 * transactions of at most 1,000 rows (immudb allows 1,024 entries).
 *
 * Run: N worker processes (HammerDB's virtual users), each with its own
 * connection and a home warehouse (worker % W + 1), run the TPC-C mix
 * back to back: new-order 45 %, payment 43 %, order-status 4 %, delivery 4 %,
 * stock-level 4 %. Writes use BEGIN IMMEDIATE; SQLITE_BUSY rolls back and
 * retries the same transaction (counted). 1 % of new-orders roll back on an
 * unused item, as in the spec. Every connection: WAL, synchronous = FULL,
 * busy_timeout 10000, wal_autocheckpoint = 0; one checkpointer process runs
 * PASSIVE every second and RESTART (busy_timeout 250 ms) above 64 MiB of WAL
 * in use (docs/operating-notes.md §2).
 *
 * Output: one JSON line on stdout. NOPM is new-orders per minute, TPM all
 * transactions per minute. For immu-sqlite the end checks are: the ledger
 * grew by exactly the number of committed transactions that changed rows
 * (the contract), immu_check reports nothing, integrity_check is ok.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <math.h>
#include <sys/file.h>
#include "sqlite3.h"
#include "immu.h"

#define NDIST 10
#define NCUST 3000
#define NITEM 100000
#define NORD 3000
#define NEWORD_FIRST 2101

enum { T_NEWORD, T_PAYMENT, T_OSTAT, T_DELIV, T_SLEV, T_N };
static const char *TNAME[T_N] = { "new_order", "payment", "order_status", "delivery", "stock_level" };

static const char *g_db = NULL, *g_engine = "immu";
static int g_wh = 1, g_workers = 4, g_seconds = 60, g_warmup = 10, g_fullfsync = 1;
static int g_immu = 0, g_index = 0;

static double now_s(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void die(sqlite3 *db, const char *what) { fprintf(stderr, "tpcc: %s: %s\n", what, db ? sqlite3_errmsg(db) : ""); exit(2); }

/* ---- random (xorshift64*) and TPC-C helpers */
static uint64_t rs;
static uint64_t rnd(void) { rs ^= rs >> 12; rs ^= rs << 25; rs ^= rs >> 27; return rs * 2685821657736338717ULL; }
static int urand(int lo, int hi) { return lo + (int)(rnd() % (uint64_t)(hi - lo + 1)); }
static int C_LAST = 157, C_ID = 1013, C_OL = 7911;
static int nurand(int A, int x, int y, int C) { return (((urand(0, A) | urand(x, y)) + C) % (y - x + 1)) + x; }
static void astr(char *b, int lo, int hi) { int n = urand(lo, hi); for (int i = 0; i < n; i++) b[i] = 'a' + urand(0, 25); b[n] = 0; }
static void nstr(char *b, int n) { for (int i = 0; i < n; i++) b[i] = '0' + urand(0, 9); b[n] = 0; }
static void lastname(int n, char *b) {
  static const char *s[] = { "BAR", "OUGHT", "ABLE", "PRI", "PRES", "ESE", "ANTI", "CALLY", "ATION", "EING" };
  sprintf(b, "%s%s%s", s[n / 100], s[(n / 10) % 10], s[n % 10]);
}
static void data_orig(char *b, int lo, int hi) { astr(b, lo, hi); if (urand(1, 10) == 1) { int n = (int)strlen(b), p = urand(0, n - 8); memcpy(b + p, "ORIGINAL", 8); } }

/* ---- connection */
static void ex(sqlite3 *db, const char *sql) { char *e = NULL; if (sqlite3_exec(db, sql, NULL, NULL, &e) != SQLITE_OK) { fprintf(stderr, "tpcc: %s: %s\n", sql, e); exit(2); } }
static sqlite3 *open_db(void) {
  sqlite3 *db;
  if (sqlite3_open(g_db, &db) != SQLITE_OK) die(db, "open");
  if (g_immu && immu_register(db) != SQLITE_OK) die(db, "immu_register");
  ex(db, "PRAGMA busy_timeout = 10000; PRAGMA journal_mode = WAL; PRAGMA synchronous = FULL; PRAGMA wal_autocheckpoint = 0; PRAGMA temp_store = MEMORY");
  if (g_fullfsync) ex(db, "PRAGMA fullfsync = ON; PRAGMA checkpoint_fullfsync = ON");
  return db;
}
static sqlite3_stmt *prep(sqlite3 *db, const char *sql) { sqlite3_stmt *s; if (sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, &s, NULL) != SQLITE_OK) die(db, sql); return s; }
/* The ledger head's transaction id: the first 8 bytes of immu_head(), big-endian. */
static int64_t head_tx(sqlite3 *db) {
  sqlite3_stmt *s; if (sqlite3_prepare_v2(db, "SELECT immu_head()", -1, &s, NULL) != SQLITE_OK) die(db, "immu_head");
  int64_t v = -1;
  if (sqlite3_step(s) == SQLITE_ROW && sqlite3_column_bytes(s, 0) >= 8) { const unsigned char *b = sqlite3_column_blob(s, 0); v = 0; for (int i = 0; i < 8; i++) v = (v << 8) | b[i]; }
  sqlite3_finalize(s); return v;
}
static int64_t one_int(sqlite3 *db, const char *sql) { sqlite3_stmt *s = prep(db, sql); int64_t v = sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : -1; sqlite3_finalize(s); return v; }

/* ---- schema and load */
static const char *SCHEMA =
  "CREATE TABLE warehouse (w_id INTEGER PRIMARY KEY, w_name TEXT, w_street_1 TEXT, w_street_2 TEXT, w_city TEXT, w_state TEXT, w_zip TEXT, w_tax REAL, w_ytd REAL) STRICT;"
  "CREATE TABLE district (d_w_id INTEGER, d_id INTEGER, d_name TEXT, d_street_1 TEXT, d_street_2 TEXT, d_city TEXT, d_state TEXT, d_zip TEXT, d_tax REAL, d_ytd REAL, d_next_o_id INTEGER, PRIMARY KEY (d_w_id, d_id)) STRICT;"
  "CREATE TABLE customer (c_w_id INTEGER, c_d_id INTEGER, c_id INTEGER, c_first TEXT, c_middle TEXT, c_last TEXT, c_street_1 TEXT, c_street_2 TEXT, c_city TEXT, c_state TEXT, c_zip TEXT, c_phone TEXT, c_since INTEGER, c_credit TEXT, c_credit_lim REAL, c_discount REAL, c_balance REAL, c_ytd_payment REAL, c_payment_cnt INTEGER, c_delivery_cnt INTEGER, c_data TEXT, PRIMARY KEY (c_w_id, c_d_id, c_id)) STRICT;"
  "CREATE INDEX customer_name ON customer (c_w_id, c_d_id, c_last, c_first);"
  "CREATE TABLE history (h_id INTEGER PRIMARY KEY, h_c_id INTEGER, h_c_d_id INTEGER, h_c_w_id INTEGER, h_d_id INTEGER, h_w_id INTEGER, h_date INTEGER, h_amount REAL, h_data TEXT) STRICT;"
  "CREATE TABLE new_order (no_w_id INTEGER, no_d_id INTEGER, no_o_id INTEGER, PRIMARY KEY (no_w_id, no_d_id, no_o_id)) STRICT;"
  "CREATE TABLE orders (o_w_id INTEGER, o_d_id INTEGER, o_id INTEGER, o_c_id INTEGER, o_entry_d INTEGER, o_carrier_id INTEGER, o_ol_cnt INTEGER, o_all_local INTEGER, PRIMARY KEY (o_w_id, o_d_id, o_id)) STRICT;"
  "CREATE INDEX orders_cust ON orders (o_w_id, o_d_id, o_c_id, o_id);"
  "CREATE TABLE order_line (ol_w_id INTEGER, ol_d_id INTEGER, ol_o_id INTEGER, ol_number INTEGER, ol_i_id INTEGER, ol_supply_w_id INTEGER, ol_delivery_d INTEGER, ol_quantity INTEGER, ol_amount REAL, ol_dist_info TEXT, PRIMARY KEY (ol_w_id, ol_d_id, ol_o_id, ol_number)) STRICT;"
  "CREATE TABLE item (i_id INTEGER PRIMARY KEY, i_im_id INTEGER, i_name TEXT, i_price REAL, i_data TEXT) STRICT;"
  "CREATE TABLE stock (s_w_id INTEGER, s_i_id INTEGER, s_quantity INTEGER, s_dist_01 TEXT, s_dist_02 TEXT, s_dist_03 TEXT, s_dist_04 TEXT, s_dist_05 TEXT, s_dist_06 TEXT, s_dist_07 TEXT, s_dist_08 TEXT, s_dist_09 TEXT, s_dist_10 TEXT, s_ytd INTEGER, s_order_cnt INTEGER, s_remote_cnt INTEGER, s_data TEXT, PRIMARY KEY (s_w_id, s_i_id)) STRICT;";
static const char *TABLES[] = { "warehouse", "district", "customer", "history", "new_order", "orders", "order_line", "item", "stock" };

static int batch_rows = 0;
static void tick(sqlite3 *db, int rows) { batch_rows += rows; if (batch_rows >= 900) { ex(db, "COMMIT; BEGIN"); batch_rows = 0; } }

static double load(void) {
  for (const char *x = "\0-wal\0-shm\0"; ; ) { char f[4096]; snprintf(f, sizeof f, "%s%s", g_db, x); unlink(f); x += strlen(x) + 1; if (!*x) break; }
  sqlite3 *db = open_db();
  double t0 = now_s();
  ex(db, SCHEMA);
  if (g_immu) {
    char sql[256]; snprintf(sql, sizeof sql, "SELECT immu_init('tpcc', '{\"index\": %s}')", g_index ? "true" : "false"); ex(db, sql);
    for (int i = 0; i < 9; i++) { snprintf(sql, sizeof sql, "SELECT immu_enable('%s', 'versioned')", TABLES[i]); ex(db, sql); }
  }
  char a[600], b[64], c[64], d[64], e[64], f[64], g[64], h[64];
  sqlite3_stmt *it = prep(db, "INSERT INTO item VALUES (?,?,?,?,?)");
  sqlite3_stmt *wh = prep(db, "INSERT INTO warehouse VALUES (?,?,?,?,?,?,?,?,300000.0)");
  sqlite3_stmt *st = prep(db, "INSERT INTO stock VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,0,0,0,?)");
  sqlite3_stmt *di = prep(db, "INSERT INTO district VALUES (?,?,?,?,?,?,?,?,?,30000.0,3001)");
  sqlite3_stmt *cu = prep(db, "INSERT INTO customer VALUES (?,?,?,?,'OE',?,?,?,?,?,?,?,?,?,50000.0,?,-10.0,10.0,1,0,?)");
  sqlite3_stmt *hi = prep(db, "INSERT INTO history (h_c_id,h_c_d_id,h_c_w_id,h_d_id,h_w_id,h_date,h_amount,h_data) VALUES (?,?,?,?,?,?,10.0,?)");
  sqlite3_stmt *orr = prep(db, "INSERT INTO orders VALUES (?,?,?,?,?,?,?,1)");
  sqlite3_stmt *ol = prep(db, "INSERT INTO order_line VALUES (?,?,?,?,?,?,?,5,?,?)");
  sqlite3_stmt *no = prep(db, "INSERT INTO new_order VALUES (?,?,?)");
#define RUN(s) do { if (sqlite3_step(s) != SQLITE_DONE) die(db, #s); sqlite3_reset(s); } while (0)
#define BT(s, i, v) sqlite3_bind_text(s, i, v, -1, SQLITE_TRANSIENT)
  ex(db, "BEGIN");
  for (int i = 1; i <= NITEM; i++) {
    astr(b, 14, 24); data_orig(a, 26, 50);
    sqlite3_bind_int(it, 1, i); sqlite3_bind_int(it, 2, urand(1, 10000)); BT(it, 3, b); sqlite3_bind_double(it, 4, urand(100, 10000) / 100.0); BT(it, 5, a); RUN(it); tick(db, 1);
  }
  int64_t since = (int64_t)time(NULL);
  for (int w = 1; w <= g_wh; w++) {
    astr(b, 6, 10); astr(c, 10, 20); astr(d, 10, 20); astr(e, 10, 20); astr(f, 2, 2); nstr(g, 9);
    sqlite3_bind_int(wh, 1, w); BT(wh, 2, b); BT(wh, 3, c); BT(wh, 4, d); BT(wh, 5, e); BT(wh, 6, f); BT(wh, 7, g); sqlite3_bind_double(wh, 8, urand(0, 2000) / 10000.0); RUN(wh); tick(db, 1);
    for (int i = 1; i <= NITEM; i++) {
      sqlite3_bind_int(st, 1, w); sqlite3_bind_int(st, 2, i); sqlite3_bind_int(st, 3, urand(10, 100));
      for (int k = 0; k < 10; k++) { astr(h, 24, 24); BT(st, 4 + k, h); }
      data_orig(a, 26, 50); BT(st, 14, a); RUN(st); tick(db, 1);
    }
    for (int dd = 1; dd <= NDIST; dd++) {
      astr(b, 6, 10); astr(c, 10, 20); astr(d, 10, 20); astr(e, 10, 20); astr(f, 2, 2); nstr(g, 9);
      sqlite3_bind_int(di, 1, w); sqlite3_bind_int(di, 2, dd); BT(di, 3, b); BT(di, 4, c); BT(di, 5, d); BT(di, 6, e); BT(di, 7, f); BT(di, 8, g); sqlite3_bind_double(di, 9, urand(0, 2000) / 10000.0); RUN(di); tick(db, 1);
      for (int cc = 1; cc <= NCUST; cc++) {
        char last[32], phone[17]; astr(b, 8, 16); lastname(cc <= 1000 ? cc - 1 : nurand(255, 0, 999, C_LAST), last);
        astr(c, 10, 20); astr(d, 10, 20); astr(e, 10, 20); astr(f, 2, 2); nstr(g, 9); nstr(phone, 16); astr(a, 300, 500);
        sqlite3_bind_int(cu, 1, w); sqlite3_bind_int(cu, 2, dd); sqlite3_bind_int(cu, 3, cc); BT(cu, 4, b); BT(cu, 5, last); BT(cu, 6, c); BT(cu, 7, d); BT(cu, 8, e); BT(cu, 9, f); BT(cu, 10, g); BT(cu, 11, phone);
        sqlite3_bind_int64(cu, 12, since); BT(cu, 13, urand(1, 10) == 1 ? "BC" : "GC"); sqlite3_bind_double(cu, 14, urand(0, 5000) / 10000.0); BT(cu, 15, a); RUN(cu);
        astr(a, 12, 24);
        sqlite3_bind_int(hi, 1, cc); sqlite3_bind_int(hi, 2, dd); sqlite3_bind_int(hi, 3, w); sqlite3_bind_int(hi, 4, dd); sqlite3_bind_int(hi, 5, w); sqlite3_bind_int64(hi, 6, since); BT(hi, 7, a); RUN(hi); tick(db, 2);
      }
      int perm[NORD]; for (int i = 0; i < NORD; i++) perm[i] = i + 1;
      for (int i = NORD - 1; i > 0; i--) { int j = urand(0, i), t = perm[i]; perm[i] = perm[j]; perm[j] = t; }
      for (int o = 1; o <= NORD; o++) {
        int cnt = urand(5, 15), delivered = o < NEWORD_FIRST;
        sqlite3_bind_int(orr, 1, w); sqlite3_bind_int(orr, 2, dd); sqlite3_bind_int(orr, 3, o); sqlite3_bind_int(orr, 4, perm[o - 1]); sqlite3_bind_int64(orr, 5, since);
        if (delivered) sqlite3_bind_int(orr, 6, urand(1, 10)); else sqlite3_bind_null(orr, 6);
        sqlite3_bind_int(orr, 7, cnt); RUN(orr);
        for (int l = 1; l <= cnt; l++) {
          astr(h, 24, 24);
          sqlite3_bind_int(ol, 1, w); sqlite3_bind_int(ol, 2, dd); sqlite3_bind_int(ol, 3, o); sqlite3_bind_int(ol, 4, l); sqlite3_bind_int(ol, 5, urand(1, NITEM)); sqlite3_bind_int(ol, 6, w);
          if (delivered) sqlite3_bind_int64(ol, 7, since); else sqlite3_bind_null(ol, 7);
          sqlite3_bind_double(ol, 8, delivered ? 0.0 : urand(1, 999999) / 100.0); BT(ol, 9, h); RUN(ol);
        }
        if (!delivered) { sqlite3_bind_int(no, 1, w); sqlite3_bind_int(no, 2, dd); sqlite3_bind_int(no, 3, o); RUN(no); }
        tick(db, 2 + cnt);
      }
    }
  }
  ex(db, "COMMIT");
  sqlite3_finalize(it); sqlite3_finalize(wh); sqlite3_finalize(st); sqlite3_finalize(di); sqlite3_finalize(cu); sqlite3_finalize(hi); sqlite3_finalize(orr); sqlite3_finalize(ol); sqlite3_finalize(no);
  ex(db, "PRAGMA wal_checkpoint(TRUNCATE); ANALYZE");
  double t = now_s() - t0;
  sqlite3_close(db);
  return t;
}

/* ---- transactions */
typedef struct {
  sqlite3 *db;
  sqlite3_stmt *w_tax, *d_next, *c_disc, *o_ins, *no_ins, *i_get, *s_get, *s_upd, *ol_ins;
  sqlite3_stmt *w_pay, *d_pay, *c_byname, *c_get, *c_pay, *c_paybc, *h_ins;
  sqlite3_stmt *o_last, *ol_get;
  sqlite3_stmt *no_min, *no_del, *o_carrier, *ol_deliv, *ol_sum, *c_deliv;
  sqlite3_stmt *d_nexto, *slev;
} W;

#define STEP_ROW(s) do { int _r = sqlite3_step(s); if (_r == SQLITE_BUSY || _r == SQLITE_LOCKED) return SQLITE_BUSY; if (_r != SQLITE_ROW) { fprintf(stderr, "tpcc: %s: %d %s\n", sqlite3_sql(s), _r, sqlite3_errmsg(x->db)); return SQLITE_ERROR; } } while (0)
#define STEP_DONE(s) do { int _r = sqlite3_step(s); if (_r == SQLITE_BUSY || _r == SQLITE_LOCKED) return SQLITE_BUSY; if (_r != SQLITE_DONE && _r != SQLITE_ROW) { fprintf(stderr, "tpcc: %s: %d %s\n", sqlite3_sql(s), _r, sqlite3_errmsg(x->db)); return SQLITE_ERROR; } } while (0)
#define R(s) sqlite3_reset(s)
#define BI(s, i, v) sqlite3_bind_int64(s, i, v)

static void prepare_all(W *x) {
  sqlite3 *db = x->db;
  x->w_tax = prep(db, "SELECT w_tax FROM warehouse WHERE w_id = ?");
  x->d_next = prep(db, "UPDATE district SET d_next_o_id = d_next_o_id + 1 WHERE d_w_id = ? AND d_id = ? RETURNING d_tax, d_next_o_id - 1");
  x->c_disc = prep(db, "SELECT c_discount, c_last, c_credit FROM customer WHERE c_w_id = ? AND c_d_id = ? AND c_id = ?");
  x->o_ins = prep(db, "INSERT INTO orders VALUES (?,?,?,?,?,NULL,?,?)");
  x->no_ins = prep(db, "INSERT INTO new_order VALUES (?,?,?)");
  x->i_get = prep(db, "SELECT i_price, i_name, i_data FROM item WHERE i_id = ?");
  x->s_get = prep(db, "SELECT s_quantity, s_data, s_dist_01, s_dist_02, s_dist_03, s_dist_04, s_dist_05, s_dist_06, s_dist_07, s_dist_08, s_dist_09, s_dist_10 FROM stock WHERE s_w_id = ? AND s_i_id = ?");
  x->s_upd = prep(db, "UPDATE stock SET s_quantity = ?, s_ytd = s_ytd + ?, s_order_cnt = s_order_cnt + 1, s_remote_cnt = s_remote_cnt + ? WHERE s_w_id = ? AND s_i_id = ?");
  x->ol_ins = prep(db, "INSERT INTO order_line VALUES (?,?,?,?,?,?,NULL,?,?,?)");
  x->w_pay = prep(db, "UPDATE warehouse SET w_ytd = w_ytd + ? WHERE w_id = ? RETURNING w_name");
  x->d_pay = prep(db, "UPDATE district SET d_ytd = d_ytd + ? WHERE d_w_id = ? AND d_id = ? RETURNING d_name");
  x->c_byname = prep(db, "SELECT c_id FROM customer WHERE c_w_id = ? AND c_d_id = ? AND c_last = ? ORDER BY c_first");
  x->c_get = prep(db, "SELECT c_credit, c_balance FROM customer WHERE c_w_id = ? AND c_d_id = ? AND c_id = ?");
  x->c_pay = prep(db, "UPDATE customer SET c_balance = c_balance - ?1, c_ytd_payment = c_ytd_payment + ?1, c_payment_cnt = c_payment_cnt + 1 WHERE c_w_id = ?2 AND c_d_id = ?3 AND c_id = ?4");
  x->c_paybc = prep(db, "UPDATE customer SET c_balance = c_balance - ?1, c_ytd_payment = c_ytd_payment + ?1, c_payment_cnt = c_payment_cnt + 1, c_data = substr(printf('%d %d %d %d %d %.2f | ', ?4, ?3, ?2, ?3, ?2, ?1) || c_data, 1, 500) WHERE c_w_id = ?2 AND c_d_id = ?3 AND c_id = ?4");
  x->h_ins = prep(db, "INSERT INTO history (h_c_id,h_c_d_id,h_c_w_id,h_d_id,h_w_id,h_date,h_amount,h_data) VALUES (?,?,?,?,?,?,?,?)");
  x->o_last = prep(db, "SELECT o_id, o_entry_d, o_carrier_id FROM orders WHERE o_w_id = ? AND o_d_id = ? AND o_c_id = ? ORDER BY o_id DESC LIMIT 1");
  x->ol_get = prep(db, "SELECT ol_i_id, ol_supply_w_id, ol_quantity, ol_amount, ol_delivery_d FROM order_line WHERE ol_w_id = ? AND ol_d_id = ? AND ol_o_id = ?");
  x->no_min = prep(db, "SELECT min(no_o_id) FROM new_order WHERE no_w_id = ? AND no_d_id = ?");
  x->no_del = prep(db, "DELETE FROM new_order WHERE no_w_id = ? AND no_d_id = ? AND no_o_id = ?");
  x->o_carrier = prep(db, "UPDATE orders SET o_carrier_id = ? WHERE o_w_id = ? AND o_d_id = ? AND o_id = ? RETURNING o_c_id");
  x->ol_deliv = prep(db, "UPDATE order_line SET ol_delivery_d = ? WHERE ol_w_id = ? AND ol_d_id = ? AND ol_o_id = ?");
  x->ol_sum = prep(db, "SELECT sum(ol_amount) FROM order_line WHERE ol_w_id = ? AND ol_d_id = ? AND ol_o_id = ?");
  x->c_deliv = prep(db, "UPDATE customer SET c_balance = c_balance + ?, c_delivery_cnt = c_delivery_cnt + 1 WHERE c_w_id = ? AND c_d_id = ? AND c_id = ?");
  x->d_nexto = prep(db, "SELECT d_next_o_id FROM district WHERE d_w_id = ? AND d_id = ?");
  x->slev = prep(db, "SELECT count(DISTINCT s_i_id) FROM order_line JOIN stock ON s_w_id = ol_w_id AND s_i_id = ol_i_id WHERE ol_w_id = ? AND ol_d_id = ? AND ol_o_id >= ? AND ol_o_id < ? AND s_quantity < ?");
}

/* Pick a customer: 60 % by last name (the middle one by first name), else by id. */
static int pick_customer(W *x, int w, int d, int *c_id) {
  if (urand(1, 100) <= 60) {
    char last[32]; lastname(nurand(255, 0, 999, C_LAST), last);
    int ids[NCUST], n = 0;
    BI(x->c_byname, 1, w); BI(x->c_byname, 2, d); sqlite3_bind_text(x->c_byname, 3, last, -1, SQLITE_TRANSIENT);
    int rc;
    while ((rc = sqlite3_step(x->c_byname)) == SQLITE_ROW) ids[n++] = sqlite3_column_int(x->c_byname, 0);
    R(x->c_byname);
    if (rc == SQLITE_BUSY) return SQLITE_BUSY;
    *c_id = n ? ids[(n - 1) / 2] : nurand(1023, 1, NCUST, C_ID);
  } else *c_id = nurand(1023, 1, NCUST, C_ID);
  return SQLITE_OK;
}

static int tx_neworder(W *x, int w, int *rolled_back) {
  int d = urand(1, NDIST), c = nurand(1023, 1, NCUST, C_ID), cnt = urand(5, 15), bad = urand(1, 100) == 1;
  int items[15], sup[15], qty[15], all_local = 1;
  for (int i = 0; i < cnt; i++) {
    items[i] = (bad && i == cnt - 1) ? NITEM + 1 : nurand(8191, 1, NITEM, C_OL);
    sup[i] = (g_wh > 1 && urand(1, 100) == 1) ? (w % g_wh) + 1 : w;
    if (sup[i] != w) all_local = 0;
    qty[i] = urand(1, 10);
  }
  BI(x->w_tax, 1, w); STEP_ROW(x->w_tax); R(x->w_tax);
  BI(x->d_next, 1, w); BI(x->d_next, 2, d); STEP_ROW(x->d_next); int o = sqlite3_column_int(x->d_next, 1); STEP_DONE(x->d_next); R(x->d_next);
  BI(x->c_disc, 1, w); BI(x->c_disc, 2, d); BI(x->c_disc, 3, c); STEP_ROW(x->c_disc); R(x->c_disc);
  BI(x->o_ins, 1, w); BI(x->o_ins, 2, d); BI(x->o_ins, 3, o); BI(x->o_ins, 4, c); BI(x->o_ins, 5, (int64_t)time(NULL)); BI(x->o_ins, 6, cnt); BI(x->o_ins, 7, all_local); STEP_DONE(x->o_ins); R(x->o_ins);
  BI(x->no_ins, 1, w); BI(x->no_ins, 2, d); BI(x->no_ins, 3, o); STEP_DONE(x->no_ins); R(x->no_ins);
  for (int i = 0; i < cnt; i++) {
    BI(x->i_get, 1, items[i]);
    int rc = sqlite3_step(x->i_get);
    if (rc == SQLITE_DONE) { R(x->i_get); *rolled_back = 1; return SQLITE_OK; } /* unused item: the spec's 1 % rollback */
    if (rc != SQLITE_ROW) { R(x->i_get); return rc == SQLITE_BUSY ? SQLITE_BUSY : SQLITE_ERROR; }
    double price = sqlite3_column_double(x->i_get, 0); R(x->i_get);
    BI(x->s_get, 1, sup[i]); BI(x->s_get, 2, items[i]); STEP_ROW(x->s_get);
    int sq = sqlite3_column_int(x->s_get, 0);
    char dist[25]; snprintf(dist, sizeof dist, "%s", (const char *)sqlite3_column_text(x->s_get, 2 + d - 1)); R(x->s_get);
    sq = sq - qty[i] >= 10 ? sq - qty[i] : sq - qty[i] + 91;
    BI(x->s_upd, 1, sq); BI(x->s_upd, 2, qty[i]); BI(x->s_upd, 3, sup[i] != w); BI(x->s_upd, 4, sup[i]); BI(x->s_upd, 5, items[i]); STEP_DONE(x->s_upd); R(x->s_upd);
    BI(x->ol_ins, 1, w); BI(x->ol_ins, 2, d); BI(x->ol_ins, 3, o); BI(x->ol_ins, 4, i + 1); BI(x->ol_ins, 5, items[i]); BI(x->ol_ins, 6, sup[i]); BI(x->ol_ins, 7, qty[i]);
    sqlite3_bind_double(x->ol_ins, 8, qty[i] * price); sqlite3_bind_text(x->ol_ins, 9, dist, -1, SQLITE_TRANSIENT); STEP_DONE(x->ol_ins); R(x->ol_ins);
  }
  return SQLITE_OK;
}

static int tx_payment(W *x, int w) {
  int d = urand(1, NDIST), cw = w, cd = d, c;
  if (g_wh > 1 && urand(1, 100) <= 15) { cw = urand(1, g_wh); cd = urand(1, NDIST); }
  double amt = urand(100, 500000) / 100.0;
  sqlite3_bind_double(x->w_pay, 1, amt); BI(x->w_pay, 2, w); STEP_ROW(x->w_pay); STEP_DONE(x->w_pay); R(x->w_pay);
  sqlite3_bind_double(x->d_pay, 1, amt); BI(x->d_pay, 2, w); BI(x->d_pay, 3, d); STEP_ROW(x->d_pay); STEP_DONE(x->d_pay); R(x->d_pay);
  if (pick_customer(x, cw, cd, &c) != SQLITE_OK) return SQLITE_BUSY;
  BI(x->c_get, 1, cw); BI(x->c_get, 2, cd); BI(x->c_get, 3, c); STEP_ROW(x->c_get);
  int bc = strcmp((const char *)sqlite3_column_text(x->c_get, 0), "BC") == 0; R(x->c_get);
  sqlite3_stmt *u = bc ? x->c_paybc : x->c_pay;
  sqlite3_bind_double(u, 1, amt); BI(u, 2, cw); BI(u, 3, cd); BI(u, 4, c); STEP_DONE(u); R(u);
  char hd[32]; snprintf(hd, sizeof hd, "w%d d%d", w, d);
  BI(x->h_ins, 1, c); BI(x->h_ins, 2, cd); BI(x->h_ins, 3, cw); BI(x->h_ins, 4, d); BI(x->h_ins, 5, w); BI(x->h_ins, 6, (int64_t)time(NULL)); sqlite3_bind_double(x->h_ins, 7, amt);
  sqlite3_bind_text(x->h_ins, 8, hd, -1, SQLITE_TRANSIENT); STEP_DONE(x->h_ins); R(x->h_ins);
  return SQLITE_OK;
}

static int tx_orderstatus(W *x, int w) {
  int d = urand(1, NDIST), c;
  if (pick_customer(x, w, d, &c) != SQLITE_OK) return SQLITE_BUSY;
  BI(x->c_get, 1, w); BI(x->c_get, 2, d); BI(x->c_get, 3, c); STEP_ROW(x->c_get); R(x->c_get);
  BI(x->o_last, 1, w); BI(x->o_last, 2, d); BI(x->o_last, 3, c);
  int rc = sqlite3_step(x->o_last);
  if (rc == SQLITE_ROW) {
    int o = sqlite3_column_int(x->o_last, 0); R(x->o_last);
    BI(x->ol_get, 1, w); BI(x->ol_get, 2, d); BI(x->ol_get, 3, o);
    while ((rc = sqlite3_step(x->ol_get)) == SQLITE_ROW) {}
    R(x->ol_get);
    if (rc != SQLITE_DONE) return SQLITE_BUSY;
  } else { R(x->o_last); if (rc != SQLITE_DONE) return SQLITE_BUSY; }
  return SQLITE_OK;
}

static int tx_delivery(W *x, int w) {
  int carrier = urand(1, 10); int64_t now = (int64_t)time(NULL);
  for (int d = 1; d <= NDIST; d++) {
    BI(x->no_min, 1, w); BI(x->no_min, 2, d); STEP_ROW(x->no_min);
    if (sqlite3_column_type(x->no_min, 0) == SQLITE_NULL) { R(x->no_min); continue; }
    int o = sqlite3_column_int(x->no_min, 0); R(x->no_min);
    BI(x->no_del, 1, w); BI(x->no_del, 2, d); BI(x->no_del, 3, o); STEP_DONE(x->no_del); R(x->no_del);
    BI(x->o_carrier, 1, carrier); BI(x->o_carrier, 2, w); BI(x->o_carrier, 3, d); BI(x->o_carrier, 4, o); STEP_ROW(x->o_carrier);
    int c = sqlite3_column_int(x->o_carrier, 0); STEP_DONE(x->o_carrier); R(x->o_carrier);
    BI(x->ol_deliv, 1, now); BI(x->ol_deliv, 2, w); BI(x->ol_deliv, 3, d); BI(x->ol_deliv, 4, o); STEP_DONE(x->ol_deliv); R(x->ol_deliv);
    BI(x->ol_sum, 1, w); BI(x->ol_sum, 2, d); BI(x->ol_sum, 3, o); STEP_ROW(x->ol_sum); double amt = sqlite3_column_double(x->ol_sum, 0); R(x->ol_sum);
    sqlite3_bind_double(x->c_deliv, 1, amt); BI(x->c_deliv, 2, w); BI(x->c_deliv, 3, d); BI(x->c_deliv, 4, c); STEP_DONE(x->c_deliv); R(x->c_deliv);
  }
  return SQLITE_OK;
}

static int tx_stocklevel(W *x, int w) {
  int d = urand(1, NDIST), threshold = urand(10, 20);
  BI(x->d_nexto, 1, w); BI(x->d_nexto, 2, d); STEP_ROW(x->d_nexto); int o = sqlite3_column_int(x->d_nexto, 0); R(x->d_nexto);
  BI(x->slev, 1, w); BI(x->slev, 2, d); BI(x->slev, 3, o - 20); BI(x->slev, 4, o); BI(x->slev, 5, threshold); STEP_ROW(x->slev); R(x->slev);
  return SQLITE_OK;
}

static void reset_all(W *x) { sqlite3_stmt *s = NULL; while ((s = sqlite3_next_stmt(x->db, s)) != NULL) sqlite3_reset(s); }

/* ---- latency histogram: buckets 2 % wide from 1 us, so merged percentiles
   are exact to 2 % across workers. */
#define NB 1000
static int bucket(double ms) { double us = ms * 1000.0; if (us < 1) return 0; int b = (int)(log(us) / log(1.02)) + 1; return b >= NB ? NB - 1 : b; }
static double bucket_ms(int b) { return b == 0 ? 0.001 : pow(1.02, b) / 1000.0; }
static double hist_pct(const uint32_t *h, long n, double q) { long want = (long)(q * n), acc = 0; if (want >= n) want = n - 1; for (int b = 0; b < NB; b++) { acc += h[b]; if (acc > want) return bucket_ms(b); } return 0; }

/* ---- worker process: writes one result line to fd */
static void worker(int id, int fd, double t_start, double t_end) {
  rs = 0x9E3779B97F4A7C15ULL ^ ((uint64_t)getpid() << 17) ^ (uint64_t)id; for (int i = 0; i < 8; i++) rnd();
  W x = { 0 }; x.db = open_db(); prepare_all(&x);
  int w = id % g_wh + 1;
  long cnt[T_N] = { 0 }, rb = 0, busy = 0, ledger_tx = 0, errors = 0;
  static uint32_t hist[T_N][NB]; double sum[T_N] = { 0 }, mx[T_N] = { 0 };
  while (now_s() < t_start) usleep(1000);
  for (;;) {
    double t0 = now_s(); if (t0 >= t_end) break;
    int r = urand(1, 100), t = r <= 45 ? T_NEWORD : r <= 88 ? T_PAYMENT : r <= 92 ? T_OSTAT : r <= 96 ? T_DELIV : T_SLEV;
    int readonly = t == T_OSTAT || t == T_SLEV, rc, rolled = 0;
    uint64_t saved = rs;
    for (;;) {
      rs = saved; rolled = 0;
      if (sqlite3_exec(x.db, readonly ? "BEGIN" : "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        if (sqlite3_errcode(x.db) == SQLITE_BUSY) { busy++; continue; }
        fprintf(stderr, "tpcc: worker %d: BEGIN: %s\n", id, sqlite3_errmsg(x.db)); errors++; rc = SQLITE_ERROR; break;
      }
      int64_t ch0 = sqlite3_total_changes64(x.db);
      rc = t == T_NEWORD ? tx_neworder(&x, w, &rolled) : t == T_PAYMENT ? tx_payment(&x, w) : t == T_OSTAT ? tx_orderstatus(&x, w) : t == T_DELIV ? tx_delivery(&x, w) : tx_stocklevel(&x, w);
      int changed = sqlite3_total_changes64(x.db) != ch0;
      reset_all(&x);
      if (rc == SQLITE_OK && rolled) { sqlite3_exec(x.db, "ROLLBACK", NULL, NULL, NULL); rb++; break; }
      if (rc == SQLITE_OK) {
        rc = sqlite3_exec(x.db, "COMMIT", NULL, NULL, NULL);
        if (rc == SQLITE_OK) { if (changed && !readonly) ledger_tx++; break; }
      }
      if (sqlite3_get_autocommit(x.db) == 0) sqlite3_exec(x.db, "ROLLBACK", NULL, NULL, NULL);
      if (rc == SQLITE_BUSY || rc == SQLITE_LOCKED || sqlite3_errcode(x.db) == SQLITE_BUSY) { busy++; continue; }
      fprintf(stderr, "tpcc: worker %d: %s failed: %s\n", id, TNAME[t], sqlite3_errmsg(x.db)); errors++; break;
    }
    double dt = now_s() - t0;
    cnt[t]++; hist[t][bucket(dt * 1000.0)]++; sum[t] += dt * 1000.0; if (dt * 1000.0 > mx[t]) mx[t] = dt * 1000.0;
  }
  /* One line: id, counters, then per type: count, sum, max, and the
     non-empty buckets as "b:n". */
  static char out[1 << 16]; int n = snprintf(out, sizeof out, "%d %ld %ld %ld %ld", id, rb, busy, ledger_tx, errors);
  for (int t = 0; t < T_N; t++) {
    int nz = 0; for (int b = 0; b < NB; b++) nz += hist[t][b] != 0;
    n += snprintf(out + n, sizeof out - n, " %ld %.3f %.3f %d", cnt[t], sum[t], mx[t], nz);
    for (int b = 0; b < NB; b++) if (hist[t][b]) n += snprintf(out + n, sizeof out - n, " %d:%u", b, hist[t][b]);
  }
  n += snprintf(out + n, sizeof out - n, "\n");
  /* Pipe writes above PIPE_BUF are not atomic: take a lock file so lines do not interleave. */
  { char lk[4200]; snprintf(lk, sizeof lk, "%s.tpcc-lock", g_db); int lf = open(lk, O_CREAT | O_RDWR, 0644); if (lf >= 0) flock(lf, LOCK_EX);
    for (int off = 0; off < n; ) { ssize_t r = write(fd, out + off, n - off); if (r <= 0) _exit(3); off += (int)r; }
    if (lf >= 0) { flock(lf, LOCK_UN); close(lf); } }
  sqlite3_close(x.db);
  _exit(0);
}

static void checkpointer(int fd, double t_end) {
  sqlite3 *db = open_db();
  long restarts = 0, gaveup = 0; int64_t walmax = 0; int page = (int)one_int(db, "PRAGMA page_size");
  while (now_s() < t_end) {
    int nlog = 0, nck = 0;
    sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_PASSIVE, &nlog, &nck);
    int64_t used = (int64_t)nlog * (page + 24); if (used > walmax) walmax = used;
    if (used > 64LL * 1024 * 1024) {
      sqlite3_busy_timeout(db, 250);
      int rc = sqlite3_wal_checkpoint_v2(db, NULL, SQLITE_CHECKPOINT_RESTART, NULL, NULL);
      sqlite3_busy_timeout(db, 10000);
      if (rc == SQLITE_OK) restarts++; else gaveup++;
    }
    usleep(1000000);
  }
  char out[128]; int n = snprintf(out, sizeof out, "%ld %ld %lld\n", restarts, gaveup, (long long)walmax);
  if (write(fd, out, n) != n) _exit(3);
  sqlite3_close(db); _exit(0);
}

int main(int argc, char **argv) {
  int do_load = 1;
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
    if (!strcmp(a, "-db") && v) g_db = argv[++i];
    else if (!strcmp(a, "-engine") && v) g_engine = argv[++i];
    else if (!strcmp(a, "-warehouses") && v) g_wh = atoi(argv[++i]);
    else if (!strcmp(a, "-workers") && v) g_workers = atoi(argv[++i]);
    else if (!strcmp(a, "-seconds") && v) g_seconds = atoi(argv[++i]);
    else if (!strcmp(a, "-warmup") && v) g_warmup = atoi(argv[++i]);
    else if (!strcmp(a, "-fullfsync") && v) g_fullfsync = atoi(argv[++i]);
    else if (!strcmp(a, "-reuse")) do_load = 0;
    else if (!strcmp(a, "-loadonly")) do_load = 2;
    else { fprintf(stderr, "usage: bench_tpcc -db FILE -engine sqlite|immu|immu-idx [-warehouses W] [-workers N] [-seconds S] [-warmup S] [-fullfsync 0|1] [-reuse | -loadonly]\n"); return 2; }
  }
  if (!g_db) { fprintf(stderr, "tpcc: -db is required\n"); return 2; }
  if (!strcmp(g_engine, "immu")) g_immu = 1; else if (!strcmp(g_engine, "immu-idx")) g_immu = 1, g_index = 1; else if (strcmp(g_engine, "sqlite")) { fprintf(stderr, "tpcc: unknown engine %s\n", g_engine); return 2; }
  rs = 0xC0FFEEULL ^ (uint64_t)g_wh;
  double load_s = do_load ? load() : 0;
  if (do_load) fprintf(stderr, "tpcc: %s loaded %d warehouse(s) in %.1f s\n", g_engine, g_wh, load_s);
  if (do_load == 2) { struct stat lb; stat(g_db, &lb); printf("{\"engine\": \"%s\", \"warehouses\": %d, \"load_s\": %.1f, \"db_mib\": %.0f}\n", g_engine, g_wh, load_s, lb.st_size / 1048576.0); return 0; }

  sqlite3 *db = open_db();
  int64_t head0 = g_immu ? head_tx(db) : 0;
  sqlite3_close(db);

  int pw[2], pc[2]; if (pipe(pw) || pipe(pc)) { perror("pipe"); return 2; }
  double t_start = now_s() + 0.5 + g_warmup, t_end = t_start + g_seconds;
  /* The warm-up runs the same mix; its transactions are not counted, so
     workers start at t_start - warmup and count from t_start. */
  pid_t ck = fork(); if (ck == 0) { close(pw[0]); close(pc[0]); checkpointer(pc[1], t_end); }
  pid_t *kids = calloc(g_workers, sizeof(pid_t));
  for (int i = 0; i < g_workers; i++) { kids[i] = fork(); if (kids[i] == 0) { close(pw[0]); close(pc[0]); worker(i, pw[1], t_start - g_warmup, t_start); } }
  /* Read the warm-up results (only their ledger transactions count, for the
     contract check), then run the measured phase. */
  long warm_ledger = 0;
  {
    static char buf[1 << 22]; size_t got = 0; int lines = 0;
    while (lines < g_workers) { ssize_t r = read(pw[0], buf + got, sizeof buf - got - 1); if (r <= 0) break; for (ssize_t k = 0; k < r; k++) if (buf[got + k] == '\n') lines++; got += r; }
    buf[got] = 0;
    for (char *ln = buf; ln && *ln; ) { int id; long a, b, c, e; if (sscanf(ln, "%d %ld %ld %ld %ld", &id, &a, &b, &c, &e) == 5) warm_ledger += c; ln = strchr(ln, '\n'); if (ln) ln++; }
  }
  for (int i = 0; i < g_workers; i++) waitpid(kids[i], NULL, 0);
  for (int i = 0; i < g_workers; i++) { kids[i] = fork(); if (kids[i] == 0) { close(pw[0]); close(pc[0]); worker(i, pw[1], t_start, t_end); } }
  close(pw[1]); close(pc[1]);
  long cnt[T_N] = { 0 }, rb = 0, busy = 0, ledger_tx = 0, errors = 0;
  double sum[T_N] = { 0 }, mx[T_N] = { 0 };
  static uint32_t hist[T_N][NB];
  FILE *f = fdopen(pw[0], "r");
  for (int k = 0; k < g_workers; k++) {
    int id; long a, b, c, e;
    if (fscanf(f, "%d %ld %ld %ld %ld", &id, &a, &b, &c, &e) != 5) { fprintf(stderr, "tpcc: a worker reported nothing\n"); return 2; }
    rb += a; busy += b; ledger_tx += c; errors += e;
    for (int t = 0; t < T_N; t++) {
      long n; double sm, m; int nz;
      if (fscanf(f, "%ld %lf %lf %d", &n, &sm, &m, &nz) != 4) return 2;
      cnt[t] += n; sum[t] += sm; if (m > mx[t]) mx[t] = m;
      for (int k = 0; k < nz; k++) { int b; unsigned c; if (fscanf(f, "%d:%u", &b, &c) != 2 || b < 0 || b >= NB) return 2; hist[t][b] += c; }
    }
  }
  for (int i = 0; i < g_workers; i++) waitpid(kids[i], NULL, 0);
  long restarts = 0, gaveup = 0; long long walmax = 0;
  FILE *fc = fdopen(pc[0], "r"); waitpid(ck, NULL, 0);
  if (fscanf(fc, "%ld %ld %lld", &restarts, &gaveup, &walmax) != 3) fprintf(stderr, "tpcc: no checkpointer report\n");

  db = open_db();
  int ok = errors == 0;
  char checks[512] = "";
  if (g_immu) {
    int64_t head1 = head_tx(db);
    int64_t problems = one_int(db, "SELECT count(*) FROM immu_check");
    /* The contract: one ledger transaction per committed transaction that
       changed rows, warm-up included (the head was read before it). */
    int64_t grew = head1 - head0, expected = ledger_tx + warm_ledger;
    snprintf(checks, sizeof checks, ", \"ledger_grew\": %lld, \"ledger_expected\": %lld, \"immu_check_rows\": %lld", (long long)grew, (long long)expected, (long long)problems);
    if (problems || grew != expected) ok = 0;
  }
  sqlite3_stmt *ic = prep(db, "PRAGMA quick_check"); const char *integ = sqlite3_step(ic) == SQLITE_ROW ? (const char *)sqlite3_column_text(ic, 0) : "?";
  int integ_ok = integ && !strcmp(integ, "ok"); if (!integ_ok) ok = 0;
  sqlite3_finalize(ic);
  ex(db, "PRAGMA wal_checkpoint(TRUNCATE)");
  sqlite3_close(db);
  { char lk[4200]; snprintf(lk, sizeof lk, "%s.tpcc-lock", g_db); unlink(lk); }
  struct stat sb; stat(g_db, &sb);

  long total = 0; for (int t = 0; t < T_N; t++) total += cnt[t];
  printf("{\"engine\": \"%s\", \"warehouses\": %d, \"workers\": %d, \"seconds\": %d, \"fullfsync\": %d, \"load_s\": %.1f, \"nopm\": %.0f, \"tpm\": %.0f, \"new_order_rollbacks\": %ld, \"busy_retries\": %ld, \"write_commits\": %ld, \"errors\": %ld",
         g_engine, g_wh, g_workers, g_seconds, g_fullfsync, load_s, cnt[T_NEWORD] * 60.0 / g_seconds, total * 60.0 / g_seconds, rb, busy, ledger_tx, errors);
  for (int t = 0; t < T_N; t++) printf(", \"%s\": {\"n\": %ld, \"mean_ms\": %.2f, \"p50_ms\": %.2f, \"p95_ms\": %.2f, \"p99_ms\": %.2f, \"max_ms\": %.1f}", TNAME[t], cnt[t],
    cnt[t] ? sum[t] / cnt[t] : 0, cnt[t] ? hist_pct(hist[t], cnt[t], 0.50) : 0, cnt[t] ? hist_pct(hist[t], cnt[t], 0.95) : 0, cnt[t] ? hist_pct(hist[t], cnt[t], 0.99) : 0, mx[t]);
  printf(", \"restarts\": %ld, \"restarts_gave_up\": %ld, \"wal_used_max_mib\": %.0f, \"db_mib\": %.0f, \"integrity\": \"%s\"%s, \"ok\": %s}\n",
         restarts, gaveup, walmax / 1048576.0, sb.st_size / 1048576.0, integ_ok ? "ok" : "FAILED", checks, ok ? "true" : "false");
  return ok ? 0 : 1;
}
