-- 将现有 agent_sessions 的时间列迁移为与 tasks 一致的 Unix 秒。
PRAGMA foreign_keys = OFF;
BEGIN IMMEDIATE;

CREATE TABLE agent_sessions_new (
    session_id INTEGER PRIMARY KEY AUTOINCREMENT,
    agent_id INTEGER NOT NULL REFERENCES agents(agent_id),
    external_session_id TEXT NOT NULL,
    workspace TEXT,
    parent_session_id INTEGER REFERENCES agent_sessions_new(session_id),
    created_at INTEGER DEFAULT (CAST(strftime('%s', 'now') AS INTEGER))
        CHECK (typeof(created_at) IN ('integer', 'null')),
    updated_at INTEGER DEFAULT (CAST(strftime('%s', 'now') AS INTEGER))
        CHECK (typeof(updated_at) IN ('integer', 'null')),
    last_used_at INTEGER DEFAULT (CAST(strftime('%s', 'now') AS INTEGER))
        CHECK (typeof(last_used_at) IN ('integer', 'null'))
);

-- 原样保留 NULL 和整数。不能解析的时间保留原值，触发检查并回滚迁移。
INSERT OR ROLLBACK INTO agent_sessions_new (
    session_id, agent_id, external_session_id, workspace, parent_session_id,
    created_at, updated_at, last_used_at
)
SELECT session_id, agent_id, external_session_id, workspace, parent_session_id,
       CASE WHEN typeof(created_at) = 'text'
            THEN coalesce(CAST(strftime('%s', created_at) AS INTEGER), created_at)
            ELSE created_at END,
       CASE WHEN typeof(updated_at) = 'text'
            THEN coalesce(CAST(strftime('%s', updated_at) AS INTEGER), updated_at)
            ELSE updated_at END,
       CASE WHEN typeof(last_used_at) = 'text'
            THEN coalesce(CAST(strftime('%s', last_used_at) AS INTEGER), last_used_at)
            ELSE last_used_at END
FROM agent_sessions;

-- 会话删除后也保留原表已使用过的最大自增 ID。
UPDATE sqlite_sequence
SET seq = max(seq, coalesce((SELECT seq FROM sqlite_sequence WHERE name = 'agent_sessions'), 0))
WHERE name = 'agent_sessions_new';

CREATE TEMP TABLE agent_sessions_migration_check (valid INTEGER CHECK (valid = 1));
INSERT OR ROLLBACK INTO agent_sessions_migration_check
SELECT NOT EXISTS (
    SELECT 1 FROM sqlite_schema WHERE tbl_name = 'agent_sessions' AND type IN ('index', 'trigger')
);

DROP TABLE agent_sessions;
ALTER TABLE agent_sessions_new RENAME TO agent_sessions;

INSERT OR ROLLBACK INTO agent_sessions_migration_check
SELECT NOT EXISTS (SELECT 1 FROM pragma_foreign_key_check('agent_sessions'));
DROP TABLE agent_sessions_migration_check;

COMMIT;
PRAGMA foreign_keys = ON;
