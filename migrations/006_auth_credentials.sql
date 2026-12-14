-- Hub 可信入口的身份和凭证摘要。只创建表，不从旧配置导入或生成令牌。
PRAGMA foreign_keys = ON;
BEGIN IMMEDIATE;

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

COMMIT;
