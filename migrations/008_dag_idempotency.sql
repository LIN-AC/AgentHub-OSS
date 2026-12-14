BEGIN IMMEDIATE;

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
