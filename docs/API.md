# HTTP 与 JSON-RPC

以下示例使用 [README](../README.md) 启动的本机服务。请求通过 `Authorization: Bearer <token>` 鉴权，正文使用 UTF-8 JSON。服务默认端口为 `8765`，示例端口为 `18765`。

| 目的 | 请求 | 谁可调用 |
| --- | --- | --- |
| 提交单任务 | `POST /tasks` | 管理员 |
| 查询任务 | `GET /tasks/{task_id}` | 管理员 |
| 查询任务及可选执行回执 | `POST /rpc` → `task.get` | 管理员或只读身份 |
| 提交同批依赖任务 | `POST /rpc` → `task.submitDag` | 已启用 DAG 的 SQLite 管理员 |
| 向活跃任务追加消息 | `POST /rpc` → `task.appendMessage` | Windows 上的 Hub 管理员；具体能力取决于平台 |

权限由[凭证与运行限制](AUTH.md)决定。`assigned_to` 只选择执行 Agent。`task_id` 是 Hub 任务号，RPC 的 `id` 关联请求和回执，`execution_id` 标识一次执行，三者不能互换。

## REST 单任务

在另一个 PowerShell 终端执行。该示例会调用一次 CLI。

```powershell
$base = 'http://127.0.0.1:18765'
$state = Join-Path $HOME 'AgentHubQuickstart'
$headers = @{ Authorization = 'Bearer ' + (Get-Content -Raw "$state/admin.token").Trim() }
$task = @{ assigned_to = 1; title = 'Smoke test'; instruction = 'Reply only OK.' }
$submitted = Invoke-RestMethod -Method Post -Uri "$base/tasks" `
    -Headers $headers -ContentType 'application/json; charset=utf-8' -Body ($task | ConvertTo-Json -Depth 8)
Invoke-RestMethod -Uri "$base/tasks/$($submitted.task_id)" -Headers $headers
```

`POST /tasks` 必须提供正整数 `assigned_to` 和非空文本 `title`、`instruction`。可附带同一 Agent 的 [`agent_session_id`](PLATFORMS.md#续接已有会话)、已存在的 `parent_task_id` 和对象或数组 `input_json`。父任务只表示关联，不控制派发顺序。单任务不做 DAG 校验。

事务提交且任务入队后返回 HTTP `202`，例如 `{"task_id":1,"status":"PENDING"}`。这只表示已接收。单任务 REST 不支持幂等键，断线后不要盲目重发。需要可靠续接时，可用[带键的单节点 DAG](#幂等提交与续接)。

## 查询任务

`GET /tasks/{task_id}` 返回 HTTP `200`。`task.get` 用正整数 `task_id` 查询，默认 `result` 与 GET 返回同样五个字段。以下 PowerShell 示例使用只读凭证，将 `42` 换成回执里的真实任务号。

```powershell
$headers = @{ Authorization = 'Bearer ' + (Get-Content -Raw "$HOME/AgentHubQuickstart/task-reader.token").Trim() }
$rpc = @{ jsonrpc = '2.0'; method = 'task.get'; params = @{ task_id = 42 }; id = 'lookup' }
Invoke-RestMethod -Method Post -Uri 'http://127.0.0.1:18765/rpc' `
    -Headers $headers -ContentType 'application/json; charset=utf-8' -Body ($rpc | ConvertTo-Json -Depth 4)
```

```json
{"task_id":42,"status":"FINISHED","result_summary":"OK","error_summary":"","settlement_error":null}
```

`PENDING` 表示尚未启动，`RUNNING` 表示已经抢占，`FINISHED` 或 `FAILED` 表示已保存终态。`FINISHED` 不等于业务验收通过。`result_summary` 是适配器返回的文本，没有完整会话、流式输出、附件或产物归档。

如果 GET 或 `task.get` 返回 `PENDING`，且 `error_summary` 提示「启动失败，CLI 尚未执行，失败状态未持久化」，本次启动已放弃，调用方无需继续等待该任务。

`settlement_error` 表示 CLI 已经执行完成、但结果没能写进主表。它区分两种情况：

- **「执行结束，未结算」**：主表仍是 `RUNNING`，且 `task_runs` 里有这次执行的记录，跨重启可见。CLI 不会重跑。等待同一次执行补写期间，主表保持最后一次持久化的状态。
- **「结果未知」**：主表写不进去，连 `task_runs` 的记录也写不进去。此时只有当前进程的内存状态，重启后丢失，接口回到 `null`。


暂时性结算错误只补写同一次结果，不重跑 CLI。`serve` 不自动恢复历史队列，重启后也不会恢复内存中的补写。

## JSON-RPC 2.0

对 `POST /rpc` 使用单个请求对象或批量查询数组。合法调用的响应使用 HTTP `200`，检查 JSON 中的 `result` 或 `error`。建议使用字符串 `id`；数字 `id` 遵循 nlohmann/json 的整数和浮点精度。显式 `id: null` 仍会应答，不带 `id` 的合法通知不返回回执。全部为通知时返回 HTTP `204` 和空响应体。

批量查询按输入顺序处理，只返回需要回执的条目。**RPC 数组不是 DAG**。`task.submitDag` 与 `task.appendMessage` 只能用单个带 `id` 的请求，写通知被忽略，数组内的写请求不会执行。

### 查询执行回执

`task.get` 可传 `{"task_id":42,"include_execution":true}`，在原五个字段之外返回同次查询的 `execution`。省略该参数或传布尔值 `false` 时只返回原五个字段。非布尔值返回 `-32602`，查询权限与 `task.get` 相同。

```json
{"execution_id":1797255522183,"settlement":"unsettled","adapter_outcome":"succeeded","exit_code":null}
```

| `settlement` | 含义 |
| --- | --- |
| `settled` | 当前代次的终态已写入 `tasks` |
| `unsettled` | 当前代次的执行已结束，匹配的 `task_runs` 回执已保存，终态仍未结算 |
| `unknown` | 当前代次结算失败且回执未能保存，提示只在本次 Hub 进程内有效 |
| `no_evidence` | 当前查询缺少足以确认结算或执行结束的证据 |

`execution_id` 是当前任务的执行代次。无可靠代次时为 `null`。`adapter_outcome` 为 `succeeded`、`failed` 或 `null`，表示能由当前代次确认的适配层调用结果。现有记录没有可靠的原生退出码，`exit_code` 返回 `null`。`unsettled` 即使显示 `succeeded`，任务仍需等待结算。新版 V1 状态写入会清掉旧的 V2 代次。若旧版 V1 已覆盖任务并留下正数代次，现有字段无法辨认这段历史，业务验收应绑定本批新提交的任务和确认过的代次。

### 提交同批 DAG

初始化时加 `--enable-dag`，或按[旧库启用步骤](../database/README.md#为已有库启用-dag)操作。下面是一次提交的完整 RPC 请求。先列出的 `review` 要等 `build` 成功结算后才会派发。

```json
{
  "jsonrpc": "2.0",
  "id": "submit-1",
  "method": "task.submitDag",
  "params": {
    "tasks": [
      {"key": "review", "assigned_to": 1, "title": "审查", "instruction": "审查构建结果", "depends_on": ["build"]},
      {"key": "build", "assigned_to": 1, "title": "构建", "instruction": "运行构建"}
    ]
  }
}
```

`params.tasks` 是非空数组。每项须提供唯一的非空字符串 `key`、正整数 `assigned_to`，以及非空文本 `title` 和 `instruction`。可提供同一 Agent 的 `agent_session_id`、对象或数组类型的 `input_json`，以及由本批 `key` 组成的 `depends_on` 数组。省略 `depends_on` 表示没有前置任务。重复引用同一个前置任务只创建一条边。无效引用或有环时拒绝整批。允许字段以此处列出的字段为准，`parent_task_id` 和 `created_by` 会被拒绝。

成功回执表示整批已落库并由协调器接收。回执中 `result.tasks` 依输入顺序返回每项的 `key` 和 `task_id`。

```json
{"jsonrpc":"2.0","id":"submit-1","result":{"tasks":[{"key":"review","task_id":1},{"key":"build","task_id":2}]}}
```

使用 `task.get` 按 `task_id` 查询状态。RPC 的 `id` 只用于关联请求与回执。无幂等键的提交沿用原行为，超时或断开后可能已经入库，请先核对任务记录再决定是否发起新提交。

同一批中的任务及依赖边一起写入。前置失败时，不删除其依赖边，下游仍为 `PENDING`；独立任务可以继续。依赖只决定何时派发，不会把上游答复自动传给下游。若要先验收产物再放行，应在[本地验收通过](../tools/hub/README.md#业务产物验收)后另交下一批。

#### 幂等提交与续接

在 `params` 中加入 `idempotency_key`，值为 1 至 128 字节的 ASCII 字符串。调用方应为新的逻辑批次生成新键。同一个数据库内按服务端认证出的 `principal_id` 和该键查找回执，同一身份更换令牌后仍可重放。每次 RPC 可使用不同的 `id`。

服务端对 UTF-8 请求正文中从 `tasks` 的 `[` 到 `]`（含括号）的原始字节计算 SHA-256。重放须保留数组里的空白、成员顺序、转义及数字字面量。数组外的空白和 RPC `id` 可变。首次成功的回执包含 `"replayed": false`。同键同载荷返回原 `result.tasks` 和 `"replayed": true`，即使 Agent 或会话后来变更。记录和任务、依赖边同事务提交。Hub 重启后仍可取回原 ID。如果曾在提交后、派发前退出，重放只读取回执，已落库的任务仍保留原状态。

需要自动恢复的客户端可先用相同的 `tasks`、`idempotency_key` 和 `"idempotency_scope": null` 发一次只读探测。通过鉴权后，`result.idempotency_scope` 返回与当前数据库和 `principal_id` 绑定的标识。把标识作为字符串放入后续写请求的 `params.idempotency_scope`，服务端在写入前核对范围。保存原载荷、键和这个范围，并在恢复时原样使用。只在未收到确定回执时有限重试。旧服务拒绝带键请求，客户端应停止提交。

范围探测必须附带原键和 `tasks`，不会入队，也不能代替正式提交的完整校验。迁移 `008` 之前的旧库不支持带键提交。恢复时不要换库、回退快照或改用克隆库。建议直接使用 [`hub submit --wait`](../tools/hub/README.md#提交并等待)管理请求与清单。

## 追加消息

管理员在 Windows 常驻服务中对活跃任务发送单个 RPC。使用 [Codex Runtime 或 OpenCode Runtime](PLATFORMS.md#windows-runtime) 时，选择对应意图。

```json
{"jsonrpc":"2.0","id":"append-1","method":"task.appendMessage","params":{"task_id":42,"intent":"append_current_turn","message":"先核对现有测试。"}}
```

Codex 支持 `append_current_turn`，OpenCode 支持 `queue_for_next_turn`。任务尚未启动或已停止接收追加时返回 `-32004`。活跃的一次性任务返回 `unsupported`。结果 `result.outcome` 可以是 `accepted`、`unsupported`、`rejected` 或 `delivery-unknown`。收到 `delivery-unknown` 时不要自动重发。

OpenCode 等已受理的消息执行完，返回最新完整助手答复；Codex 等当前轮完成。返回 HTTP `503` 表示追加等待队列已满，本次未发送给 CLI。追加回执只确认消息是否受理，任务状态仍用 `task.get` 查询。

`RUNNING` 与追加入口就绪不是同一件事。明确得到 `-32004` 且任务仍可能启动时，可在短时间内复查再试；已结束则停止。连接中断或超时无法证明未送达，不要自动重发。

## 错误速查

| 层级 | 状态或错误码 | 含义 |
| --- | --- | --- |
| HTTP | `400` / `415` / `422` | 请求无效、REST 未用 `application/json`、Agent 或会话不可用及父任务缺失等 |
| HTTP | `401` / `403` | 缺少、无效或过期的凭证；只读凭证访问 REST |
| HTTP | `404` / `405` | 路径或任务不存在；方法错误 |
| HTTP | `413` / `431` | 请求体超过 64 KiB；请求头超过 16 KiB |
| HTTP | `500` / `503` | 服务读写失败；延迟响应暂不可用，如追加等待队列已满 |
| RPC | `-32700` / `-32600` | JSON 解析失败；请求结构错误、空批次或数组写入 |
| RPC | `-32601` / `-32602` / `-32603` | 方法不存在、参数或依赖无效、内部错误 |
| RPC | `-32003` / `-32004` | 没有写权限；任务不存在或无活跃追加入口 |
| RPC | `-32005` | 数据库未启用 DAG |
| RPC | `-32006` / `-32007` | 同身份同键对应不同载荷；数据库或调用方范围不符 |

发送正文时带正确的 `Content-Length`，不使用 `Transfer-Encoding`。拒绝超限请求时，若客户端仍在发送数据，可能只看到连接重置。带键写请求若返回 `-32603` 或回执丢失，按[提交结果未知](../tools/hub/README.md#提交恢复)处理。
