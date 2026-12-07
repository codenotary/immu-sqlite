-- SPDX-License-Identifier: AGPL-3.0-only
-- One query, rows (k, v), all text. Run on a fresh connection with the
-- extension loaded, after scenario.sql and checks.tsv. tests/wrappers/wrapcheck.c
-- verifies the state and proofs with the C verifier and compares the rest
-- across wrappers. Entries carry no timestamps, so "entries" must be equal in
-- every wrapper; state and proofs differ (the header timestamp) and are each
-- verified on their own. proof_since2 is checked against the trusted state
-- (2, alh_tx2), so its consistency proof is verified too; proof_live and
-- proof_deleted are trust-on-first-use (trusted tx 0), as for a new client.
-- The sqlverify_* rows verify the same proofs in SQL (immu_verify_*), as a
-- wrapper without C would: each is the new trusted state, or 'NULL' (hex()
-- of NULL is ''); the
-- expectation (table id 1, column ids 1-3) is the caller's, pinned here.
SELECT 'sqlite_version' AS k, sqlite_version() AS v
UNION ALL SELECT 'version', json_extract(immu_version(), '$.version')
UNION ALL SELECT 'tx_count', CAST((SELECT count(*) FROM _immu_tx) AS TEXT)
UNION ALL SELECT 'table_id', CAST((SELECT table_id FROM _immu_tables WHERE name = 'orders') AS TEXT)
UNION ALL SELECT 'rows', (SELECT group_concat(id || ':' || customer || ':' || printf('%.1f', total), ',' ORDER BY id) FROM orders)
UNION ALL SELECT 'entries', (SELECT group_concat(tx_id || ':' || hex(key) || ':' || ifnull(hex(md), '') || ':' || hex(value), ',' ORDER BY tx_id, idx) FROM _immu_entries)
UNION ALL SELECT 'audit_rows', CAST((SELECT count(*) FROM immu_audit) AS TEXT)
UNION ALL SELECT 'check_rows', CAST((SELECT count(*) FROM immu_check) AS TEXT)
UNION ALL SELECT 'synchronous', CAST((SELECT synchronous FROM pragma_synchronous) AS TEXT)
UNION ALL SELECT 'journal_mode', (SELECT journal_mode FROM pragma_journal_mode)
UNION ALL SELECT 'state', hex(immu_state())
UNION ALL SELECT 'proof_live', hex(immu_verifiable_sql_get('orders', 1, 0))
UNION ALL SELECT 'proof_deleted', hex(immu_verifiable_sql_get('orders', 2, 0))
UNION ALL SELECT 'alh_tx2', hex(immu_tx_alh(2))
UNION ALL SELECT 'proof_since2', hex(immu_verifiable_sql_get('orders', 1, 2))
UNION ALL SELECT 'sqlverify_live', ifnull(nullif(hex(immu_verify_sql_entry(immu_verifiable_sql_get('orders', 1, 0),
    json_object('db', 'wrappers', 'table_id', 1,
      'key', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 1)),
      'row', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 1),
                        json_object('col_id', 2, 'type', 'VARCHAR', 'value', 'acme'),
                        json_object('col_id', 3, 'type', 'FLOAT', 'value', 130.0))), NULL)), ''), 'NULL')
UNION ALL SELECT 'sqlverify_deleted', ifnull(nullif(hex(immu_verify_sql_entry(immu_verifiable_sql_get('orders', 2, 0),
    json_object('db', 'wrappers', 'table_id', 1, 'deleted', json('true'),
      'key', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 2)),
      'row', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 2),
                        json_object('col_id', 2, 'type', 'VARCHAR', 'value', 'globex'),
                        json_object('col_id', 3, 'type', 'FLOAT', 'value', 7.5))), NULL)), ''), 'NULL')
UNION ALL SELECT 'sqlverify_since2', ifnull(nullif(hex(immu_verify_sql_entry(immu_verifiable_sql_get('orders', 1, 2),
    json_object('db', 'wrappers', 'table_id', 1,
      'key', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 1)),
      'row', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 1),
                        json_object('col_id', 2, 'type', 'VARCHAR', 'value', 'acme'),
                        json_object('col_id', 3, 'type', 'FLOAT', 'value', 130.0))),
    immu_verify_tx(immu_verifiable_tx(2, 0), '{"db": "wrappers", "tx": 2}', NULL))), ''), 'NULL')
UNION ALL SELECT 'sqlverify_wrong', ifnull(nullif(hex(immu_verify_sql_entry(immu_verifiable_sql_get('orders', 1, 0),
    json_object('db', 'wrappers', 'table_id', 1,
      'key', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 1)),
      'row', json_array(json_object('col_id', 1, 'type', 'INTEGER', 'value', 1),
                        json_object('col_id', 2, 'type', 'VARCHAR', 'value', 'acme'),
                        json_object('col_id', 3, 'type', 'FLOAT', 'value', 999.0))), NULL)), ''), 'NULL');
