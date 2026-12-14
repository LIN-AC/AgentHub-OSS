# 凭证与运行限制

## 使用范围

适用于可信的单机调用方。`serve` 监听 `127.0.0.1`，只在确认目标服务正在监听后发送凭证。不要把本机 HTTP 端口直接暴露给公网。Hub 验证入口的 Bearer，不验证入口背后的具体用户；只读凭证也能按 ID 查询全库任务，不能代替按用户隔离。

把令牌文件、数据库、请求、清单与回执保存在 CLI 工作区以外的私有目录，不放进仓库、提示词、共享盘或同步目录。Windows 检查父目录 ACL；Linux 使用 `0700` 目录和 `0600` 令牌文件。

Hub 不会把 `AGENT_HUB_TOKEN` 或 `AGENT_HUB_CALLER_CONFIG` 传给子进程；其余启动环境仍会继承。不要从带有无关密钥的终端启动 CLI。环境过滤不能隔离同一系统账户下的进程。

## 启动服务

从打算交给 CLI 的工作目录运行 `agent_hub[.exe] serve [database-file [port [workers]]]`。建议传入完整的数据库文件路径，路径有空格时用引号括起。端口默认 `8765`，Worker 默认 2 个，可设为 1–32。完整启动命令见 [README](../README.md#3-启动服务)。

| `AGENT_HUB_AUTH_MODE` | 认证来源 | 可用入口 |
| --- | --- | --- |
| `sqlite` | 启动时从所选数据库读取身份和凭证摘要 | REST、`task.get`、启用后的 `task.submitDag`、Windows 消息追加 |
| `legacy` 或未设置 | `AGENT_HUB_TOKEN`，可选 `AGENT_HUB_CALLER_CONFIG` | REST、`task.get`、Windows 消息追加；不能提交 DAG |

显式空值或其他模式会拒绝启动。两种模式都不在线发证。置换令牌时不要把令牌内容放进命令行或日志。

## SQLite 令牌离线初始化与轮换

[初始化脚本](../tools/hub/init_db.py)已为新库生成两枚有效期 30 天的令牌。首次使用该脚本后跳过下面的手工初始化。轮换时沿用原 `principal_id`：初始管理员为 `1`，只读身份为 `2`。

Hub 认证可信入口。管理员离线生成高熵随机令牌，原文只交给该入口，由入口自动附上 `Authorization: Bearer <token>`。数据库只存 SHA-256 摘要。`principal_id` 表示入口身份，与执行任务的 `assigned_to`、会话 ID 和 RPC 请求 ID 各自独立。同一身份可同时使用多枚凭证。`admin` 可使用 `/tasks`、`task.get`，也可在数据库启用 DAG 提交后调用 `task.submitDag`；Windows 上还可对活跃任务使用 `task.appendMessage`。`task_reader` 只可使用 `task.get`。只读身份访问旧 `/tasks` 返回 `403`，缺失、无效或过期的令牌返回 `401`。

`sqlite` 模式的唯一认证数据来源是 `serve` 指定的数据库。`AGENT_HUB_TOKEN` 和 `AGENT_HUB_CALLER_CONFIG` 仅用于 `legacy` 模式。Hub 启动时加载一次一致的认证快照，读取完成后关闭只读连接。缺认证表、认证数据无效或没有有效管理员时，服务在监听前退出。请求使用内存快照，每次检查凭证是否到期。增发、撤销、停用和角色变更在重启后生效。

用 [schema.sql](../database/schema.sql) 建的空库包含认证表，但没有身份和凭证。旧库先按[迁移说明](../database/README.md#旧库迁移)检查 `006`。停服后操作，每次轮换都使用没有被占用的新文件名。

在管理员私有目录运行下面的初始化代码，将 `database` 改为实际数据库。创建可信只读入口时，选择另一个 `principal_id`，将 `initial_role` 改为 `task_reader`，并指定新的 `token_file`。Windows 通过目录 ACL 控制访问，Linux 可在权限为 `0700` 的目录内生成令牌文件。

```python
from contextlib import closing
import hashlib
import os
from pathlib import Path
import secrets
import sqlite3
import time

database = Path(r"./agent_hub.sqlite3").resolve(strict=True)
principal_id = 1
initial_role = "admin"  # 轮换时设为 None，沿用已有身份
token_file = Path("hub-admin-v1.token")

def private_file(path, flags):
    return os.open(path, flags, 0o600)

token = secrets.token_urlsafe(32)
created_at = int(time.time())
expires_at = created_at + 30 * 24 * 60 * 60
with closing(sqlite3.connect(database.as_uri() + "?mode=rw", uri=True)) as db, db:
    db.execute("PRAGMA foreign_keys = ON")
    if initial_role is not None:
        db.execute("INSERT INTO auth_principals (principal_id, role) VALUES (?, ?)",
                   (principal_id, initial_role))
    credential_id = db.execute(
        "INSERT INTO auth_credentials (principal_id, token_sha256, created_at, expires_at) VALUES (?, ?, ?, ?)",
        (principal_id, hashlib.sha256(token.encode("ascii")).digest(), created_at, expires_at),
    ).lastrowid
    with open(token_file, "x", encoding="ascii", opener=private_file) as output:
        output.write(token)
print(f"credential_id={credential_id}")
```

代码成功后记录输出的 `credential_id`，并把令牌文件安全交给对应的可信入口。启动 `serve` 前，在 PowerShell 执行 `$env:AGENT_HUB_AUTH_MODE = 'sqlite'`，在 Linux 执行 `export AGENT_HUB_AUTH_MODE=sqlite`。可信入口从自己的令牌文件读取原文。`created_at`、`expires_at` 和 `revoked_at` 使用整数 Unix 秒。`expires_at` 为空表示无到期时间，`revoked_at` 有值表示已撤销。

轮换时，保留原 `principal_id` 并将 `initial_role` 设为 `None`，用新文件名生成第二枚凭证。重启 Hub 后让入口改用新令牌并验证请求。再按旧凭证的 `credential_id` 和所属 `principal_id` 离线撤销，确认更新一行后重启 Hub，验证新令牌可用、旧令牌返回 `401`。下面以身份 `1` 的旧凭证 `1` 为例。

```sql
UPDATE auth_credentials
SET revoked_at = CAST(strftime('%s', 'now') AS INTEGER)
WHERE credential_id = 1 AND principal_id = 1 AND revoked_at IS NULL;
```

## Legacy 模式离线配置只读调用方

兼容旧库时，管理员先在私有目录生成随机管理员令牌，通过本次进程的 `AGENT_HUB_TOKEN` 提供给服务。示例假设已将管理员令牌保存为 `admin.token`，数据库已配置 Agent；用实际私有路径替换示例变量。保持 CLI 工作区和凭证目录分开。

管理员在私有目录离线运行以下 Python 代码。它创建一枚随机令牌，令牌原文文件只交给调用方。Hub 配置文件只含 SHA-256 摘要和 `task.get` 权限。

```python
import hashlib
import json
import os
import secrets

def private_file(path, flags):
    return os.open(path, flags, 0o600)

token = secrets.token_urlsafe(32)
with open("task-reader.token", "x", encoding="ascii", opener=private_file) as output:
    output.write(token)
with open("hub-caller.json", "x", encoding="utf-8", opener=private_file) as output:
    json.dump({"token_sha256": hashlib.sha256(token.encode("ascii")).hexdigest(),
               "permissions": ["task.get"]}, output)
```

启动 `serve` 前，将 `AGENT_HUB_CALLER_CONFIG` 设为 Hub 所读取的 `hub-caller.json` 路径，保留管理员的 `AGENT_HUB_TOKEN`。Windows 的文件访问权限由所在目录的 ACL 控制。配置在启动时读取一次，文件无效或与管理员摘要相同时服务拒绝启动。省略配置时保留原管理员接口。只读 Bearer 访问旧 `/tasks` 返回 `403`，Hub 没有在线发证入口。

以下片段在**启动服务的专用终端**读取已有令牌。只需管理员时，省略 `AGENT_HUB_CALLER_CONFIG` 一行并确保旧值未设置。

```powershell
$env:AGENT_HUB_AUTH_MODE = 'legacy'
$env:AGENT_HUB_TOKEN = (Get-Content -Raw "$HOME/HubPrivate/admin.token").Trim()
$env:AGENT_HUB_CALLER_CONFIG = "$HOME/HubPrivate/hub-caller.json"
```

```bash
export AGENT_HUB_AUTH_MODE=legacy
export AGENT_HUB_TOKEN="$(cat "$HOME/HubPrivate/admin.token")"
export AGENT_HUB_CALLER_CONFIG="$HOME/HubPrivate/hub-caller.json"
```

按[启动服务](#启动服务)指定数据库路径和端口。结束后关闭专用终端。若用 Legacy 管理员调用 REST，请从对应的令牌文件读取请求头，勿混用快速入门生成的 SQLite 凭证。

## 运行限制

- 一个数据库同一时间只交给一个进程调度。不要并行运行多个 `serve`，也不要同时启动 [V1](../database/README.md#运行-v1-分发程序)。Hub 不强制跨进程互斥。
- `serve` 仅派发本次进程接收的任务。重启能查已持久化的状态，但不会重新加载旧队列。幂等重放只返回原任务 ID，不负责恢复执行。没有主动唤醒、推送通知或跨批依赖。
- `hub wait` 的超时属于客户端，不终止 CLI。一次性 CLI 卡住时可能持续占用 Worker 和原生会话。关闭服务前先确认所有任务已结束；Ctrl+C 或 SIGTERM 不保证等待执行和结算完成。
- [执行回执](API.md#查询执行回执)和[产物验收](../tools/hub/README.md#业务产物验收)是不同步骤。不要看到 `FINISHED` 就直接认定下游需要的文件已生成。
