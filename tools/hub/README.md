# Hub 命令行客户端

从项目根目录运行 `python -B tools/hub/hub.py`。可用 `python3` 替代 `python`；Windows 把 `tools\hub` 加入 `PATH` 后也可用 `hub.cmd`，例如 `hub wait 42 --token-file "$HOME/AgentHubQuickstart/task-reader.token" --port 18765`。

| 命令 | 用途 | 凭证 |
| --- | --- | --- |
| `submit <请求文件> --wait` | 提交一批任务，保存清单后等待 | SQLite 管理员提交，独立的只读令牌查询 |
| `wait <任务 ID>` | 查询一个已存在的任务 | 只读令牌 |
| `wait --manifest <清单>` | 继续查询整批任务 | 只读令牌 |

两条命令均直连 `http://127.0.0.1`，不跟随重定向。`--port` 默认 `8765`，下方沿用[快速入门](QUICKSTART.md)的 `18765`。`--timeout` 是开始等待后的总秒数，默认 60。客户端退出或超时不会取消服务端任务。

使用普通文件保存一行可见 ASCII 令牌，可带末尾换行，令牌上限 4096 字节。POSIX 文件不得开放给组或其他用户，例如 `chmod 600`；Windows 使用私有目录 ACL。详见[凭证管理](../../docs/AUTH.md)。

## 提交并等待

[请求示例](QUICKSTART.md#提交两项任务)的顶层只有 `tasks`，不包含 RPC 信封、幂等键或权限信息。单任务也可用一个无依赖节点。管理员和只读令牌必须不同；服务须支持[带幂等键的 DAG 提交](../../docs/API.md#幂等提交与续接)。

```text
python -B tools/hub/hub.py submit "$HOME/AgentHubQuickstart/dag.json" --wait --admin-token-file "$HOME/AgentHubQuickstart/admin.token" --reader-token-file "$HOME/AgentHubQuickstart/task-reader.token" --manifest "$HOME/AgentHubQuickstart/dag-wait.json" --port 18765 --timeout 120
```

客户端先锁定清单路径，保存请求和自动生成的幂等键，探测数据库与管理员身份范围，保存范围后才提交。收到确定回执后按 `key` 匹配任务 ID，原子写出清单，再开始等待。已有清单不覆盖，并发提交同一路径会被拒绝。Linux 的初始化和清单发布需要支持硬链接的本地文件系统。

## 提交恢复

| 看到了什么 | 下一步 |
| --- | --- |
| 已有清单 | 只运行 `wait --manifest`，不要再运行 `submit`。 |
| 没有清单，进程中断或 `submission_unknown` | 保留相邻的 `.submit.recovery/` 目录，用同一请求文件和清单路径重复原命令。 |
| `submission_rejected` | 检查权限、参数、幂等键或服务端支持情况。明确拒绝后可纠正再提交。 |
| `manifest_save_error` | 已收到任务 ID。将本次输出的 `tasks` 数组保存为另一份清单，用 `wait` 查询。 |

恢复目录如 `dag-wait.json.submit.recovery/`，保留原请求、键和范围，不保存 Bearer。请求内容可能敏感，放在私有目录。进程退出会释放锁；保留的 `guard` 文件不表示仍被占用。若只剩旧版 `.submit.lock` 且没有可恢复的请求，先人工核对 Hub 任务记录。

恢复前确认是**持续保存这批回执的原数据库和同一管理员身份**。令牌可轮换；改过的请求文件会被拒绝。数据库副本或回退的快照可能沿用相同范围却缺少回执，不能据此保证不重复执行。服务重启后幂等重放可找回任务 ID，不会补派旧队列。

探测和提交共用 30 秒预算，单次最多 10 秒，每个阶段最多 3 次。连接断开、超时等可暂时重试；权限、参数、键冲突、旧服务拒绝时不自动重试，也不降级为无键提交。写请求一旦可能已提交，后续收到拒绝也不能确定最初的结果。写入遇到 RPC `-32603` 同样按未知处理。

## 只读等待

```text
python -B tools/hub/hub.py wait 42 --token-file "$HOME/AgentHubQuickstart/task-reader.token" --port 18765
python -B tools/hub/hub.py wait --manifest "$HOME/AgentHubQuickstart/dag-wait.json" --token-file "$HOME/AgentHubQuickstart/task-reader.token" --port 18765 --timeout 120
```

## DAG 清单

`submit --wait` 自动生成清单。若直接调用 [task.submitDag](../../docs/API.md#提交同批-dag)，按 `key` 把原始 `depends_on` 与回执中的 `task_id` 配对。未声明依赖填 `[]`。下例对应 API 文档的示例回执。

```json
[
  {"key": "review", "task_id": 1, "depends_on": ["build"]},
  {"key": "build", "task_id": 2, "depends_on": []}
]
```

清单须为非空 JSON 数组。每项须包含非空 `key`、正整数 `task_id` 和 `depends_on` 数组。键和任务 ID 各自唯一，前置键须来自同一清单，依赖图须无环。传入单个任务 ID 或 `--manifest` 二者之一。

工具从本轮已确认失败的节点沿依赖关系向下检查，只穿过本轮读到的 `PENDING` 后继并标记其 `blocked` 为 `true`。这些任务仍显示原始状态和摘要。独立节点按各自状态判断。

## 结果与退出码

等待阶段的标准输出为一份 JSON，包含 `outcome`、`tasks` 和 `error`。每条任务记录含 `key`、`task_id`、`status`、`result_summary`、`error_summary`、`settlement_error`、`blocked` 和 `current`。单个 ID 模式下 `key` 为 `null`，尚未读到任务时 `status` 为 `null`。`current` 表示该任务在最后一轮查询中成功读出。后续查询失败时仍可查看上次成功读出的状态与摘要，此时 `current` 为 `false`。`error` 为 `null` 或包含 `code` 和 `task_id` 的对象。若输出键或摘要含令牌原文，该段文字会脱敏。

| 退出码 | `outcome` | 含义 |
| --- | --- | --- |
| `0` | `success` | 本轮所有任务均为 `FINISHED`，CLI 已完成 |
| `1` | `failed` | 观察到 `FAILED`，或 `PENDING` 且 `error_summary` 提示「启动失败，CLI 尚未执行，失败状态未持久化」 |
| `2` | `unknown` | Hub 报告「结果未知」 |
| `3` | `timeout` | 到达 `--timeout` 的等待上限，`error` 为 `null` |
| `4` | `query_error` | 不可恢复的查询错误 |
| `5` | `input_error` | 参数、清单、请求、令牌文件或恢复记录无效，或清单路径已存在、正在使用等 |
| `6` | `submission_rejected` | 明确拒绝提交 |
| `7` | `submission_unknown` | 无法确认提交结果 |
| `8` | `manifest_save_error` | 已获回执，但保存清单失败；`tasks` 是可用于续等的清单数组 |

完成本轮查询后，如果观察到确认失败或结果未知，工具立即结束，独立任务此时可能仍在运行。同轮两种情况都有时，退出结果为 `failed`，各条任务原有的提示都保留。

状态为 `RUNNING` 且提示「执行结束，未结算」时继续轮询。暂时性查询错误（例如 RPC `-32603`）在等待上限内重试。不可恢复的查询错误立即结束等待。

在 `hub wait` 或 `hub submit --wait` 上加入 `--include-execution` 可透传 [结构化执行回执](../../docs/API.md#查询执行回执)。未观察到的任务在输出中显示 `execution: null`。等待退出码仍按原状态判断。

## 业务产物验收

`verify_artifact.py` 读取可信调用方维护的计划和 Hub 回执，单独输出 `passed`（退出码 `0`）、`failed`（`1`）或 `not_verified`（`2`）。它核对任务 ID、预期执行代次、`FINISHED`、`settled` 和 `adapter_outcome: "succeeded"`，然后重新读取本地文件计算 SHA-256。计划、回执和预期摘要由调用方维护，避免从模型输出中提取。

下面以 [Quickstart](QUICKSTART.md) 的 Hub 为例，需选择有工作区写权限的 CLI。先在 Quickstart 的 CLI 工作区内为本批创建独立产物目录；计划、清单和回执留在调用方私有目录，不把凭证目录交给执行 Agent。用已知内容 `abc`（三个 ASCII 字节，无换行）预先确定 SHA-256。把这一路径交给对应任务，并要求它写出这三个字节。

```powershell
$state = Join-Path $HOME 'AgentHubQuickstart'
$batch = 'artifact-' + [guid]::NewGuid().ToString('N')
$run = Join-Path $state $batch
$artifactDir = Join-Path (Join-Path $HOME 'AgentHubQuickstart-work') $batch
New-Item -ItemType Directory -Path $run, $artifactDir | Out-Null
$artifact = Join-Path $artifactDir 'result.txt'
$plan = @{ path = $artifact; sha256 = 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad' }
$dag = @{ tasks = @(@{ key = 'artifact'; assigned_to = 1; title = 'write-artifact';
    instruction = "Write exactly the three bytes abc, with no newline, to this file: $artifact" }) }
$dag | ConvertTo-Json -Depth 5 | Set-Content -Encoding utf8 "$run/dag.json"
python -B tools/hub/hub.py submit "$run/dag.json" --wait --include-execution `
    --admin-token-file "$state/admin.token" --reader-token-file "$state/task-reader.token" `
    --manifest "$run/manifest.json" --port 18765 | Set-Content -Encoding utf8 "$run/receipt.json"
```

保存 `submit --wait` 回执后，由调用方用原清单和新的只读查询补齐计划中的任务 ID、执行代次。若调用方已在执行期间确认代次，也可直接使用该代次。相对产物路径以计划文件所在目录为准。

```powershell
$plan.task_id = (@(Get-Content -Raw "$run/manifest.json" | ConvertFrom-Json))[0].task_id
$headers = @{ Authorization = 'Bearer ' + (Get-Content -Raw "$state/task-reader.token").Trim() }
$request = @{ jsonrpc = '2.0'; id = 'generation'; method = 'task.get';
    params = @{ task_id = $plan.task_id; include_execution = $true } }
$current = Invoke-RestMethod -Method Post -Uri 'http://127.0.0.1:18765/rpc' `
    -Headers $headers -ContentType 'application/json' -Body ($request | ConvertTo-Json -Depth 4)
$plan.execution_id = $current.result.execution.execution_id
$plan | ConvertTo-Json | Set-Content -Encoding utf8 "$run/plan.json"
python -B tools/hub/verify_artifact.py "$run/plan.json" "$run/receipt.json"
```

缺失文件或摘要不符时，Hub 任务仍可为 `FINISHED`，验收另行报 `failed`。缺少可信代次、回执尚未结算、代次有变化、或适配器结果不是明确成功时报 `not_verified`。若验收应控制后续步骤，请把后续任务放在下一批，等 `passed` 后再提交。当前批内后继仍由 Hub 按 `FINISHED` 结算放行。

## 客户端验收

```text
python -B tests/hub_wait_test.py -v
python -B tests/hub_submit_wait_test.py -v
python -B tests/windows_hub_wait.py <agent_hub.exe 路径>
python -B tests/windows_hub_submit_wait.py <agent_hub.exe 路径>
python -B tests/windows_execution_receipt.py <agent_hub.exe 路径>
```

后三条 Windows 集成命令分别覆盖只读等待、提交恢复和产物验收。脚本使用临时库、真实 Hub 和假 CLI，详见[复测说明](../../AGENT_HANDOFF.md#验收记录与复测)。
