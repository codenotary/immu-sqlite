-- SPDX-License-Identifier: AGPL-3.0-only
-- Gate E1: REPLACE conflict resolution with the plan's generated triggers.
-- Generated once from the plan's claims; each line prints ok or DIFF,
-- then the label, the rows and the trigger log observed.
-- Expected values: docs/plan.md, 'REPLACE conflicts' table; primary-key
-- collisions (a, d, f) follow the same documented SQLite rule.
.headers off
.mode list
.bail off
.read state.sql

-- ===== versioned, recursive_triggers OFF =====
PRAGMA recursive_triggers = OFF;
.read setup_versioned.sql
INSERT OR REPLACE INTO u VALUES (1, 'z');
SELECT CASE WHEN urows = '1:z 3:c' AND log = 'ins:1' THEN 'ok  ' ELSE 'DIFF' END, 'E1.versioned.rt_off.a INSERT OR REPLACE colliding on the primary key', 'rows=' || urows, 'log=' || log, 'want rows=1:z 3:c log=ins:1' FROM st;
.read setup_versioned.sql
INSERT OR REPLACE INTO u VALUES (2, 'a');
SELECT CASE WHEN urows = '2:a 3:c' AND log = 'ins:2' THEN 'ok  ' ELSE 'DIFF' END, 'E1.versioned.rt_off.b INSERT OR REPLACE colliding on email (UNIQUE)', 'rows=' || urows, 'log=' || log, 'want rows=2:a 3:c log=ins:2' FROM st;
.read setup_versioned.sql
UPDATE OR REPLACE u SET email = 'a' WHERE id = 3;
SELECT CASE WHEN urows = '3:a' AND log = 'upd:3' THEN 'ok  ' ELSE 'DIFF' END, 'E1.versioned.rt_off.c UPDATE OR REPLACE colliding on email', 'rows=' || urows, 'log=' || log, 'want rows=3:a log=upd:3' FROM st;
.read setup_versioned.sql
UPDATE OR REPLACE u SET id = 1 WHERE id = 3;
SELECT CASE WHEN urows = '1:a 3:c' AND log = '' THEN 'ok  ' ELSE 'DIFF' END, 'E1.versioned.rt_off.d UPDATE OR REPLACE colliding on the primary key', 'rows=' || urows, 'log=' || log, 'want rows=1:a 3:c log=' FROM st;
.read setup_versioned.sql
INSERT INTO u2 VALUES (2, 'a');
SELECT CASE WHEN u2rows = '2:a 3:c' AND log = 'ins:2' THEN 'ok  ' ELSE 'DIFF' END, 'E1.versioned.rt_off.e table-level ON CONFLICT REPLACE, plain INSERT colliding on email', 'rows=' || u2rows, 'log=' || log, 'want rows=2:a 3:c log=ins:2' FROM st;
.read setup_versioned.sql
INSERT INTO u2 VALUES (1, 'z');
SELECT CASE WHEN u2rows = '1:z 3:c' AND log = 'ins:1' THEN 'ok  ' ELSE 'DIFF' END, 'E1.versioned.rt_off.f table-level ON CONFLICT REPLACE, plain INSERT colliding on the primary key', 'rows=' || u2rows, 'log=' || log, 'want rows=1:z 3:c log=ins:1' FROM st;

-- ===== versioned, recursive_triggers ON =====
PRAGMA recursive_triggers = ON;
.read setup_versioned.sql
INSERT OR REPLACE INTO u VALUES (1, 'z');
SELECT CASE WHEN urows = '1:z 3:c' AND log = 'del:1 ins:1' THEN 'ok  ' ELSE 'DIFF' END, 'E1.versioned.rt_on.a INSERT OR REPLACE colliding on the primary key', 'rows=' || urows, 'log=' || log, 'want rows=1:z 3:c log=del:1 ins:1' FROM st;
.read setup_versioned.sql
INSERT OR REPLACE INTO u VALUES (2, 'a');
SELECT CASE WHEN urows = '2:a 3:c' AND log = 'del:1 ins:2' THEN 'ok  ' ELSE 'DIFF' END, 'E1.versioned.rt_on.b INSERT OR REPLACE colliding on email (UNIQUE)', 'rows=' || urows, 'log=' || log, 'want rows=2:a 3:c log=del:1 ins:2' FROM st;
.read setup_versioned.sql
UPDATE OR REPLACE u SET email = 'a' WHERE id = 3;
SELECT CASE WHEN urows = '3:a' AND log = 'del:1 upd:3' THEN 'ok  ' ELSE 'DIFF' END, 'E1.versioned.rt_on.c UPDATE OR REPLACE colliding on email', 'rows=' || urows, 'log=' || log, 'want rows=3:a log=del:1 upd:3' FROM st;
.read setup_versioned.sql
UPDATE OR REPLACE u SET id = 1 WHERE id = 3;
SELECT CASE WHEN urows = '1:a 3:c' AND log = '' THEN 'ok  ' ELSE 'DIFF' END, 'E1.versioned.rt_on.d UPDATE OR REPLACE colliding on the primary key', 'rows=' || urows, 'log=' || log, 'want rows=1:a 3:c log=' FROM st;
.read setup_versioned.sql
INSERT INTO u2 VALUES (2, 'a');
SELECT CASE WHEN u2rows = '2:a 3:c' AND log = 'del:1 ins:2' THEN 'ok  ' ELSE 'DIFF' END, 'E1.versioned.rt_on.e table-level ON CONFLICT REPLACE, plain INSERT colliding on email', 'rows=' || u2rows, 'log=' || log, 'want rows=2:a 3:c log=del:1 ins:2' FROM st;
.read setup_versioned.sql
INSERT INTO u2 VALUES (1, 'z');
SELECT CASE WHEN u2rows = '1:z 3:c' AND log = 'del:1 ins:1' THEN 'ok  ' ELSE 'DIFF' END, 'E1.versioned.rt_on.f table-level ON CONFLICT REPLACE, plain INSERT colliding on the primary key', 'rows=' || u2rows, 'log=' || log, 'want rows=1:z 3:c log=del:1 ins:1' FROM st;

-- ===== append_only, recursive_triggers OFF =====
PRAGMA recursive_triggers = OFF;
.read setup_append_only.sql
INSERT OR REPLACE INTO u VALUES (1, 'z');
SELECT CASE WHEN urows = '1:z 3:c' AND log = 'ins:1' THEN 'ok  ' ELSE 'DIFF' END, 'E1.append_only.rt_off.a INSERT OR REPLACE colliding on the primary key', 'rows=' || urows, 'log=' || log, 'want rows=1:z 3:c log=ins:1' FROM st;
.read setup_append_only.sql
INSERT OR REPLACE INTO u VALUES (2, 'a');
SELECT CASE WHEN urows = '2:a 3:c' AND log = 'ins:2' THEN 'ok  ' ELSE 'DIFF' END, 'E1.append_only.rt_off.b INSERT OR REPLACE colliding on email (UNIQUE)', 'rows=' || urows, 'log=' || log, 'want rows=2:a 3:c log=ins:2' FROM st;
.read setup_append_only.sql
UPDATE OR REPLACE u SET email = 'a' WHERE id = 3;
SELECT CASE WHEN urows = '1:a 3:c' AND log = '' THEN 'ok  ' ELSE 'DIFF' END, 'E1.append_only.rt_off.c UPDATE OR REPLACE colliding on email', 'rows=' || urows, 'log=' || log, 'want rows=1:a 3:c log=' FROM st;
.read setup_append_only.sql
UPDATE OR REPLACE u SET id = 1 WHERE id = 3;
SELECT CASE WHEN urows = '1:a 3:c' AND log = '' THEN 'ok  ' ELSE 'DIFF' END, 'E1.append_only.rt_off.d UPDATE OR REPLACE colliding on the primary key', 'rows=' || urows, 'log=' || log, 'want rows=1:a 3:c log=' FROM st;
.read setup_append_only.sql
INSERT INTO u2 VALUES (2, 'a');
SELECT CASE WHEN u2rows = '2:a 3:c' AND log = 'ins:2' THEN 'ok  ' ELSE 'DIFF' END, 'E1.append_only.rt_off.e table-level ON CONFLICT REPLACE, plain INSERT colliding on email', 'rows=' || u2rows, 'log=' || log, 'want rows=2:a 3:c log=ins:2' FROM st;
.read setup_append_only.sql
INSERT INTO u2 VALUES (1, 'z');
SELECT CASE WHEN u2rows = '1:z 3:c' AND log = 'ins:1' THEN 'ok  ' ELSE 'DIFF' END, 'E1.append_only.rt_off.f table-level ON CONFLICT REPLACE, plain INSERT colliding on the primary key', 'rows=' || u2rows, 'log=' || log, 'want rows=1:z 3:c log=ins:1' FROM st;

-- ===== append_only, recursive_triggers ON =====
PRAGMA recursive_triggers = ON;
.read setup_append_only.sql
INSERT OR REPLACE INTO u VALUES (1, 'z');
SELECT CASE WHEN urows = '1:a 3:c' AND log = '' THEN 'ok  ' ELSE 'DIFF' END, 'E1.append_only.rt_on.a INSERT OR REPLACE colliding on the primary key', 'rows=' || urows, 'log=' || log, 'want rows=1:a 3:c log=' FROM st;
.read setup_append_only.sql
INSERT OR REPLACE INTO u VALUES (2, 'a');
SELECT CASE WHEN urows = '1:a 3:c' AND log = '' THEN 'ok  ' ELSE 'DIFF' END, 'E1.append_only.rt_on.b INSERT OR REPLACE colliding on email (UNIQUE)', 'rows=' || urows, 'log=' || log, 'want rows=1:a 3:c log=' FROM st;
.read setup_append_only.sql
UPDATE OR REPLACE u SET email = 'a' WHERE id = 3;
SELECT CASE WHEN urows = '1:a 3:c' AND log = '' THEN 'ok  ' ELSE 'DIFF' END, 'E1.append_only.rt_on.c UPDATE OR REPLACE colliding on email', 'rows=' || urows, 'log=' || log, 'want rows=1:a 3:c log=' FROM st;
.read setup_append_only.sql
UPDATE OR REPLACE u SET id = 1 WHERE id = 3;
SELECT CASE WHEN urows = '1:a 3:c' AND log = '' THEN 'ok  ' ELSE 'DIFF' END, 'E1.append_only.rt_on.d UPDATE OR REPLACE colliding on the primary key', 'rows=' || urows, 'log=' || log, 'want rows=1:a 3:c log=' FROM st;
.read setup_append_only.sql
INSERT INTO u2 VALUES (2, 'a');
SELECT CASE WHEN u2rows = '1:a 3:c' AND log = '' THEN 'ok  ' ELSE 'DIFF' END, 'E1.append_only.rt_on.e table-level ON CONFLICT REPLACE, plain INSERT colliding on email', 'rows=' || u2rows, 'log=' || log, 'want rows=1:a 3:c log=' FROM st;
.read setup_append_only.sql
INSERT INTO u2 VALUES (1, 'z');
SELECT CASE WHEN u2rows = '1:a 3:c' AND log = '' THEN 'ok  ' ELSE 'DIFF' END, 'E1.append_only.rt_on.f table-level ON CONFLICT REPLACE, plain INSERT colliding on the primary key', 'rows=' || u2rows, 'log=' || log, 'want rows=1:a 3:c log=' FROM st;

