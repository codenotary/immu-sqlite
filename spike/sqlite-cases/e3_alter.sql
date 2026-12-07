-- SPDX-License-Identifier: AGPL-3.0-only
-- Gate E3: ALTER TABLE add, rename and drop column with the generated triggers
-- present, then following the step order of docs/plan.md, "Schema changes".
-- Lines print ok or DIFF against the plan's claims, or OBS where it makes none.
.headers off
.mode list
.bail off
CREATE TEMP VIEW trig AS SELECT
  (SELECT count(*) FROM sqlite_schema WHERE type = 'trigger' AND tbl_name = 'orders') AS n,
  (SELECT coalesce(group_concat(sql, ' '), '') FROM sqlite_schema WHERE type = 'trigger' AND tbl_name = 'orders') AS body;
CREATE TEMP VIEW cols AS SELECT (SELECT group_concat(name, ',') FROM (SELECT name FROM pragma_table_info('orders') ORDER BY cid)) AS names;

-- a. ADD COLUMN with the triggers present (the plan drops them first anyway).
.read setup_orders.sql
ALTER TABLE orders ADD COLUMN note TEXT;
SELECT 'OBS ', 'E3.a ADD COLUMN with triggers present', 'columns=' || names, 'triggers=' || n FROM cols, trig;
INSERT INTO orders (id, customer, total, note) VALUES (3, 'initech', 1.0, 'hi');
SELECT 'OBS ', 'E3.a after ADD COLUMN, old triggers still pass only the old columns', 'log=' || (SELECT group_concat(op || '(' || args || ')', ' ') FROM log);

-- b. RENAME COLUMN with the triggers present.
.read setup_orders.sql
ALTER TABLE orders RENAME COLUMN customer TO client;
SELECT 'OBS ', 'E3.b RENAME COLUMN with triggers present', 'columns=' || names,
       'trigger bodies rewritten to client: ' || (instr(body, 'NEW.client') > 0 AND instr(body, 'customer') = 0) FROM cols, trig;
INSERT INTO orders VALUES (3, 'initech', 1.0);
SELECT 'OBS ', 'E3.b insert after rename still fires', 'log=' || (SELECT group_concat(op || '(' || args || ')', ' ') FROM log);

-- b2. RENAME COLUMN with PRAGMA legacy_alter_table = ON (a host setting).
.read setup_orders.sql
PRAGMA legacy_alter_table = ON;
ALTER TABLE orders RENAME COLUMN customer TO client;
SELECT 'OBS ', 'E3.b2 RENAME COLUMN with legacy_alter_table = ON', 'columns=' || names,
       'trigger bodies rewritten to client: ' || (instr(body, 'NEW.client') > 0 AND instr(body, 'customer') = 0) FROM cols, trig;
INSERT INTO orders VALUES (3, 'initech', 1.0);
SELECT 'OBS ', 'E3.b2 insert after legacy rename', 'log=' || coalesce((SELECT group_concat(op || '(' || args || ')', ' ') FROM log), 'none'),
       'rows=' || (SELECT count(*) FROM orders);
PRAGMA legacy_alter_table = OFF;

-- c. DROP COLUMN that a trigger references, triggers present.
--    Plan: "SQLite refuses to drop a column that a trigger still references."
.read setup_orders.sql
ALTER TABLE orders DROP COLUMN total;
SELECT CASE WHEN names = 'id,customer,total' AND n = 3 THEN 'ok  ' ELSE 'DIFF' END,
       'E3.c DROP COLUMN referenced by a trigger is refused, nothing changed', 'columns=' || names, 'triggers=' || n FROM cols, trig;

-- d. The plan's step order, in one transaction: check, drop triggers, ALTER,
--    (update _immu_columns, catalog entries: not modelled), recreate triggers.
.read setup_orders.sql
BEGIN;
DROP TRIGGER _immu_ai_orders; DROP TRIGGER _immu_au_orders; DROP TRIGGER _immu_ad_orders;
ALTER TABLE orders DROP COLUMN total;
CREATE TRIGGER _immu_ai_orders AFTER INSERT ON orders BEGIN
  INSERT INTO log (op, args) VALUES ('ins', concat_ws(',', NEW.id, NEW.customer)); END;
CREATE TRIGGER _immu_au_orders AFTER UPDATE ON orders BEGIN
  SELECT RAISE(ABORT, 'immu: primary key change not supported') WHERE OLD.id IS NOT NEW.id;
  INSERT INTO log (op, args) VALUES ('upd', concat_ws(',', NEW.id, NEW.customer)); END;
CREATE TRIGGER _immu_ad_orders AFTER DELETE ON orders BEGIN
  INSERT INTO log (op, args) VALUES ('del', OLD.id); END;
COMMIT;
INSERT INTO orders VALUES (3, 'initech');
SELECT CASE WHEN names = 'id,customer' AND n = 3 AND (SELECT group_concat(op || '(' || args || ')', ' ') FROM log) = 'ins(3,initech)'
       THEN 'ok  ' ELSE 'DIFF' END,
       'E3.d plan step order: DROP COLUMN succeeds, recreated triggers fire', 'columns=' || names, 'triggers=' || n,
       'log=' || (SELECT group_concat(op || '(' || args || ')', ' ') FROM log),
       'rows=' || (SELECT group_concat(id || ':' || customer, ' ') FROM orders) FROM cols, trig;

-- e. Same order with RENAME and ADD COLUMN (nullable, no default).
.read setup_orders.sql
BEGIN;
DROP TRIGGER _immu_ai_orders; DROP TRIGGER _immu_au_orders; DROP TRIGGER _immu_ad_orders;
ALTER TABLE orders RENAME COLUMN customer TO client;
ALTER TABLE orders ADD COLUMN note TEXT;
CREATE TRIGGER _immu_ai_orders AFTER INSERT ON orders BEGIN
  INSERT INTO log (op, args) VALUES ('ins', concat_ws(',', NEW.id, NEW.client, NEW.total, NEW.note)); END;
COMMIT;
INSERT INTO orders VALUES (3, 'initech', 1.0, 'hi');
SELECT CASE WHEN names = 'id,client,total,note' AND (SELECT group_concat(args) FROM log) = '3,initech,1.0,hi'
       AND (SELECT count(*) FROM orders WHERE note IS NULL) = 2 THEN 'ok  ' ELSE 'DIFF' END,
       'E3.e plan step order: RENAME and ADD COLUMN, existing rows read NULL', 'columns=' || names,
       'log=' || (SELECT group_concat(op || '(' || args || ')', ' ') FROM log) FROM cols;

-- f. A failing step rolls back every step (plan: "one transaction").
.read setup_orders.sql
BEGIN;
DROP TRIGGER _immu_ai_orders; DROP TRIGGER _immu_au_orders; DROP TRIGGER _immu_ad_orders;
ALTER TABLE orders DROP COLUMN id;
ROLLBACK;
SELECT CASE WHEN names = 'id,customer,total' AND n = 3 THEN 'ok  ' ELSE 'DIFF' END,
       'E3.f DROP COLUMN of the primary key fails; ROLLBACK restores the triggers', 'columns=' || names, 'triggers=' || n FROM cols, trig;

-- g. DROP COLUMN restrictions the plan defers to SQLite ("whatever else SQLite requires").
DROP TABLE IF EXISTS r;
CREATE TABLE r (id INTEGER PRIMARY KEY, u TEXT UNIQUE, i TEXT, plain TEXT) STRICT;
CREATE INDEX r_i ON r (i);
ALTER TABLE r DROP COLUMN u;
ALTER TABLE r DROP COLUMN i;
ALTER TABLE r DROP COLUMN plain;
SELECT 'OBS ', 'E3.g DROP COLUMN on UNIQUE, indexed, plain', 'columns left=' || (SELECT group_concat(name, ',') FROM pragma_table_info('r'));
