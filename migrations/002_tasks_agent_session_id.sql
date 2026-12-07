-- 为任务追加本地会话引用，保留已有任务和原有 agent_session 字段。
PRAGMA foreign_keys = ON;
BEGIN IMMEDIATE;
ALTER TABLE tasks ADD COLUMN agent_session_id INTEGER REFERENCES agent_sessions(session_id);
COMMIT;
