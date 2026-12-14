# Agent Hub

Agent Hub 在本机调用已配置的原生 CLI，按依赖顺序执行任务，并把结果存入 SQLite 供调用方查询。

## 1. 构建

下载并解压源码，或克隆仓库。在项目根目录打开两个终端。准备 CMake 3.28+、C++17 工具链、SQLite 3.35+ 开发文件和带 `sqlite3` 的 Python 3.9+。下文的 `python` 可换为 `python3`。

**Windows · PowerShell**：将 MinGW-w64 的 `g++`、`mingw32-make` 和配套 SQLite 运行库放在 `PATH` 上。

```powershell
cmake --preset agent_hub
cmake --build out/build/agent_hub --target agent_hub -j2
```

**Linux · Bash**：Ubuntu 需要 `build-essential cmake libsqlite3-dev libssl-dev python3`。

```bash
cmake --preset linux
cmake --build out/build/linux --target agent_hub -j2
```

CMake 3.20–3.27 不用 preset：Windows 把第一条命令换成 `cmake -S . -B out/build/agent_hub -G "MinGW Makefiles"`，Linux 换成 `cmake -S . -B out/build/linux`。

## 2. 配置 CLI 并初始化

在终端 A 安装并登录要用的 CLI，确认可从 `PATH` 直接运行。下例使用 [Qoder 样板](tools/hub/agents.example.json)（`qoderclicn`、Agent `1`）。换用 Codex、WorkBuddy 或 Windows OpenCode 时，按[平台配置](docs/PLATFORMS.md)复制并修改样板，再把 `--agents` 指向副本。不要在配置里写密钥。

从无多余密钥的终端运行。选择私有、未同步的父目录，确认下面的两个目标目录都不存在。已有库请走[升级流程](database/README.md#旧库迁移)。

```text
python -B tools/hub/init_db.py --agents tools/hub/agents.example.json --output-dir "$HOME/AgentHubQuickstart" --enable-dag
```

成功后，`AgentHubQuickstart` 中有 `agent_hub.sqlite3`、`admin.token` 和 `task-reader.token`。这一步不调用模型。把这三份文件留在私有目录，另建空目录作为 CLI 工作区。

## 3. 启动服务

在终端 A 运行与你的平台对应的一段。一个数据库只启动一个实例。

**Windows · PowerShell**

```powershell
$exe = (Resolve-Path .\out\build\agent_hub\agent_hub.exe -ErrorAction Stop).Path
$state = "$HOME/AgentHubQuickstart"
$work = New-Item -ItemType Directory -Path "$HOME/AgentHubQuickstart-work" -ErrorAction Stop
$env:AGENT_HUB_AUTH_MODE = 'sqlite'
Push-Location $work.FullName
try { & $exe serve "$state/agent_hub.sqlite3" 18765 2 } finally { Pop-Location }
```

**Linux · Bash**

```bash
exe="$PWD/out/build/linux/agent_hub"
state="$HOME/AgentHubQuickstart"
work="$HOME/AgentHubQuickstart-work"
mkdir -m 700 "$work" && (cd "$work" && AGENT_HUB_AUTH_MODE=sqlite "$exe" serve "$state/agent_hub.sqlite3" 18765 2)
```

等终端 A 打印 `HTTP listening on http://127.0.0.1:18765` 再继续。如果端口已占用，换一个空闲端口，同时改下方的 `--port`。

## 4. 提交并等待

在终端 B 将以下 UTF-8 JSON 保存为 `$HOME/AgentHubQuickstart/hello.json`。示例会实际调用一次 CLI，可能消耗额度。要试两个有依赖的任务，可直接改做 [DAG 示例](tools/hub/QUICKSTART.md#提交两项任务)。

```json
{"tasks":[{"key":"hello","assigned_to":1,"title":"hello","instruction":"Reply only OK."}]}
```

从项目根目录运行（PowerShell 或 Bash）：

```text
python -B tools/hub/hub.py submit "$HOME/AgentHubQuickstart/hello.json" --wait --admin-token-file "$HOME/AgentHubQuickstart/admin.token" --reader-token-file "$HOME/AgentHubQuickstart/task-reader.token" --manifest "$HOME/AgentHubQuickstart/hello-wait.json" --port 18765 --timeout 120
```

`outcome` 为 `success`、任务为 `FINISHED` 时，查看 `result_summary` 是否为 `OK`。如果等待超时，保留清单，**只查结果，不重新提交**：

```text
python -B tools/hub/hub.py wait --manifest "$HOME/AgentHubQuickstart/hello-wait.json" --token-file "$HOME/AgentHubQuickstart/task-reader.token" --port 18765 --timeout 120
```

清单还没生成就断开时，按[提交恢复](tools/hub/README.md#提交恢复)操作。确认所有任务结束后，在终端 A 按 Ctrl+C 停止服务。

## 文档

- [DAG 快速入门](tools/hub/QUICKSTART.md) · [提交、等待与产物验收](tools/hub/README.md) · [HTTP 与 JSON-RPC](docs/API.md)
- [平台与会话](docs/PLATFORMS.md) · [凭证与运行限制](docs/AUTH.md) · [数据库、迁移与 V1](database/README.md)
- [开发接手](AGENT_HANDOFF.md) · [协作规则](AGENTS.md) · [代码审查](CODE_REVIEW.md)

[版权、许可证与致谢](NOTICE.md)
