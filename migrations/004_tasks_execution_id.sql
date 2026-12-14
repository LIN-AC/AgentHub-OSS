-- tasks 增加当前执行代次。抢占时写入，结算和释放会话时按它核对，拦下迟到的旧回报。
-- 纯追加列：已有行保持 NULL，不改动任何现有数据。
ALTER TABLE tasks ADD COLUMN execution_id INTEGER;
