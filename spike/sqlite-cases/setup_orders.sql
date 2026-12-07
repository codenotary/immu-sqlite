-- SPDX-License-Identifier: AGPL-3.0-only
-- Fresh orders table (the plan's example) with versioned triggers that log
-- every column they pass to immu_record(), so we can see what a trigger sends.
DROP TABLE IF EXISTS orders; DROP TABLE IF EXISTS log;
CREATE TABLE log (seq INTEGER PRIMARY KEY, op TEXT, args TEXT);
CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, total REAL) STRICT;
CREATE TRIGGER _immu_ai_orders AFTER INSERT ON orders BEGIN
  INSERT INTO log (op, args) VALUES ('ins', concat_ws(',', NEW.id, NEW.customer, NEW.total)); END;
CREATE TRIGGER _immu_au_orders AFTER UPDATE ON orders BEGIN
  SELECT RAISE(ABORT, 'immu: primary key change not supported') WHERE OLD.id IS NOT NEW.id;
  INSERT INTO log (op, args) VALUES ('upd', concat_ws(',', NEW.id, NEW.customer, NEW.total)); END;
CREATE TRIGGER _immu_ad_orders AFTER DELETE ON orders BEGIN
  INSERT INTO log (op, args) VALUES ('del', OLD.id); END;
INSERT INTO orders VALUES (1, 'acme', 120.0), (2, 'globex', NULL);
DELETE FROM log;
