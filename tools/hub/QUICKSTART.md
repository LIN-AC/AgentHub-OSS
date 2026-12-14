# Quickstart：从空目录跑通一批任务

## 准备

从空目录开始，按 [README 第 1 至 3 步](../../README.md#1-构建)构建、初始化新库并启动服务。这里用两个有依赖的任务替代第 4 步的单任务。若服务已在运行，直接复用，**不要再初始化或另开实例**。

- 终端 A 在 `$HOME/AgentHubQuickstart-work` 运行 `serve`。终端 B 留在仓库根目录。私有状态目录 `$HOME/AgentHubQuickstart` 不在 CLI 工作区内。
- 初始化用 `--enable-dag`，启动用 `AGENT_HUB_AUTH_MODE=sqlite`。使用旧库时先看[启用 DAG](../../database/README.md#为已有库启用-dag)，包括迁移 `008`。
- 默认端口示例为 `18765`，两个任务都交给 [Agent 样板](agents.example.json) 中的 `1`。按实际端口和 Agent ID 修改下文命令及 JSON。示例会实际调用两次 CLI，可能消耗额度。

## 提交两项任务

在终端 B 将以下 UTF-8 JSON 保存为 `$HOME/AgentHubQuickstart/dag.json`。`check` 虽写在前面，也要等 `prepare` 成功结算才会派发。依赖只控制顺序，不转交输出。

```json
{
  "tasks": [
    {
      "key": "check",
      "assigned_to": 1,
      "title": "quickstart-check",
      "instruction": "Reply only CHECK.",
      "depends_on": ["prepare"]
    },
    {
      "key": "prepare",
      "assigned_to": 1,
      "title": "quickstart-prepare",
      "instruction": "Reply only PREPARE."
    }
  ]
}
```

从项目根目录运行（PowerShell 或 Bash）。`dag-wait.json` 是客户端将要创建的清单，每批使用新的文件名。

```text
python -B tools/hub/hub.py submit "$HOME/AgentHubQuickstart/dag.json" --wait --admin-token-file "$HOME/AgentHubQuickstart/admin.token" --reader-token-file "$HOME/AgentHubQuickstart/task-reader.token" --manifest "$HOME/AgentHubQuickstart/dag-wait.json" --port 18765 --timeout 120
```

## 查看结果

命令会先保存清单，再用只读令牌查询。成功时退出码为 `0`，`outcome` 为 `success`。按 `key` 检查两条记录：`prepare` 和 `check` 都应为 `FINISHED`，`result_summary` 分别是 `PREPARE` 和 `CHECK`。任务的编号及输出排列不表示执行顺序。

## 继续等待

已经生成 `dag-wait.json`，但等待超时或客户端退出时执行：

```text
python -B tools/hub/hub.py wait --manifest "$HOME/AgentHubQuickstart/dag-wait.json" --token-file "$HOME/AgentHubQuickstart/task-reader.token" --port 18765 --timeout 120
```

还没有清单时，按[提交恢复](README.md#提交恢复)处理。不要通过更换清单路径来重试同一批。确认任务结束后可在终端 A 按 Ctrl+C 结束服务。

如需在调用方验收本地文件，在提交或续等命令加入 `--include-execution`。按[业务产物验收示例](README.md#业务产物验收)在 CLI 工作区预先指定产物路径与预期 SHA-256，并用同代次的已结算成功回执验收。计划与回执留在调用方私有目录。验收通过后再提交依赖验收结果的下一批。
