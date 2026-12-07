-- SPDX-License-Identifier: AGPL-3.0-only
-- Temp view summarising rows of u and u2 and the trigger log.
DROP VIEW IF EXISTS temp.st;
CREATE TEMP VIEW st AS SELECT
  (SELECT coalesce(group_concat(id || ':' || email, ' '), '') FROM (SELECT * FROM u ORDER BY id)) AS urows,
  (SELECT coalesce(group_concat(id || ':' || email, ' '), '') FROM (SELECT * FROM u2 ORDER BY id)) AS u2rows,
  (SELECT coalesce(group_concat(op || ':' || id, ' '), '') FROM (SELECT * FROM log ORDER BY seq)) AS log;
