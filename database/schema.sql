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
CREATE TABLE "task_runs" (
	"task_id"	INTEGER,
	PRIMARY KEY("task_id")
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
	PRIMARY KEY("task_id" AUTOINCREMENT),
	FOREIGN KEY("assigned_to") REFERENCES "agents"("agent_id"),
	FOREIGN KEY("created_by") REFERENCES "agents"("agent_id"),
	FOREIGN KEY("parent_task_id") REFERENCES "tasks"("task_id") ON DELETE RESTRICT
);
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
COMMIT;
