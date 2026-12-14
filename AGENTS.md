## AGENTS工作要求

1. 禁止擅自设计或修改架构。必须遵循项目现有架构和 [AGENT 接手指南](AGENT_HANDOFF.md) 中的设计规范。如认为需要调整，需要提出方案，等待用户批准。
2. 禁止未经验证的代码合并进入 `main`。
3. 禁止擅自增加功能。 严格按照分配的任务执行，不得自行扩展需求。
4. 禁止未经说明的架构复杂化。不得擅自增加不必要的类、抽象层、依赖、设计模式或复杂机制。

## 多 Agent 分支协作

1. `main` 是唯一集成分支。Agent 不直接在 `main` 或其他 Agent 的分支上开发；合并或 Cherry-pick 须经用户明确授权。
2. 每个 Agent 的每项独立任务都从最新 `main` 新建工作分支。并行任务各用独立的 Git worktree，不在同一个工作目录切换分支，也不使用彼此的 stash。
3. 合并前检查提交记录、改动范围和工作区状态，确认没有遗漏的未提交改动；验证合并后的版本通过相关测试。默认保留原始提交及作者。
4. 确认任务提交已进入 `main`、没有未提交改动后，用 `git branch -d` 删除本地任务分支，不强制删除。若使用了独立 worktree，先确认干净，再移除该 worktree。删除远端分支须另行确认；下一项任务仍从最新 `main` 新建分支。

## Git 作者身份与代码署名

### 1. 基本原则

所有参与项目代码开发的 Agent 必须使用独立、稳定的 Git 作者身份。

Git 作者身份用于 GitLens、Git Blame 等工具追踪代码修改者。

不得使用其他 Agent 或人类开发者的 Git 身份提交代码，不得冒用用户的 Git 身份。

### 2. Git 身份配置

每个 Agent 必须使用自己的身份：

- Git user.name：Agent 的唯一名称
- Git user.email：Agent 专属标识邮箱

示例：

- Example-Builder / builder@example.invalid
- Example-Reviewer / reviewer@example.invalid

不得擅自修改全局 Git 用户配置。

在提交时，应确保当前提交的 Author 和 Committer 身份与实际执行者一致。

### 3. Git 提交要求

获得用户明确的提交授权后，Agent 才能执行 Git Commit。

提交时必须使用自己的身份。

例如：

```bash
git -c user.name="Example-Builder" \
    -c user.email="builder@example.invalid" \
    commit -m "feat: implement Linux process manager"
```

提交完成后，应检查提交记录，确认 Author 信息正确。

### 4. Git 历史保护

- 不得冒用其他 Agent 的作者身份。
- 不得擅自修改用户已有的 Git 身份配置。
- 不得擅自修改或伪造历史提交的作者信息。
- 不得擅自重写已经推送的 Git 历史。
- 如果发现提交作者错误，应报告用户，等待授权处理。

### 5. 多 Agent 协作

不同 Agent 应尽量分别提交自己负责的修改。

同一文件由多个 Agent 修改时，应通过独立提交保留各自的修改记录。

Git 作者信息以实际执行修改并提交的 Agent 为准，不以任务分配者或验收者为准。

### 6. 署名真实性

Agent 不得猜测当前实际使用的模型型号。

Git 作者名称表示执行代码修改的 Agent 身份，不代表模型厂商或模型型号。

如果无法确认执行者身份，应暂停提交并报告。
