# Agent Hub：AGENT 接手指南

先读 [AGENTS.md](AGENTS.md) 的协作规则，再用本文理解真实调用链，最后按 [CODE_REVIEW.md](CODE_REVIEW.md) 自审。使用流程见 [README](README.md)，请求示例见 [API](docs/API.md)。

接任务先核对 `git status`、本地 `main` 和待改范围。每项独立任务从最新本地 `main` 开独立分支和 worktree。提交、合并或推送须经维护者明确授权。

## 按调用链阅读源码

V2 的 `POST /tasks` 单任务入口和 V2.1 的 `POST /rpc` 入口都在同一个 `agent_hub serve` 中。`task.get` 查询任务，启用 DAG 的 SQLite 鉴权服务才允许管理员调用 `task.submitDag`。V1 是独立的一次性入口。

### 先读哪几个文件

| 想弄清什么 | 从哪里读 |
| --- | --- |
| 启动与 HTTP | [agent_hub.cpp](src/agent_hub.cpp) 区分 `serve` 和 V1；[http_server.cpp](src/http_server.cpp) 负责连接；[task_http_server.cpp](src/task_http_server.cpp) 和 [task_http_json.cpp](src/task_http_json.cpp) 处理路由、请求解析、状态码和响应格式。 |
| JSON-RPC 与权限 | [task_rpc.cpp](src/task_rpc.cpp) 处理 RPC 信封和方法分发，[hub_authorization.cpp](src/hub_authorization.cpp) 校验调用方凭证；`task.get` 调用 `TaskCoordinator::query()`，`task.submitDag` 调用 `TaskCoordinator::submit_batch()`。 |
| 什么时候派发 | [task_scheduler.cpp](src/task_scheduler.cpp) 管理派发顺序和资源占用。[task_coordinator.cpp](src/task_coordinator.cpp) 处理提交，并通过 `mark_running` 和 `save_result` 协调数据库回执。 |
| 谁写 SQLite | [task_database_executor.cpp](src/task_database_executor.cpp) 管理 SQLite 线程和命令队列，[task_database.cpp](src/task_database.cpp) 编排持久化和事务边界。[task_repository.cpp](src/task_repository.cpp) 管理任务、执行记录和依赖边的 SQL，[agent_session_repository.cpp](src/agent_session_repository.cpp) 负责会话绑定。新库看 [schema.sql](database/schema.sql)。 |
| 怎么执行和续会话 | [cli_worker_pool.cpp](src/cli_worker_pool.cpp) → [task_execution.cpp](src/task_execution.cpp) → [cli_adapter.cpp](src/cli_adapter.cpp)。`resolve_cli_invocation()` 在适配层选择一次性 CLI 或 Runtime；Coordinator 只取能力和入口，Worker 使用已选入口。适配器负责模型、工作目录和原生续接参数。一次性进程实现分在 [Windows](src/cli_process_windows.cpp) 和 [Linux](src/cli_process_linux.cpp)。 |

Agent 配置只在启动时读取一次，不在运行中修改或写回。V2 的唯一只读配置表由 `TaskCoordinator` 持有，Worker 只接收本次执行所需的平台和模型。V1 把启动配置交给 `TaskDispatcher` 只读持有，不启动常驻线程。

### V1 / V2 共享的单任务执行

V1 一次性 CLI 分发和 V2 常驻 HTTP 服务保留各自入口。各自的分发流程负责 Agent/Session 校验并决定何时执行。两边在 [task_execution.cpp](src/task_execution.cpp) 共用 Prompt 组装和结果处理，V2 Worker 可以选择一次性 CLI 或 Windows 原生 Runtime。执行层只处理本次任务，终态持久化仍由各自分发流程负责。

V1 同步写状态，按需读取单个会话绑定，完成后仅对仍匹配的绑定推进时间。V2 由协调器抢占、异步结算和按代次核对，暂时性结算失败只补写、不重跑 CLI。

### V2 单任务流程与 V2.1 批次屏障

`TaskCoordinator` 在同一协调线程中处理提交、派发和结算回执。实线是单任务主路径，虚线是**已经实现**的同批 DAG 屏障路径，不是待开发项。V1 不走此图。前置任务只有成功提交终态后才会打开下游屏障。

```mermaid
flowchart TD
    U["用户 / 调用方"] --> H["POST /tasks：V2 单任务"]
    H --> T["TaskCoordinator 任务调度"]
    T <--> D[("SQLite：PENDING / RUNNING")]
    T -->|RUNNING 落库后派发| W["Worker + 原生 CLI 适配器"]
    W --> R["TaskCoordinator 回收结果"]
    R --> S[("SQLite：FINISHED / FAILED + 结果")]
    S --> Q["调用方 GET / task.get 查询；hub wait 在客户端轮询"]
    I["POST /rpc → task.submitDag（V2.1） / 进程内批量入口"] -.-> V["TaskCoordinator::submit_batch"]
    V -.-> K{"入队前校验依赖并用 Kahn 判环"}
    K -. 有环 .-> X["拒绝整次提交，不落库、不入队"]
    K -. 无环 .-> P[("同一事务保存任务和依赖边")]
    P -. 提交后，仅无未满足依赖的任务 .-> T
    R -. 前置任务成功结算 .-> F[("同一事务写终态并删除已满足的依赖边")]
    F -. 提交后，放行无剩余依赖的后续任务 .-> T
```

- **已实现：** 同一 `serve` 进程内，同一原生会话互斥；忙会话不会挡住其他可运行任务。Worker 不直接读写 SQLite。原生 CLI 可续接已有绑定，Qoder 一次性 CLI 已验证可回原会话；这不等于自动唤醒。
- **目前的缺口：** `parent_task_id` 只表达关联，不代表依赖已满足。启动不恢复历史队列；`task_events`、`outbox`、`artifacts` 目前是占位表。没有持久唤醒；业务产物验收由调用方独立完成，不是 Hub 调度条件。正常运行的结果补写依赖内存，不能当作重启能找回结果的保证。`task_runs` 只记录执行已结束但主表未能结算的那一次执行，不保存输出正文；整库都写不进去时连这条记录也落不了，只能在当前进程内保留「结果未知」，重启后丢失。

### 开发时守住这些边界

1. **分层和线程：** HTTP 负责 HTTP/JSON，TaskCoordinator 决定派发，SQLite 线程独占连接，Worker 只负责 CLI。不要把阻塞执行、平台参数或 SQLite 连接塞回 HTTP / TaskCoordinator。区分 Worker 空位与会话占用，按原生会话序列化。
2. **状态和恢复：** `202` 是已接收，不是成功；现有 `FINISHED` 是调用完成，不是业务验收。当前抢占有 `PENDING` 条件；V2 终态写回按 `task_id` 和当前 `execution_id` 匹配。结果未知和旧进程是否已经退出是两件事。不要同时对同一个库运行 `serve` 和 V1 分发；V1 也会分发历史 `RUNNING` / `FAILED`。
3. **验收顺序：** 先用临时库和假 Worker 验证旧执行迟到不覆盖新执行、同会话忙时不抢跑。再验暂时性结算错误只补写、不重跑 CLI。改到原生会话续接时，再用已支持续接的 CLI 小范围实测。
4. **提交和运行环境：** 先读 [AGENTS.md](AGENTS.md)，在自己的分支小步改、逐步验证。用新建临时库跑测试；已有库迁移看 [数据库说明](database/README.md#旧库迁移)，不在生产库试。不要提交数据库实例、日志、构建产物或凭据。正式执行路径过滤 `AGENT_HUB_TOKEN` 和 `AGENT_HUB_CALLER_CONFIG`，其余环境仍会继承；不要从带无关密钥或桌面注入变量的环境启动。

## V2 执行架构

`agent_hub serve` 由主线程运行 HTTP 服务，另起一个任务协调线程（`TaskCoordinator`）、一个 SQLite 线程和一组 CLI Worker。

```text
客户端 ←─ HTTP 请求 / 响应 ─→ HTTP 服务（主线程）
                                ↕ 提交、查询 / 回执
                           TaskCoordinator 任务协调线程
                             ├─↔ SQLite 线程：读写请求 / 回执
                             └─↔ Worker Pool：任务 / 执行结果
                                      └─→ 平台 CLI
```

- **HTTP 主线程**串行处理接入、路由和普通响应；活跃消息追加的原生回执由独立响应线程等待。向 TaskCoordinator 提交任务对象，按业务结果生成 HTTP 状态码和 JSON。`POST /tasks` 在任务落库并进入调度队列后返回 `202`，`GET /tasks/{task_id}` 返回已持久化的任务状态。
- **TaskCoordinator 任务协调线程**通过 `TaskScheduler` 管理待执行队列、到期抢占重试、Worker 空位、执行代次和原生会话占用。有空位时先派发到期重试，独立任务可以越过会话正忙的任务。等 `RUNNING` 落库后才把任务交给 Worker。同一平台的同一原生会话不并行执行，即使它有多个本地绑定。抢占遇到暂时性数据库错误时归还 Worker，保留原代次和会话占用，由 TaskCoordinator 安排退避。
- **SQLite 线程**独占连接，通过各自的 Repository 访问任务和会话。Repository 负责 SQL、参数绑定和结果映射，SQLite 外键在插入任务时校验父任务引用。
- **Worker Pool**：只执行平台 CLI 并把结果交回 TaskCoordinator，不直接访问数据库。CLI 结束后 TaskCoordinator 释放 Worker 空位，再请 SQLite 线程写回终态。终态写回成功后解除原生会话占用；暂时性写回错误只补写结果，补写期间保留会话占用；永久错误放弃补写并解除占用，不重跑 CLI。

同一数据库只应由一个常驻实例调度，程序不按数据库文件强制单实例。

### 数据库失败时的处理

按 SQLite 主错误码区分写入成功、零行匹配、锁争用和永久错误，只有明确可恢复的故障才退避重试：

| 结果 | 抢占 `RUNNING` | 结算写回 |
| --- | --- | --- |
| 写入成功 | 交给 Worker 执行 | 解除原生会话占用 |
| 零行匹配 | 任务已不是 `PENDING`（或行已不存在），交还空位和会话 | 任务行已不存在或执行代次已变，放弃补写并交还本次占用 |
| 锁争用（`SQLITE_BUSY` / `SQLITE_LOCKED`） | 释放空位、保留会话，退避后重新抢占 | 只补写结果，不重跑 CLI |
| 永久错误（约束、只读、损坏、磁盘满等） | 不重试，不启动 CLI；尝试将仍为 `PENDING` 的任务记为 `FAILED` 并记录原因，然后交还空位和会话 | 不重试，报告结算失败 |

退避间隔按 1、2、4、8、16 秒递增并封顶在 16 秒；封顶的是间隔而不是次数，永久错误不会进入这条路径。

`POST /tasks` 通过 `TaskDatabase::create_task()` 管理最外层事务，确认提交后才允许入队。DAG 在自己的批量事务内直接调用 Repository 的插入保存点，不嵌套单任务事务。

条件抢占和它附带的 `task_runs` 清理在同一个短事务里完成，任一步失败都一起回滚，提交成功才把任务交给 Worker。否则任务会停在 `RUNNING` 而 CLI 从未启动，查询还会因为残留的旧记录误报已执行。

抢占时把当前执行代次写进 `tasks.execution_id`。结算写回按 `task_id` 加 `execution_id` 匹配，匹配不到行就放弃，不覆盖新执行的结果；原生会话占用也记录占用它的执行代次，释放时只有当前占用者才能解除，迟到的旧回报放不掉新执行正占着的会话。

进入 Coordinator 已有的内部关停流程后，就绪队列里尚未启动的任务会归还会话占用，再等待在途工作退出。当前 `serve` 尚未把 Ctrl+C / SIGTERM 接入这条收尾路径。

只在主表仍为 `RUNNING` 时才提示，并且按 `task_id` 加当前 `execution_id` 匹配：数据库记录和进程内状态都只认当前这一次执行留下的，旧代次的提示不展示。应用 `004` 后 `execution_id` 仍为空的旧任务保留按 `task_id` 取最近一条的既有提示。代次取自同一条查询，不另外查库。读库本身失败时返回 HTTP `500`，服务继续运行。

主表更新失败后，程序先结束失败的事务，再单独写 `task_runs` 记录，避免记录跟着失败的事务一起卷回。记录只保存 `task_id`、`execution_id` 和 CLI 调用结果，不复制 `tasks` 的业务约束，也不保存输出正文。

`task.get` 的 `include_execution: true` 返回同次查询的结构化回执。Repository 用同一读事务匹配当前代次；Coordinator 只以同一任务和代次补充进程内未知状态；RPC 只做序列化。V1 写入状态时清除旧代次。默认查询、DAG 放行和库结构不变；[产物验收](tools/hub/README.md#业务产物验收)由调用方在 CLI 工作区之外保留计划和回执，核对工作区产物。

## V2.1 同批 DAG 屏障

`TaskCoordinator::submit_batch` 接收 `TaskBatchEntry {key, task, depends_on}`。成功返回的任务 ID 与输入顺序一致。批内 key 唯一且非空，依赖只引用同一批的 key，重复引用按一条边处理。Kahn 仅判环，`parent_task_id` 仍是普通任务关联。

任务和未满足的依赖边在同一事务提交。Coordinator 将阻塞任务保留在内存，边全部满足前它们不进入 Scheduler，也不占 Worker 或会话。当前代次的 `FINISHED` 与删边在同一事务提交，提交失败时两者都回滚。锁争用沿用当前代次补写。失败、旧代次和独立的 `task_runs` 记录均不放行。

`task.submitDag` 复用同批调度规则，启用步骤和请求格式见[提交同批 DAG](docs/API.md#提交同批-dag)。重启后不会补派历史任务。跨批引用、失败传播、自动重跑和会话自动唤醒仍留待后续。

## CLI 适配与消息追加

新增一次性 CLI 在 [cli_adapter.cpp](src/cli_adapter.cpp) 的 `find_cli_adapter()` 登记；V2 运行时能力统一在 `resolve_cli_invocation()` 解析，别在 Coordinator 或初始化脚本复制平台注册表。Windows Runtime 由 [task_cli_runtime_windows.cpp](src/task_cli_runtime_windows.cpp) 管理本次执行，原生协议见 [Codex](src/codex_app_server_runtime.cpp) 和 [OpenCode](src/opencode_session_runtime.cpp) 适配。V1 只共享一次性执行逻辑；Linux 无 Windows Runtime 消息追加入口。

Worker 持有活跃 Runtime 和追加入口，结算前撤下入口并等在途追加回执。OpenCode 等原生会话空闲和已受理队列清空后，以最新完整助手答复结算。Codex 依据当前轮原生完成事件结算。HTTP 接入时绑定已发布的执行，出队时只复核这一次执行。接入时尚未发布或出队前已撤下均返回 `-32004`。追加请求按接入顺序在独立线程等待原生回执，期间 HTTP 仍可接收其他查询和提交。等待队列满时返回 HTTP `503`，该请求尚未发送给 CLI。追加回执只确认消息是否受理，任务状态仍通过 `task.get` 查询。

用户请求格式见 [追加消息](docs/API.md#追加消息)。

## 项目约束

1. 头文件和实现类分开
2. 禁止 Hub 在运行中修改 `agents` 表。初始化脚本只在启动前导入配置
3. 禁止删除 `tasks` 表
4. 调度队列与占用由所属模块在内存管理；必须先持久化的状态和事务边界不能绕过。
5. 命名规范参照目前的命名风格
6. 头文件注释写明文件的功能和约束

### 强制编码约束

以下是代码审查的硬性检查项，未经项目维护者明确批准不得例外。

1. **禁止静态成员函数。** 数据访问和业务逻辑必须通过负责该职责的对象实例调用，不得绕过 Repository、Database 等对象的初始化、状态和生命周期。无状态的纯辅助函数可以保留为普通函数，但不能用它们另开一条业务或数据访问路径。
2. **禁止全局可变变量。** 命名空间或文件作用域的可变变量（含匿名命名空间）同样禁止。允许不可变的编译期常量，例如默认路径和字符串，不需要包装成函数。不得以全局单例或函数内 `static` 可变变量藏共享状态。状态归所属对象管理，依赖通过构造函数显式传入，跨模块通过明确的接口或对象引用协作。
3. **SQLite Statement 统一使用局部 RAII。** 每次数据库操作在局部作用域持有 `sqlite3_stmt` 的 RAII 封装，离开作用域时自动调用 `sqlite3_finalize`，包括提前返回和出错路径。Repository 不再以成员变量保存 Statement 句柄或其所有者，业务方法也不得手动释放已由 RAII 持有的句柄。

## 下一步实现候选

当前 Windows 可信本机试用链路已跑通。是否要做下面的扩展，取决于实际使用反馈，不必把它们都塞进同一轮。

| 如果目标是 | 可独立验收的下一小步 |
| --- | --- |
| 把 Hub 交给服务管理器 | 把正常停机信号接到 `serve`：先停入口，再让 Coordinator、Worker 和 SQLite 完成已有回执。历史队列恢复是另一项任务。 |
| 调用方离线后仍能拿到结果或唤醒父 Agent | 单独设计持久回执：终态先落库，再交付；忙时保留待交付项。`hub wait` 不负责这条链。 |
| 向已有原生会话补充消息 | 对各平台分别验证续接、活跃轮和失败语义，再扩展当前的一任务一会话 Runtime。 |

DAG 提交幂等已支持（见 [API](docs/API.md#幂等提交与续接)）。如果下一步要做无人值守的小闭环，建议先补正常停机；幂等重放只找回回执，不恢复队列。跨任务常驻的 Runtime 是独立的生命周期改造。

永久失败不会放行后继；目前仍保留阻塞后继的内存载荷。长驻治理可以设计安全回收，但不能为回收删掉 SQLite 中的任务或依赖边。Windows Runtime 退出未确认现在只记诊断，尚不构成退出证明。

## 验收记录与复测

- **Windows：** 构建与临时库回归覆盖新库初始化、REST、RPC、DAG、幂等提交、执行回执、只读等待、授权与凭证隔离，以及提交锁争用、旧库 ID 和 Unicode 数据库路径。测试使用假 CLI，不代表所有平台模型都已登录或实测。
- **Windows Runtime：** 原生验证覆盖 Codex 当前轮追加和 OpenCode 下一轮排队。独立工具中的 Qoder 验证不表示 Hub 支持 Qoder 追加。
- **Linux：** 既有验证覆盖构建和假 CLI 子进程的环境过滤，不等于在本次发行版上验证了所有真实平台或完整 Quickstart。

复测从仓库根目录运行，使用新构建目录中的可执行文件、临时 SQLite 库和假 CLI，不接触生产实例。将下列占位符替换为实际的可执行文件路径。编译假 CLI 需让对应平台工具链可用。

```text
# Legacy 和 SQLite 鉴权、凭证隔离（Windows / Linux）
python -B tests/hub_authorization_http.py <agent_hub 可执行文件路径>

# Windows：旧 REST / 调度及 RPC 查询
python -B tests/windows_scheduler_http.py <agent_hub.exe 路径>
python -B tests/windows_task_rpc.py <agent_hub.exe 路径>

# Windows：进程内 DAG，脚本自行构建测试目标
python -B tests/windows_task_dag.py --phase all

# Windows：RPC DAG 提交和 V1 隔离
python -B tests/windows_task_submit_dag.py <agent_hub.exe 路径>
```

进程内 DAG 回归直接测试协调器的批量入口。RPC DAG 回归用临时库覆盖默认关闭和离线启用后的行为。

```text
# 新库初始化：离线单测
python -B tests/hub_init_test.py -v
python -B tests/hub_submit_wait_test.py -v

# hub wait：客户端单测及 Windows 集成验收
python -B tests/hub_wait_test.py -v
python -B tests/windows_hub_wait.py <agent_hub.exe 路径>
python -B tests/windows_hub_submit_wait.py <agent_hub.exe 路径>
python -B tests/windows_dag_idempotency.py <agent_hub.exe 路径>

# Windows：执行回执与业务产物验收
python -B tests/windows_execution_receipt.py <agent_hub.exe 路径>

# Windows：临时 Hub 的任务执行和消息追加
python -B tests/windows_runtime_rpc.py <agent_hub.exe 路径>

# Windows 独立 Runtime：脚本自行构建验收工具，默认只跑假 CLI
python -B tests/cli_runtime_append.py
```
