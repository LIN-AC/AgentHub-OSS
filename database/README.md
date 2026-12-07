# 数据库说明

## 初始化开发库

仅用于创建新库，不用于迁移已有库。先确认目标文件不存在；以下示例从项目根目录运行。

PowerShell：

    Get-Content -Raw .\database\schema.sql | sqlite3 -bail .\database\agent_hub.sqlite3

Bash：

    sqlite3 -bail database/agent_hub.sqlite3 < database/schema.sql

脚本按现有数据库结构建表，不导入 Agent 配置、任务、会话或其他数据。首次调度前需自行配置 agents。历史迁移脚本只用于升级旧库，不要对新库重复执行。

## 原设计笔记

以下保留早期设计记录；实际字段和约束以 schema.sql 为准。

| 表名        | 职责                       | 优先级 |
| ----------- | -------------------------- | ------ |
| agents      | Agent 注册、平台、调用接口 | P0     |
| tasks       | 任务本身及当前状态         | P0     |
| task_runs   | 每次实际执行及重试记录     | P0     |
| task_events | 任务状态变化记录           | P1     |
| outbox      | 待发送的跨平台通知         | P0     |
| knowledge   | 共享知识、事实、决策       | P1     |
| artifacts   | 实验报告、模型、文件索引   | P1     |

## 1. Agent 管理

>agents —— Agent 注册表

| 字段         | 类型    | 用途                      |
| ------------ | ------- | ------------------------- |
| agent_id     | TEXT    | 唯一标识,主键             |
| name         | TEXT    | 名称                      |
| platform     | TEXT    | Qoder、WorkBuddy 等       |
| invoke_type  | TEXT    | API、CLI、Webhook、Manual |
| endpoint     | TEXT    | 调用地址                  |
| capabilities | TEXT    | 能力描述 JSON             |
| enabled      | INTEGER | 是否启用0,1               |

2. 任务管理
这是整个数据库最重要的部分。

>tasks —— 任务表

| 字段           | 类型    | 用途          |
| -------------- | ------- | ------------- |
| task_id        | INTEGER | 唯一标识,主键 |
| title          | TEXT    | 任务标题      |
| instruction    | TEXT    | 任务指令      |
| created_by     | INTEGER | 创建者        |
| assigned_to    | INTEGER | 执行 Agent    |
| status         | TEXT    | 任务状态      |
| priority       | INTEGER | 优先级        |
| parent_task_id | TEXT    | 父任务        |
| input_json     | TEXT    | 输入参数      |
| result_summary | TEXT    | 执行结果      |
| error_summary  | TEXT    | 错误信息      |
| created_at     | INTEGER | 创建时间      |
| updated_at     | INTEGER | 更新时间      |
| finished_at    | INTEGER | 完成时间      |

## 3. 知识管理
>这是替代部分 MD 文档的地方。knowledge —— 知识库

| 字段           | 类型    | 用途           |
| -------------- | ------- | -------------- |
| knowledge_id   | INTEGER | 主键           |
| category       | TEXT    | 类型           |
| title          | TEXT    | 标题           |
| content        | TEXT    | 内容           |
| status         | TEXT    | 状态           |
| source_task_id | TEXT    | 来源任务       |
| supersedes_id  | INTEGER | 被替代的旧记录 |
| approved_by    | TEXT    | 审批者         |
| created_at     | TEXT    | 创建时间       |
| updated_at     | TEXT    | 更新时间       |

分类建议：
- fact：已验证事实
- decision：正式决策
- constraint：项目约束
- procedure：操作流程
状态建议：
- proposed：待审核
- active：当前有效
- superseded：已被新内容替代
- rejected：已拒绝
- archived：已归档
****
**知识库的自动写入规则**
这是最需要认真设计的部分。
| 内容               | 入库方式     | 生效方式 |
| ------------------ | ------------ | -------- |
| 有证据的已验证事实 | 自动         | 立即生效 |
| 没有证据的事实声明 | 暂存         | 待审核   |
| 正式决策           | 自动提交提案 | 园长批准 |
| 项目约束           | 自动提交提案 | 园长批准 |
| 已验证操作流程     | 自动         | 立即生效 |
| 灵感、猜测、闲聊   | 不保存       | 不适用   |

## agent_session

字段
- session_id INTEGER PRIMARY KEY：Agent Hub 的本地会话 ID。
- agent_id INTEGER：外键 → agents.agent_id。
- external_session_id TEXT：平台 CLI 的原生会话 ID，和本地主键分开。
- workspace TEXT：对应的项目工作目录。
- parent_session_id INTEGER：自引用外键 → agent_sessions.session_id，记录派生来源。
- created_at、`updated_at`、`last_used_at`：均为 INTEGER，分别记录创建、更新和最近使用时间。
- tasks.agent_session_id INTEGER：外键 → agent_sessions.session_id。
分发和约束
分发器拿本地 session_id，通过 AgentSessionRepository 取出 AgentSession，交给平台适配器。适配器负责用原生会话 ID 和工作目录拼 CLI 参数，决定新建还是续接；分发器不用知道各家的参数。同一会话别并发恢复或写入，这条放在调度层做。|
