-- SPDX-License-Identifier: AGPL-3.0-only
-- Wrapper exit-test scenario (docs/decisions/phase5.md §2). Every wrapper runs
-- this file unchanged, on a fresh database, after loading the extension and
-- running connect.sql. Expected result: rows 1 (acme, 130.0) and 3 (initech,
-- 42.0); row 2 deleted with last value (globex, 7.5); row 4 never written.
-- WAL as the README recommends: on Apple's SQLite an unset synchronous drops
-- to NORMAL in WAL; the extension's explicit FULL must survive (P6).
PRAGMA journal_mode = WAL;
SELECT immu_init('wrappers');
CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT NOT NULL, total REAL) STRICT;
SELECT immu_enable('orders');
-- Setup code runs at every start: both calls are idempotent and write nothing.
SELECT immu_init('wrappers');
SELECT immu_enable('orders');
INSERT INTO orders VALUES (1, 'acme', 120.0);
BEGIN;
INSERT INTO orders VALUES (2, 'globex', 7.5);
INSERT INTO orders VALUES (3, 'initech', 42.0);
COMMIT;
BEGIN;
UPDATE orders SET total = 130.0 WHERE id = 1;
DELETE FROM orders WHERE id = 2;
COMMIT;
BEGIN;
INSERT INTO orders VALUES (4, 'hooli', 1.0);
ROLLBACK;
