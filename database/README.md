# 数据库与旧库迁移

## 初始化新库

首次试用建议按 [README](../README.md#2-配置-cli-并初始化) 运行 [init_db.py](../tools/hub/init_db.py)，以 `--agents` 指定[平台配置](../docs/PLATFORMS.md)，需要 DAG 时加 `--enable-dag`。父目录必须已存在且为当前用户私有，输出目录即使为空也不复用。脚本在临时目录建库，事务写入配置、权限和开关，先发布凭证文件，再发布已关闭的数据库。Linux 需要支持硬链接。

只要空表时，先确认目标文件不存在，从项目根目录执行以下**其中一条**：

PowerShell：

    Get-Content -Raw .\database\schema.sql | sqlite3 -bail .\database\agent_hub.sqlite3

Bash：

    sqlite3 -bail database/agent_hub.sqlite3 < database/schema.sql

[schema.sql](schema.sql) 不导入 Agent、任务、会话或令牌。空库默认关闭 DAG；使用前离线配置 Agent 并[签发凭证](../docs/AUTH.md#sqlite-令牌离线初始化与轮换)。新库不需要再跑迁移。

## 表和标识

| 表 | 用途 |
| --- | --- |
| `agents`、`agent_sessions` | 执行配置、[原生会话绑定](../docs/PLATFORMS.md#续接已有会话) |
| `tasks`、`task_runs` | 任务及当前状态；后者只记录执行结束但主表未结算的回执，不存输出正文 |
| `task_dependencies`、`hub_dag_settings` | 未满足的依赖边和 DAG 开关 |
| `auth_principals`、`auth_credentials` | 可信调用方身份、角色和凭证摘要 |
| `hub_dag_idempotency`、`task_dag_receipts`、`task_dag_receipt_tasks` | 数据库标识、提交指纹、按请求顺序保存的任务 ID |
| `task_events`、`outbox`、`artifacts`、`knowledge` | 预留或未接入当前任务流程；不提供自动通知、产物归档或知识入库 |

导入时 `tasks.task_id`、`agents.agent_id` 和 `agent_sessions.agent_id` 使用 1–2147483647 的整数。不要截断旧 ID。`session_id` 和 `execution_id` 保持 64 位。`tasks.task_status` 的 0、1、2、3 分别对应 `PENDING`、`RUNNING`、`FINISHED`、`FAILED`。

## 运行 V1 分发程序

V1、V2、V2.1 是运行模式和接口名称，不是发行版本。V1 直接处理库里已有的任务，不启动 HTTP 服务。只有在已确认历史任务可以安全重跑时才使用。

构建 CMake 的 `agent_hub` 目标，从要交给 Agent 的工作目录启动 `agent_hub[.exe] [database-file [task-id]]`。省略数据库参数时，使用 [sqlite.hpp](../include/sqlite.hpp) 中的 `DB_PATH` / `DB_NAME`，建议显式指定文件路径。指定 `task-id` 后，本次只分发该任务。程序从 `PATH` 查找 CLI，沿用各 CLI 的登录配置。

不要在同一个库上同时运行 V1 与常驻服务。V1 在启动时拒绝 DAG 提交已启用或仍有依赖边的数据库，指定单个 `task-id` 也会拒绝。只要库中没有依赖边，DAG 开关关闭或尚未迁移开关表的普通数据库仍可用于 V1。

每次启动单线程处理一轮非 `FINISHED` 队列，`RUNNING` 和 `FAILED` 也会参与。成功写为 `FINISHED`，调用失败则保存诊断并标记 `FAILED`，留到下一轮。V1 写状态时清除上次 V2 的执行代次。V1 按需读取本次绑定；会话时间写入失败不会重跑已完成的任务。

## 旧库迁移

停止访问该库的进程并备份。Hub 不自动迁移。按编号只执行未应用且需要的脚本；不要重复跑，也不要对旧库执行新库的 `schema.sql`。

| 迁移 | 作用 |
| --- | --- |
| [001](../migrations/001_agent_sessions_integer_timestamps.sql) | 统一会话的三个时间字段为 Unix 秒整数或 NULL，保留会话 ID |
| [002](../migrations/002_tasks_agent_session_id.sql) | 给任务增加 `agent_session_id` |
| [003](../migrations/003_task_runs_execution.sql) | 重建旧占位表 `task_runs`。只有任务号的旧行不作为执行证据保留，重复运行会回滚 |
| [004](../migrations/004_tasks_execution_id.sql) | 追加 `tasks.execution_id`，原有行保持 NULL |
| [005](../migrations/005_task_dependencies.sql) | 增加依赖边和索引，不根据父任务字段推断依赖 |
| [006](../migrations/006_auth_credentials.sql) | 创建身份与凭证表，不发证 |
| [007](../migrations/007_dag_submission.sql) | 增加 DAG 开关，初始关闭 |
| [008](../migrations/008_dag_idempotency.sql) | 带幂等键的 DAG 提交、`hub submit --wait` 需要的提交回执 |

V1 和 V2 都检查 `003` 和 `004`。缺少时分别报 `task_runs is missing the execution columns` 或 `tasks is missing the execution_id column`。SQLite 需要 3.35+。

从项目根目录运行。以下仅以尚未应用的 `008` 为例，按实际路径和上表替换，确保指定的旧库存在。

```powershell
$database = (Resolve-Path "$HOME/HubPrivate/agent_hub.sqlite3" -ErrorAction Stop).Path
Get-Content -Raw -Encoding UTF8 .\migrations\008_dag_idempotency.sql | sqlite3 -bail $database
```

```bash
database="$HOME/HubPrivate/agent_hub.sqlite3"
test -f "$database" && sqlite3 -bail "$database" < migrations/008_dag_idempotency.sql
```

## 为已有库启用 DAG

先确认已停服、备份并补齐 `005`、`006`、`007`，使用新版客户端还要 `008`。按 [SQLite 鉴权](../docs/AUTH.md#sqlite-令牌离线初始化与轮换)配置管理员，然后在目标库执行以下 SQL，确认恰好更新一行：

```sql
UPDATE hub_dag_settings SET submit_enabled=1 WHERE id=1;
SELECT changes();
```

以 `AGENT_HUB_AUTH_MODE=sqlite` 启动新版 `serve`。提交格式见 [task.submitDag](../docs/API.md#提交同批-dag)。
