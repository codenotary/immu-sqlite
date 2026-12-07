-- SPDX-License-Identifier: AGPL-3.0-only
-- Fresh table u(id PK, email UNIQUE) with the plan's versioned triggers.
-- immu_record() is replaced by an insert into log, so we see which triggers fire.
DROP TABLE IF EXISTS u; DROP TABLE IF EXISTS u2; DROP TABLE IF EXISTS log;
CREATE TABLE log (seq INTEGER PRIMARY KEY, op TEXT, id INT);
CREATE TABLE u (id INTEGER PRIMARY KEY, email TEXT UNIQUE) STRICT;
CREATE TRIGGER u_ai AFTER INSERT ON u BEGIN INSERT INTO log (op, id) VALUES ('ins', NEW.id); END;
CREATE TRIGGER u_au AFTER UPDATE ON u BEGIN
  SELECT RAISE(ABORT, 'immu: primary key change not supported') WHERE OLD.id IS NOT NEW.id;
  INSERT INTO log (op, id) VALUES ('upd', NEW.id); END;
CREATE TRIGGER u_ad AFTER DELETE ON u BEGIN INSERT INTO log (op, id) VALUES ('del', OLD.id); END;
-- Same, with conflict clauses in the table definition.
CREATE TABLE u2 (id INTEGER PRIMARY KEY ON CONFLICT REPLACE, email TEXT UNIQUE ON CONFLICT REPLACE) STRICT;
CREATE TRIGGER u2_ai AFTER INSERT ON u2 BEGIN INSERT INTO log (op, id) VALUES ('ins', NEW.id); END;
CREATE TRIGGER u2_au AFTER UPDATE ON u2 BEGIN
  SELECT RAISE(ABORT, 'immu: primary key change not supported') WHERE OLD.id IS NOT NEW.id;
  INSERT INTO log (op, id) VALUES ('upd', NEW.id); END;
CREATE TRIGGER u2_ad AFTER DELETE ON u2 BEGIN INSERT INTO log (op, id) VALUES ('del', OLD.id); END;
INSERT INTO u VALUES (1, 'a'), (3, 'c');
INSERT INTO u2 VALUES (1, 'a'), (3, 'c');
DELETE FROM log;
