-- task_runs 改为记录执行已结束但主表未能结算的那一次执行。
-- 只保留识别同一次执行所需的键：task_id + execution_id，外加 CLI 调用结果。
-- 不复制 tasks 的业务约束，也不保存输出正文。outcome 为 1 表示 CLI 调用成功，0 表示失败。
PRAGMA foreign_keys = OFF;
BEGIN IMMEDIATE;

-- 已经迁移过的库不能再重建，否则会覆盖真实记录。
-- 旧占位表只有 task_id 一列；列数不是 1 时让整段回滚，task_runs 保持原样。
CREATE TEMP TABLE task_runs_migration_guard (columns INTEGER CHECK (columns = 1));
INSERT OR ROLLBACK INTO task_runs_migration_guard (columns)
SELECT COUNT(*) FROM pragma_table_info('task_runs');

-- 旧占位表没有 execution_id，无法识别执行，它的行不当成执行记录迁移。
DROP TABLE task_runs;
CREATE TABLE task_runs (
    task_id      INTEGER NOT NULL,
    execution_id INTEGER NOT NULL,
    outcome      INTEGER NOT NULL,
    PRIMARY KEY (task_id, execution_id)
);

COMMIT;
PRAGMA foreign_keys = ON;
