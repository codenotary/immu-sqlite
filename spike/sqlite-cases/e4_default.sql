-- SPDX-License-Identifier: AGPL-3.0-only
-- Gate E4: ADD COLUMN with a non-NULL default changes what existing rows
-- return without firing any trigger. docs/plan.md rejects it for that reason.
.headers off
.mode list
.bail off
.read setup_orders.sql
ALTER TABLE orders ADD COLUMN note TEXT DEFAULT 'x';
SELECT CASE WHEN (SELECT group_concat(id || ':' || note, ' ') FROM orders) = '1:x 2:x'
       AND (SELECT count(*) FROM log) = 0 THEN 'ok  ' ELSE 'DIFF' END,
       'E4.a ADD COLUMN DEFAULT ''x'': old rows now read x, no trigger fired',
       'rows=' || (SELECT group_concat(id || ':' || note, ' ') FROM orders), 'log entries=' || (SELECT count(*) FROM log);

.read setup_orders.sql
ALTER TABLE orders ADD COLUMN flag INTEGER NOT NULL DEFAULT 7;
SELECT CASE WHEN (SELECT group_concat(id || ':' || flag, ' ') FROM orders) = '1:7 2:7'
       AND (SELECT count(*) FROM log) = 0 THEN 'ok  ' ELSE 'DIFF' END,
       'E4.b ADD COLUMN NOT NULL DEFAULT 7 (STRICT): old rows read 7, no trigger fired',
       'rows=' || (SELECT group_concat(id || ':' || flag, ' ') FROM orders), 'log entries=' || (SELECT count(*) FROM log);

.read setup_orders.sql
ALTER TABLE orders ADD COLUMN note TEXT;
SELECT CASE WHEN (SELECT count(*) FROM orders WHERE note IS NULL) = 2 AND (SELECT count(*) FROM log) = 0
       THEN 'ok  ' ELSE 'DIFF' END,
       'E4.c contrast: ADD COLUMN without default, old rows read NULL (absent from the immudb value, so entries still match)',
       'NULL rows=' || (SELECT count(*) FROM orders WHERE note IS NULL);

.read setup_orders.sql
ALTER TABLE orders ADD COLUMN at TEXT DEFAULT CURRENT_TIMESTAMP;
SELECT 'OBS ', 'E4.d ADD COLUMN with a non-constant default', 'columns=' || (SELECT group_concat(name, ',') FROM pragma_table_info('orders'));
