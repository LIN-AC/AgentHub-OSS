-- 增加默认关闭的 DAG 提交开关。
BEGIN IMMEDIATE;

CREATE TABLE hub_dag_settings (
    id INTEGER PRIMARY KEY CHECK (id = 1),
    submit_enabled INTEGER NOT NULL DEFAULT 0
        CHECK (typeof(submit_enabled) = 'integer' AND submit_enabled IN (0, 1))
);
INSERT INTO hub_dag_settings (id, submit_enabled) VALUES (1, 0);

COMMIT;
