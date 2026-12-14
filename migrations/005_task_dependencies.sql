-- 保存尚未满足的显式依赖。已有任务不产生依赖边。
PRAGMA foreign_keys = ON;
BEGIN IMMEDIATE;

CREATE TABLE task_dependencies (
    task_id INTEGER NOT NULL REFERENCES tasks(task_id) ON DELETE RESTRICT,
    prerequisite_task_id INTEGER NOT NULL REFERENCES tasks(task_id) ON DELETE RESTRICT,
    PRIMARY KEY (task_id, prerequisite_task_id),
    CHECK (task_id <> prerequisite_task_id)
);
CREATE INDEX task_dependencies_by_prerequisite ON task_dependencies(prerequisite_task_id, task_id);

COMMIT;
