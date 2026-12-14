# 平台与会话

## 配置执行 Agent

先在准备运行 Hub 的系统账户和终端里安装、登录并单独试用目标 CLI。确认它能从实际工作目录非交互运行。Hub 使用已有登录状态。不要在 Agent 配置里写访问令牌或平台密钥。

复制 [agents.example.json](../tools/hub/agents.example.json)，按下表选择 `platform` 和 `invoke_type`，再把[初始化命令](../README.md#2-配置-cli-并初始化)的 `--agents` 指向副本。若直接使用示例，命令中无需改路径。

| 平台 | `platform` | `invoke_type` | 需要的可执行文件 | 可用模式 |
| --- | --- | --- | --- | --- |
| Qoder CLI CN | `qoder` | `cli` | `qoderclicn` | Windows / Linux，一次性 |
| Codex | `codex` | `cli` | `codex`，使用 `exec` | Windows / Linux，一次性 |
| WorkBuddy Code CLI | `workbuddy` | `cli` | `codebuddy` | Windows / Linux，一次性 |
| Codex app-server | `codex` | `cli_runtime` | `codex` | Windows `serve` |
| OpenCode | `opencode` | `cli` 或 `cli_runtime` | `opencode.exe` 或 `opencode-cli.exe` | Windows `serve`，两种配置均走 Runtime |

配置文件是 UTF-8 JSON 数组。每项必须有唯一的正整数 `agent_id`（最大 2147483647）、非空 `name`、`platform`、`invoke_type`。`enabled` 默认为 `true`，至少启用一个。任务的 `assigned_to` 对应这里的 `agent_id`。可选 `endpoint` 是模型名，不是 URL；省略或填空字符串沿用原生默认模型。OpenCode 指定模型时写 `provider/model`。

初始化脚本只校验配置结构，不探测 CLI、登录或可用模型。Hub 启动时从库加载配置；之后改 JSON 不会更新已建的库。要更换配置，请停服、备份后离线更新 `agents`，或用新目录重新试用。

WorkBuddy 使用 `dontAsk`，需要确认的操作会被拒绝。Windows 在找不到原生 `codebuddy` 时可根据 `codebuddy.cmd` 定位 npm 包 `@tencent-ai/codebuddy-code` 并用 Node.js 运行；Linux 直接从 `PATH` 查找可执行的 `codebuddy`。即使进程退出码为 0，WorkBuddy 没返回答复也记为失败。

## 启动终端的 CLI 环境变量

从没有桌面注入变量的专用终端启动 Hub。如果同一账户下原生 CLI 已登录，但 Hub 中报以下错误，可先检查启动环境：

- Qoder 报 `sdk_worker_removed` 或退出码 `42`：检查 `QODER_AGENT_SDK_ENTRYPOINT` 是否非空。
- WorkBuddy 报 `Authentication required`：检查桌面端注入的 `CODEBUDDY_*`。先在新终端排除这些覆盖项，再核对 CLI 自己的登录状态。

以下 PowerShell 命令只用于不依赖这些环境变量的专用终端，在启动 `serve` **之前**执行：

```powershell
Remove-Item -Path Env:QODER_AGENT_SDK_ENTRYPOINT -ErrorAction SilentlyContinue
Get-ChildItem -Path Env:CODEBUDDY_* | Remove-Item
```

Bash 可用 `unset QODER_AGENT_SDK_ENTRYPOINT`，逐个 `unset` 不需要的 `CODEBUDDY_*`。其他环境仍会继承，详见[凭证边界](AUTH.md#使用范围)。

## 续接已有会话

一次性 Codex、Qoder 和 WorkBuddy 可以续接各自的原生会话。在 `agent_sessions` 保存原生会话 ID、对应的 `agent_id` 和会话工作目录的绝对路径。任务的 `assigned_to` 须指向同一个 Agent，`agent_session_id` 指向这条 Hub 的会话记录。

V1 执行库中已绑定会话的任务；V2 提交时传该字段即可。省略该字段按该平台的一次性方式执行。Windows Runtime 当前为每个任务新建一个原生会话，不接受 `agent_session_id`。

工作目录必须已存在，原生会话 ID 不能为空或以 `-` 开头。`agent_session_id` 是 Hub 库内的正整数 ID，不是原生 CLI 的字符串 ID。常驻服务按平台和原生会话串行执行。同一会话有多个本地绑定时，也不要在 Hub 之外并发修改它。

## Windows Runtime

每个 Runtime 任务在服务启动目录建立新的会话，任务结束后不跨任务常驻。`POST /tasks` 和 `task.submitDag` 都可选择 Runtime Agent。Codex app-server 使用只读沙箱，不批准工具审批。OpenCode 需要支持 `serve --stdio` 的可执行文件。两者等待完成或空闲的时间预算为 30 分钟，与客户端的 `--timeout` 分开。

| 平台 | 补充当前轮 | 排入下一轮 |
| --- | --- | --- |
| Codex app-server | 已验证在同一 turn 追加 | 不支持 |
| OpenCode serve | 不支持 | 已验证在同一进程、同一会话排到下一轮 |
| Qoder | 不支持 | 不支持 |
| WorkBuddy | 不支持 | 不支持 |

[`task.appendMessage`](API.md#追加消息) 中，Codex 用 `append_current_turn` 补充当前轮；OpenCode 用 `queue_for_next_turn` 在同一会话排入下一轮。两种意图不互相替代。V1 和 Linux 只支持表中的一次性调用，Linux 不注册这个追加方法。
