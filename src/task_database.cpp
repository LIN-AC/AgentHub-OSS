#include "task_database.hpp"

#include <exception>
#include <iostream>
#include <utility>

#include "agent_hub_error.hpp"
#include "agent_repository.hpp"

namespace
{
void execute_transaction(Sqlite &sqlite, const char *sql)
{
    const auto statement = sqlite.prepare_statement(sql);
    sqlite.step_statement(statement.get());
}

void roll_back_transaction(Sqlite &sqlite, const char *operation)
{
    try
    {
        sqlite.end_failed_transaction();
    }
    catch (const std::exception &error)
    {
        std::cerr << "Cannot roll back " << operation << ": " << error.what() << '\n';
    }
}
}

TaskDatabase::TaskDatabase(const std::filesystem::path &database)
try
    : sqlite_(database),
      tasks_(sqlite_, TaskRepository::PendingTasks::SKIP),
      sessions_(sqlite_, AgentSessionRepository::SessionCache::SKIP)
{
    sqlite_.enable_foreign_keys();
}
catch (const AgentHubError &error)
{
    throw AgentHubError("Database initialization failed", error);
}
// TaskDatabase 只编排持久化操作；SQL 及 task/task_runs 的结构校验归 TaskRepository。
std::unordered_map<int, Agent> TaskDatabase::load_agents()
{
    try
    {
        return AgentRepository{}.load_agents(sqlite_);
    }
    catch (const AgentHubError &error)
    {
        throw AgentHubError("Database initialization failed", error);
    }
}

std::optional<AgentSession> TaskDatabase::find_session(std::int64_t session_id)
{
    return sessions_.find_agent_session_binding(sqlite_, session_id);
}

TaskCreateStatus TaskDatabase::create_task(Task &task)
{
    // Repository 的保存点只分配 ID；只有最外层提交成功才可向协调器确认接收。
    const auto previous_id = task.get_task_id();
    try
    {
        execute_transaction(sqlite_, "BEGIN IMMEDIATE");
        const auto result = tasks_.task_create_execute(sqlite_, task);
        if (result != TaskCreateStatus::CREATED)
        {
            sqlite_.end_failed_transaction();
            return result;
        }
        execute_transaction(sqlite_, "COMMIT");
        return result;
    }
    catch (...)
    {
        roll_back_transaction(sqlite_, "task creation");
        task.set_task_id(previous_id);
        throw;
    }
}

std::string TaskDatabase::dag_idempotency_scope(std::int64_t principal_id)
{
    return tasks_.dag_idempotency_database_id(sqlite_) + ':' + std::to_string(principal_id);
}

std::optional<TaskBatchSubmitResult> TaskDatabase::find_batch_submission(const TaskBatchIdempotency &idempotency,
                                                                       std::size_t task_count)
{
    auto receipt = tasks_.find_dag_receipt(sqlite_, idempotency);
    if (!receipt)
        return std::nullopt;
    if (receipt->fingerprint != idempotency.fingerprint)
        return TaskBatchSubmitResult{TaskSubmitStatus::IDEMPOTENCY_CONFLICT};
    if (receipt->task_ids.size() != task_count)
        throw AgentHubError("DAG idempotency receipt has an unexpected number of tasks");
    return TaskBatchSubmitResult{TaskSubmitStatus::ACCEPTED, std::move(receipt->task_ids), true};
}

TaskBatchSubmitResult TaskDatabase::create_batch(std::vector<Task> &tasks, const TaskBatchDependencies &dependencies,
                                                const std::optional<TaskBatchIdempotency> &idempotency)
{
    if (tasks.empty() || tasks.size() != dependencies.size())
        return {TaskSubmitStatus::UNAVAILABLE};

    try
    {
        execute_transaction(sqlite_, "BEGIN IMMEDIATE");
        if (idempotency)
        {
            // 在写事务中重查，覆盖初次读取与会话校验期间已经提交的批次。
            if (auto existing = find_batch_submission(*idempotency, tasks.size()))
            {
                execute_transaction(sqlite_, "COMMIT");
                return std::move(*existing);
            }
        }
        // 每条 INSERT 的保存点只分配 ID。事务提交前，任务、边和回执都不对外生效。
        std::vector<int> ids;
        ids.reserve(tasks.size());
        for (auto &task : tasks)
        {
            const auto result = tasks_.task_create_execute(sqlite_, task);
            if (result != TaskCreateStatus::CREATED)
            {
                sqlite_.end_failed_transaction();
                return {result == TaskCreateStatus::PARENT_NOT_FOUND ? TaskSubmitStatus::PARENT_NOT_FOUND
                                                                    : TaskSubmitStatus::UNAVAILABLE};
            }
            ids.push_back(task.get_task_id());
        }
        for (std::size_t index = 0; index < dependencies.size(); ++index)
        {
            for (const auto prerequisite : dependencies[index])
                tasks_.add_dependency(sqlite_, ids.at(index), ids.at(prerequisite));
        }
        if (idempotency)
            tasks_.add_dag_receipt(sqlite_, *idempotency, ids);
        execute_transaction(sqlite_, "COMMIT");
        return {TaskSubmitStatus::ACCEPTED, std::move(ids)};
    }
    catch (const std::exception &error)
    {
        roll_back_transaction(sqlite_, "task batch");
        std::cerr << "Cannot create task batch: " << error.what() << '\n';
        return {TaskSubmitStatus::UNAVAILABLE};
    }
}

std::optional<TaskSummary> TaskDatabase::query(int task_id, bool include_execution)
{
    return tasks_.task_summary(sqlite_, task_id, include_execution);
}

bool TaskDatabase::mark_running(int task_id, std::chrono::system_clock::time_point started_at, std::int64_t execution_id)
{
    // 抢占和清理只提交一次。清理失败时不能留下 CLI 从未启动的 RUNNING。
    execute_transaction(sqlite_, "BEGIN IMMEDIATE");
    try
    {
        if (!tasks_.task_mark_running(sqlite_, task_id, started_at, execution_id))
        {
            sqlite_.end_failed_transaction();
            return false;
        }
        tasks_.task_clear_runs(sqlite_, task_id);
        execute_transaction(sqlite_, "COMMIT");
        return true;
    }
    catch (...)
    {
        // 保留原始错误码，让协调器据此决定是否退避。
        roll_back_transaction(sqlite_, "task claim");
        throw;
    }
}

bool TaskDatabase::mark_start_failed(int task_id, const std::string &error_summary)
{
    sqlite_.end_failed_transaction();
    return tasks_.task_mark_start_failed(sqlite_, task_id, error_summary);
}

TaskSettlementResult TaskDatabase::settle_result(Task &task, std::int64_t execution_id, const AgentSession *session,
                                                 bool release_dependencies)
{
    const bool cli_succeeded = task.get_task_status() == TaskStatus::FINISHED;
    const bool complete_barrier = cli_succeeded && release_dependencies;
    auto outcome = TaskUpdateStatus::PERMANENT;
    std::vector<int> ready;
    try
    {
        if (complete_barrier)
            execute_transaction(sqlite_, "BEGIN IMMEDIATE");
        outcome = tasks_.task_settle_state_execute(sqlite_, task, execution_id);
        if (complete_barrier && outcome == TaskUpdateStatus::UPDATED)
        {
            auto candidates = tasks_.satisfy_dependencies(sqlite_, task.get_task_id());
            execute_transaction(sqlite_, "COMMIT");
            ready = std::move(candidates);
        }
        else if (complete_barrier && outcome == TaskUpdateStatus::NOT_FOUND)
        {
            // 旧代次零行匹配，不留痕，也不碰依赖边。
            roll_back_transaction(sqlite_, "stale task settlement");
        }
    }
    catch (const AgentHubError &error)
    {
        outcome = is_retryable_sqlite_error(error) ? TaskUpdateStatus::RETRYABLE : TaskUpdateStatus::PERMANENT;
        std::cerr << "Cannot save task result: " << error.what() << '\n';
    }
    catch (const std::exception &error)
    {
        outcome = TaskUpdateStatus::PERMANENT;
        std::cerr << "Cannot save task result: " << error.what() << '\n';
    }

    const auto &finished_at = task.get_finished_at();
    if (outcome == TaskUpdateStatus::UPDATED && session && cli_succeeded && finished_at)
    {
        try
        {
            sessions_.touch_agent_session_binding(sqlite_, *session, *finished_at);
        }
        catch (const std::exception &error)
        {
            std::cerr << "Cannot update session time for task " << task.get_task_id() << ": " << error.what() << '\n';
        }
    }

    if (outcome != TaskUpdateStatus::PERMANENT && outcome != TaskUpdateStatus::RETRYABLE)
        return {outcome, false, std::move(ready)};

    // 结束主表写入失败的事务后独立留痕，避免执行记录跟随失败事务卷回。
    try
    {
        sqlite_.end_failed_transaction();
        tasks_.task_run_record(sqlite_, task.get_task_id(), execution_id, cli_succeeded);
        return {outcome, true};
    }
    catch (const std::exception &error)
    {
        std::cerr << "Cannot record unsettled run for task " << task.get_task_id() << ": " << error.what() << '\n';
        return {outcome, false};
    }
}
