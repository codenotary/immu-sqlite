-- SPDX-License-Identifier: AGPL-3.0-only
-- br-shaped write transactions (statement shapes taken from
-- beads_rust src/storage/sqlite.rs: mutate(), create_issue, update_issue,
-- close, add_dependency, add_label, add_comment). br runs every mutation as
-- PRAGMA foreign_keys = OFF; BEGIN IMMEDIATE; ...; COMMIT.
-- "expect" is the growth of the immudb head after the block.
-- tx: create tr-1 (issues + events + dirty_issues) expect=1
PRAGMA foreign_keys = OFF;
BEGIN IMMEDIATE;
SELECT 1 FROM issues WHERE id = 'tr-1' LIMIT 1;
INSERT INTO issues (id, content_hash, title, description, status, priority, issue_type, created_at, created_by, updated_at, source_repo)
  VALUES ('tr-1', 'h1', 'Ledger the tracker', 'first issue', 'open', 1, 'task', '2026-11-17T10:00:00+00:00', 'trial', '2026-11-17T10:00:00+00:00', '.');
INSERT INTO events (issue_id, event_type, actor, old_value, new_value, comment, created_at) VALUES ('tr-1', 'created', 'trial', NULL, NULL, NULL, '2026-11-17T10:00:00+00:00');
DELETE FROM dirty_issues WHERE issue_id = 'tr-1';
INSERT INTO dirty_issues (issue_id, marked_at) VALUES ('tr-1', '2026-11-17T10:00:00+00:00');
COMMIT;
-- tx: create tr-2 expect=1
BEGIN IMMEDIATE;
INSERT INTO issues (id, content_hash, title, status, priority, issue_type, created_at, updated_at)
  VALUES ('tr-2', 'h2', 'Blocked follow-up', 'open', 2, 'feature', '2026-11-17T10:01:00+00:00', '2026-11-17T10:01:00+00:00');
INSERT INTO events (issue_id, event_type, actor, created_at) VALUES ('tr-2', 'created', 'trial', '2026-11-17T10:01:00+00:00');
DELETE FROM dirty_issues WHERE issue_id = 'tr-2';
INSERT INTO dirty_issues (issue_id, marked_at) VALUES ('tr-2', '2026-11-17T10:01:00+00:00');
COMMIT;
-- tx: dependency tr-2 blocked by tr-1 expect=1
BEGIN IMMEDIATE;
INSERT INTO dependencies (issue_id, depends_on_id, type, created_at, created_by, metadata, thread_id)
  VALUES ('tr-2', 'tr-1', 'blocks', '2026-11-17T10:02:00+00:00', 'trial', '{}', '');
INSERT INTO events (issue_id, event_type, actor, new_value, created_at) VALUES ('tr-2', 'dependency_added', 'trial', 'tr-1', '2026-11-17T10:02:00+00:00');
COMMIT;
-- tx: label + comment expect=1
BEGIN IMMEDIATE;
INSERT INTO labels (issue_id, label) VALUES ('tr-1', 'ledger');
INSERT INTO labels (issue_id, label) VALUES ('tr-1', 'trial');
INSERT INTO comments (issue_id, author, text, created_at) VALUES ('tr-1', 'trial', 'Starting on this.', '2026-11-17T10:03:00+00:00');
INSERT INTO events (issue_id, event_type, actor, created_at) VALUES ('tr-1', 'commented', 'trial', '2026-11-17T10:03:00+00:00');
COMMIT;
-- tx: claim tr-1 (status in_progress, same row updated twice in one tx) expect=1
BEGIN IMMEDIATE;
UPDATE issues SET status = 'in_progress', assignee = 'trial', updated_at = '2026-11-17T10:04:00+00:00' WHERE id = 'tr-1';
UPDATE issues SET content_hash = 'h1b' WHERE id = 'tr-1';
INSERT INTO events (issue_id, event_type, actor, old_value, new_value, created_at) VALUES ('tr-1', 'status_changed', 'trial', 'open', 'in_progress', '2026-11-17T10:04:00+00:00');
COMMIT;
-- tx: rolled-back update leaves no ledger tx expect=0
BEGIN IMMEDIATE;
UPDATE issues SET title = 'never committed' WHERE id = 'tr-2';
ROLLBACK;
-- tx: write only to a table that is not ledgered (dirty_issues) expect=0
BEGIN IMMEDIATE;
DELETE FROM dirty_issues WHERE issue_id = 'tr-1';
COMMIT;
-- tx: savepoint rolled back inside a committed tx expect=1
BEGIN IMMEDIATE;
SAVEPOINT s1;
INSERT INTO labels (issue_id, label) VALUES ('tr-2', 'discarded');
ROLLBACK TO s1;
RELEASE s1;
INSERT INTO labels (issue_id, label) VALUES ('tr-2', 'kept');
COMMIT;
-- tx: close tr-1 expect=1
BEGIN IMMEDIATE;
UPDATE issues SET status = 'closed', closed_at = '2026-11-17T10:05:00+00:00', close_reason = 'done', updated_at = '2026-11-17T10:05:00+00:00' WHERE id = 'tr-1';
INSERT INTO events (issue_id, event_type, actor, old_value, new_value, created_at) VALUES ('tr-1', 'closed', 'trial', 'in_progress', 'closed', '2026-11-17T10:05:00+00:00');
DELETE FROM dependencies WHERE depends_on_id = 'tr-1' AND issue_id = 'tr-2';
COMMIT;
-- tx: br's label replace pattern (DELETE + INSERT of the same key) expect=1
BEGIN IMMEDIATE;
DELETE FROM labels WHERE issue_id = 'tr-1' AND label = 'trial';
INSERT INTO labels (issue_id, label) VALUES ('tr-1', 'trial');
COMMIT;
-- tx: autocommit single statement expect=1
UPDATE issues SET priority = 0 WHERE id = 'tr-2';
-- tx: CHECK constraint failure (closed without closed_at) aborts, no ledger tx expect=0
BEGIN IMMEDIATE;
UPDATE issues SET status = 'closed' WHERE id = 'tr-2';
COMMIT;
-- tx: issue id longer than max_len is refused by the extension expect=0
INSERT INTO issues (id, title, created_at, updated_at) VALUES ('tr-' || printf('%.200c', 'x'), 'too long', '2026-11-17T10:06:00+00:00', '2026-11-17T10:06:00+00:00');
-- tx: column default CURRENT_TIMESTAMP (created_at omitted) expect=1
INSERT INTO issues (id, title) VALUES ('tr-3', 'defaults only');
-- tx: delete tr-3 with foreign_keys ON: cascade fires child triggers expect=1
PRAGMA foreign_keys = ON;
BEGIN IMMEDIATE;
INSERT INTO labels (issue_id, label) VALUES ('tr-3', 'gone');
DELETE FROM issues WHERE id = 'tr-3';
COMMIT;
PRAGMA foreign_keys = OFF;
