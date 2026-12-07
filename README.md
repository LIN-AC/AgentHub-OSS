# Agent Hub

跨平台 CLI 任务调度服务，通过统一的 HTTP 接口分发到 Codex、Qoder CN 和 WorkBuddy，支持 SQLite 持久化与原生会话续接。

## v1已实现

基础 Agent Hub，SQLite、Repository、CLI Adapter、会话续接、任务分发、HTTP 接口都已经实现。

## v2实现

`agent_hub serve` 由主线程运行 HTTP 服务，另起一个 Reactor 调度线程、一个 SQLite 线程和一组 CLI Worker。

```text
客户端 ←─ HTTP 请求 / 响应 ─→ HTTP 服务（主线程）
                                ↕ 提交、查询 / 回执
                           Reactor 调度线程
                             ├─↔ SQLite 线程：读写请求 / 回执
                             └─↔ Worker Pool：任务 / 执行结果
                                      └─→ 平台 CLI
```

- **HTTP 主线程**串行处理连接、路由、JSON 解析和响应。向 Reactor 提交任务对象，按业务结果生成 HTTP 状态码和 JSON。`POST /tasks` 在任务落库并进入调度队列后返回 `202`，`GET /tasks/{task_id}` 返回已持久化的任务状态。
- **Reactor 调度线程**：管理待执行队列、Worker 空位和原生会话占用。有空位时持续派发，跳过会话正忙的任务，等 `RUNNING` 落库后才把任务交给 Worker。同一平台的同一原生会话不并行执行，即使它有多个本地绑定。
- **SQLite 线程**独占连接，通过各自的 Repository 访问任务和会话。Repository 负责 SQL、参数绑定和结果映射，SQLite 外键在插入任务时校验父任务引用。
- **Worker Pool**：只执行平台 CLI 并把结果交回 Reactor，不直接访问数据库。CLI 结束后 Reactor 释放 Worker 空位，再请 SQLite 线程写回终态。正常运行时，终态写回成功后才解除原生会话占用；写回失败只补写结果，不重跑 CLI。

同一数据库只应由一个常驻实例调度，程序不按数据库文件强制单实例。

## 项目约束

1. 头文件和实现类分开
2. 禁止程序修改agent数据库表
3. 禁止删除task数据库表
4. 任务分发由程序持久化内存存储并控制，只在有必要时更新数据库。
5. 命名规范参照目前的命名风格
6. 头文件注释写明文件的功能和约束

## 构建

Windows 使用已加入 `PATH` 的 MinGW GCC 和 SQLite 开发库，再运行：

```powershell
cmake --preset agent_hub
cmake --build out/build/agent_hub -j2
```

Linux 需要 CMake 3.20+、支持 C++17 的 GCC、Make、SQLite3 开发文件和 pthread。Ubuntu 可安装 `build-essential cmake libsqlite3-dev`，然后构建：

```bash
cmake -S . -B out/build/linux
cmake --build out/build/linux -j2
```

两个平台均生成 `agent_hub`。首次运行请按 [数据库说明](database/README.md) 初始化空库并配置 Agent。

## 运行 V1 分发程序

构建 CMake 的 `agent_hub` 目标，从要交给 Agent 的工作目录启动 `agent_hub[.exe] [database-file [task-id]]`。省略数据库参数时，Windows 使用 `D:\agent_hub\agent_hub.sqlite3`，Linux 使用当前目录的 `./agent_hub.sqlite3`。指定 `task-id` 后，本次只分发该任务。程序从 `PATH` 查找 CLI，沿用各 CLI 的登录配置。

分发按任务的 `assigned_to` 查找启用的 Agent，`invoke_type` 使用 `cli`。`endpoint` 填该平台的模型标识，留空时使用 CLI 默认模型。

- `platform=codex` 使用 `codex`。
- `platform=qoder` 使用 Qoder CLI CN 的 `qoderclicn`。将原生可执行文件所在目录加入 `PATH`。`endpoint` 可填 Qoder 当前账户的模型名，例如 `Qwen3.8-Flash`。留空时使用 CLI 默认模型。
- `platform=workbuddy` 使用 WorkBuddy Code CLI 的 `codebuddy`。Windows 还支持通过 npm 安装的 `@tencent-ai/codebuddy-code` 和 Node.js 回退；Linux 直接从 `PATH` 查找具有执行权限的 `codebuddy`。使用 `dontAsk` 权限模式。

Windows 下可省略 `.exe` 后缀；Linux 使用无后缀的可执行文件名。

每次启动单线程处理一轮队列，`RUNNING` 和 `FAILED` 也参与分发。CLI 成功调用后将标准输出作为任务摘要，写入 `FINISHED`。WorkBuddy 以 `0` 退出但没有答复时也记作调用失败。失败时保存退出码和诊断，将任务标记为 `FAILED` 并移到队尾，供下一轮处理。

## 启动终端的 CLI 环境变量

CLI 继承启动终端的环境变量，桌面端给子进程注入的隔离变量会改变 CLI 行为，与本机登录配置无关。`QODER_AGENT_SDK_ENTRYPOINT` 只要非空（取值不影响），Qoder CLI 就走已下线的 SDK worker 会话，以退出码 `42` 结束并输出 `sdk_worker_removed`。WorkBuddy 的同类变量是全部 `CODEBUDDY_*`，保留时报告 `Authentication required`。分发 qoder 和 workbuddy 任务前，从不带这些变量的终端启动，或先清掉：

```powershell
Remove-Item -Path Env:QODER_AGENT_SDK_ENTRYPOINT -ErrorAction SilentlyContinue
Get-ChildItem -Path Env:CODEBUDDY_* | Remove-Item
```

常驻模式在启动时就完成环境继承，上面的清理需要在 `agent_hub.exe serve` 之前执行。Linux 同样需要清理这些变量，例如 `unset QODER_AGENT_SDK_ENTRYPOINT`，并逐个 `unset` 已有的 `CODEBUDDY_*` 变量。

## 会话时间字段迁移

`agent_sessions` 的三个时间字段使用与 `tasks` 一致的 `INTEGER` Unix 秒，均可为 `NULL`。旧数据库需要在启动前应用尚未执行的迁移，使任务表包含 `agent_session_id`，并统一会话时间字段。时间迁移保留会话 ID、已有整数时间和 `NULL`，并转换旧的时间文本。会话仓库需要 SQLite 3.35 或更新版本。

```powershell
$database = 'D:\agent_hub\agent_hub.sqlite3'
Get-Content -Raw .\migrations\001_agent_sessions_integer_timestamps.sql | sqlite3 -bail $database
Get-Content -Raw .\migrations\002_tasks_agent_session_id.sql | sqlite3 -bail $database
```

Linux 使用输入重定向执行同一组迁移：

```bash
database=./agent_hub.sqlite3
sqlite3 -bail "$database" < migrations/001_agent_sessions_integer_timestamps.sql
sqlite3 -bail "$database" < migrations/002_tasks_agent_session_id.sql
```

Codex、Qoder 和 WorkBuddy 都可续接各自的原生会话。在 `agent_sessions` 保存原生会话 ID、对应的 `agent_id` 和会话所在工作目录的绝对路径。任务的 `assigned_to` 指向同一个 Agent，`agent_session_id` 指向这条本地会话记录。正常运行 `agent_hub.exe [database-file [task-id]]` 即可续接。`tasks.agent_session_id` 为空的任务沿用 V1 调用方式。

新增 CLI 平台时，在平台适配器中处理模型参数、续接参数和答复校验，再将适配器登记到 `find_cli_adapter`。会话查询和任务状态仍由分发层负责。

## V2 常驻任务服务器

用 `agent_hub[.exe] serve [database-file [port [workers]]]` 启动。服务器监听 `127.0.0.1`，默认端口 `8765`，默认两个 Worker，支持 1 到 32 个。数据库默认路径与一次性分发相同。启动前设置 `AGENT_HUB_TOKEN`，调用方通过 Bearer 请求头提供同一个令牌。

```powershell
$env:AGENT_HUB_TOKEN = (New-Guid).Guid
.\agent_hub.exe serve D:\agent_hub\agent_hub.sqlite3 8765 2
```

Linux Bash 示例：

```bash
export AGENT_HUB_TOKEN='replace-with-a-secret-token'
./out/build/linux/agent_hub serve "$PWD/agent_hub.sqlite3" 8765 2
```

从另一个终端把同一个令牌设到 `$env:AGENT_HUB_TOKEN`，然后提交任务。

```powershell
$task = @{ assigned_to = 14; title = 'Smoke test'; instruction = 'Reply only OK.' }
$headers = @{ Authorization = "Bearer $env:AGENT_HUB_TOKEN" }
$submitted = Invoke-RestMethod -Method Post -Uri 'http://127.0.0.1:8765/tasks' `
    -Headers $headers `
    -ContentType 'application/json; charset=utf-8' -Body ($task | ConvertTo-Json -Depth 8)
Invoke-RestMethod -Uri "http://127.0.0.1:8765/tasks/$($submitted.task_id)" -Headers $headers
```

`POST /tasks` 必须提供 `assigned_to`、`title` 和 `instruction`。可附带同一 Agent 的 `agent_session_id`、已有的 `parent_task_id`，以及作为对象或数组传入的 `input_json`。`PENDING` 落库后返回 HTTP `202`、`task_id` 和 `status`。`GET /tasks/{task_id}` 返回 HTTP `200` 及持久化的 `status`、`result_summary` 和 `error_summary`。执行状态依次为 `PENDING`、`RUNNING` 和 `FINISHED` 或 `FAILED`。

请求上限为请求头 16 KB、请求体 64 KB，超限分别返回 `431` 和 `413`。响应在解析请求头后即刻写出，此时若客户端仍在继续发送被拒绝的数据，连接会带未读数据关闭，调用方看到的是连接被重置而不是这两个状态码。只声明超限的 `Content-Length` 而不发送正文时，`413` 能正常送达。

常驻模式只分发本次进程接收的任务。CLI 失败写为 `FAILED`，同一次执行的结果在数据库写入失败时会保留在内存中，等下一次补写。历史任务仍可通过一次性分发入口处理。

## Copyright and license

Copyright © 2026 LIN-AC.

SPDX-License-Identifier: AGPL-3.0-only

Licensed under the GNU Affero General Public License, version 3 only. See [LICENSE](LICENSE).

## 致谢

Sol：HTTP、调度和数据库职责边界重构。Qoder-Kimi：Linux 适配。
