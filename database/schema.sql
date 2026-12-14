-- Agent Hub: schema-only initialization for a new SQLite database.
-- No task, agent, session, or other application data is included.
PRAGMA foreign_keys = ON;
BEGIN TRANSACTION;
CREATE TABLE "agents" (
	"agent_id"	INTEGER COLLATE BINARY,
	"name"	TEXT,
	"platform"	TEXT,
	"invoke_type"	TEXT,
	"endpoint"	TEXT,
	"capabilities"	TEXT,
	"enabled"	INTEGER,
	PRIMARY KEY("agent_id")
);
-- 记录执行已结束、但主表未能结算的那一次执行。
-- 只保留识别同一次执行所需的键，不复制 tasks 的业务约束，也不保存输出正文。
-- outcome 为 1 表示 CLI 调用成功，0 表示失败。
CREATE TABLE "task_runs" (
	"task_id"	INTEGER NOT NULL,
	"execution_id"	INTEGER NOT NULL,
	"outcome"	INTEGER NOT NULL,
	PRIMARY KEY("task_id", "execution_id")
);
CREATE TABLE "knowledge" (
	"id"	INTEGER,
	"category"	TEXT NOT NULL,
	"title"	TEXT NOT NULL,
	"content"	TEXT NOT NULL,
	"status"	INTEGER NOT NULL,
	"evidence_ref"	TEXT,
	"source_task_id"	INTEGER,
	"created_by"	INTEGER,
	"approved_by"	INTEGER,
	"supersedes_id"	INTEGER,
	"created_at"	TEXT,
	"updated_at"	TEXT,
	PRIMARY KEY("id" AUTOINCREMENT),
	FOREIGN KEY("approved_by") REFERENCES "agents"("agent_id"),
	FOREIGN KEY("created_by") REFERENCES "agents"("agent_id"),
	FOREIGN KEY("source_task_id") REFERENCES "tasks"("task_id")
);
CREATE TABLE "task_events" (
	"id"	INTEGER,
	PRIMARY KEY("id")
);
CREATE TABLE "outbox" (
	"id"	INTEGER,
	PRIMARY KEY("id")
);
CREATE TABLE "artifacts" (
	"id"	INTEGER,
	PRIMARY KEY("id")
);
CREATE TABLE "tasks" (
	"task_id"	INTEGER COLLATE BINARY,
	"title"	TEXT NOT NULL,
	"instruction"	TEXT NOT NULL,
	"created_by" INTEGER,
	"assigned_to" INTEGER,
	"task_status" INTEGER NOT NULL,
	"priority"	INTEGER,
	"parent_task_id"	INTEGER,
	"input_json"	TEXT NOT NULL,
	"result_summary"	TEXT,
	"error_summary"	TEXT, agent_session TEXT,
	"created_at" INTEGER NOT NULL,
	"updated_at" INTEGER,
	"finished_at" INTEGER, agent_session_id INTEGER REFERENCES agent_sessions(session_id),
	-- 当前执行代次。抢占时写入，结算和释放会话时按它核对，拦下迟到的旧回报。
	"execution_id" INTEGER,
	PRIMARY KEY("task_id" AUTOINCREMENT),
	FOREIGN KEY("assigned_to") REFERENCES "agents"("agent_id"),
	FOREIGN KEY("created_by") REFERENCES "agents"("agent_id"),
	FOREIGN KEY("parent_task_id") REFERENCES "tasks"("task_id") ON DELETE RESTRICT
);
CREATE TABLE task_dependencies (
    task_id INTEGER NOT NULL REFERENCES tasks(task_id) ON DELETE RESTRICT,
    prerequisite_task_id INTEGER NOT NULL REFERENCES tasks(task_id) ON DELETE RESTRICT,
    PRIMARY KEY (task_id, prerequisite_task_id),
    CHECK (task_id <> prerequisite_task_id)
);
CREATE INDEX task_dependencies_by_prerequisite ON task_dependencies(prerequisite_task_id, task_id);
-- DAG 提交须由管理员离线启用。
CREATE TABLE hub_dag_settings (
    id INTEGER PRIMARY KEY CHECK (id = 1),
    submit_enabled INTEGER NOT NULL DEFAULT 0
        CHECK (typeof(submit_enabled) = 'integer' AND submit_enabled IN (0, 1))
);
INSERT INTO hub_dag_settings (id, submit_enabled) VALUES (1, 0);
CREATE TABLE "agent_sessions" (
    session_id INTEGER PRIMARY KEY AUTOINCREMENT,
    agent_id INTEGER NOT NULL REFERENCES agents(agent_id),
    external_session_id TEXT NOT NULL,
    workspace TEXT,
    parent_session_id INTEGER REFERENCES "agent_sessions"(session_id),
    created_at INTEGER DEFAULT (CAST(strftime('%s', 'now') AS INTEGER))
        CHECK (typeof(created_at) IN ('integer', 'null')),
    updated_at INTEGER DEFAULT (CAST(strftime('%s', 'now') AS INTEGER))
        CHECK (typeof(updated_at) IN ('integer', 'null')),
    last_used_at INTEGER DEFAULT (CAST(strftime('%s', 'now') AS INTEGER))
        CHECK (typeof(last_used_at) IN ('integer', 'null'))
);
-- Hub 可信入口的身份和凭证摘要。
CREATE TABLE auth_principals (
    principal_id INTEGER PRIMARY KEY CHECK (principal_id > 0),
    role TEXT NOT NULL CHECK (typeof(role) = 'text' AND role IN ('admin', 'task_reader')),
    disabled INTEGER NOT NULL DEFAULT 0 CHECK (typeof(disabled) = 'integer' AND disabled IN (0, 1))
);
CREATE TABLE auth_credentials (
    credential_id INTEGER PRIMARY KEY CHECK (credential_id > 0),
    principal_id INTEGER NOT NULL REFERENCES auth_principals(principal_id) ON DELETE RESTRICT
        CHECK (typeof(principal_id) = 'integer'),
    token_sha256 BLOB NOT NULL UNIQUE CHECK (typeof(token_sha256) = 'blob' AND length(token_sha256) = 32),
    created_at INTEGER NOT NULL CHECK (typeof(created_at) = 'integer' AND created_at >= 0),
    expires_at INTEGER CHECK (expires_at IS NULL OR (typeof(expires_at) = 'integer' AND expires_at > created_at)),
    revoked_at INTEGER CHECK (revoked_at IS NULL OR (typeof(revoked_at) = 'integer' AND revoked_at >= created_at))
);
-- 幂等键按认证身份隔离；已接收批次的回执与任务、依赖边同时提交。
CREATE TABLE hub_dag_idempotency (
    id INTEGER PRIMARY KEY CHECK (id = 1),
    database_id TEXT NOT NULL
        CHECK (typeof(database_id) = 'text' AND length(database_id) = 32
               AND database_id NOT GLOB '*[^0-9a-f]*')
);
INSERT INTO hub_dag_idempotency (id, database_id) VALUES (1, lower(hex(randomblob(16))));

CREATE TABLE task_dag_receipts (
    principal_id INTEGER NOT NULL REFERENCES auth_principals(principal_id) ON DELETE RESTRICT,
    idempotency_key TEXT COLLATE BINARY NOT NULL
        CHECK (typeof(idempotency_key) = 'text' AND length(CAST(idempotency_key AS BLOB)) BETWEEN 1 AND 128),
    fingerprint TEXT NOT NULL
        CHECK (typeof(fingerprint) = 'text' AND length(fingerprint) = 64
               AND fingerprint NOT GLOB '*[^0-9a-f]*'),
    PRIMARY KEY (principal_id, idempotency_key)
);

CREATE TABLE task_dag_receipt_tasks (
    principal_id INTEGER NOT NULL,
    idempotency_key TEXT NOT NULL,
    position INTEGER NOT NULL CHECK (typeof(position) = 'integer' AND position >= 0),
    task_id INTEGER NOT NULL UNIQUE REFERENCES tasks(task_id) ON DELETE RESTRICT,
    PRIMARY KEY (principal_id, idempotency_key, position),
    FOREIGN KEY (principal_id, idempotency_key)
        REFERENCES task_dag_receipts(principal_id, idempotency_key) ON DELETE RESTRICT
);
COMMIT;
