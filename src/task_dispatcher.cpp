#include "task_dispatcher.hpp"

#include "agent_hub_error.hpp"
#include "cli_adapter.hpp"
#include "task_execution.hpp"

TaskDispatcher::TaskDispatcher(Sqlite &sqlite, const AgentRepository &agents, TaskRepository &tasks)
    : sqlite_(sqlite), task_repository_(tasks), agents_(agents.get_agents())
{
}

bool TaskDispatcher::dispatch_pending()
{
    auto &tasks = task_repository_.get_tasks();
    // 固定本轮处理数量，重入队的失败任务留给下一轮。
    for (std::size_t remaining = tasks.size(); remaining > 0; --remaining)
    {
        Task &task = tasks.front();

        if (!dispatch_task(task))
            return false;

        if (task.get_task_status() == TaskStatus::FAILED)
            tasks.push(task);
        tasks.pop();
    }

    return tasks.empty();
}

bool TaskDispatcher::dispatch_task(Task &task)
{
    // 上次调用成功但写回失败时，只补写内存中的完成状态。
    if (task.get_task_status() == TaskStatus::FINISHED)
        return task_repository_.task_update_state_execute(sqlite_, task);

    const auto agent_id = task.get_assigned_to();
    if (!agent_id || *agent_id == 0)
        return fail_task(task, "Task has no assigned Agent");

    const auto entry = agents_.find(*agent_id);
    if (entry == agents_.end())
        return fail_task(task, "Agent not found: " + std::to_string(*agent_id));

    Agent &agent = entry->second;
    if (!agent.get_enabled())
        return fail_task(task, "Assigned Agent is disabled");
    const auto invoke = find_cli_adapter(agent.get_platform());
    if (agent.get_invoke_type() != "cli" || invoke == nullptr)
        return fail_task(task, "Assigned Agent does not use a supported CLI");

    // 会话查找与 Agent 校验在分发层完成，续接参数和工作目录由平台适配器处理。
    const AgentSession *session = nullptr;
    if (const auto session_id = task.get_agent_session_id())
    {
        if (!session_repository_)
            session_repository_.emplace(sqlite_);
        if (!session_repository_->is_initialized())
        {
            session_repository_.reset();
            return fail_task(task, "Cannot load Agent sessions");
        }

        const auto &sessions = session_repository_->get_agent_sessions();
        const auto session_entry = sessions.find(*session_id);
        if (session_entry == sessions.end())
            return fail_task(task, "Agent session not found: " + std::to_string(*session_id));
        if (session_entry->second.get_agent_id() != *agent_id)
            return fail_task(task, "Assigned Agent does not match the session Agent");
        session = &session_entry->second;
    }

    // 先写 RUNNING，写回失败时结束本次处理。
    task.set_task_status(TaskStatus::RUNNING);
    task.set_updated_at(std::chrono::system_clock::now());
    if (!task_repository_.task_update_state_execute(sqlite_, task))
        return false;

    try
    {
        // endpoint 是本次调用的模型标识，留空时由平台使用默认模型。
        task.set_result_summary(invoke_task_cli(task, invoke, agent.get_endpoint(), session));
    }
    catch (const AgentHubError &error)
    {
        // 只有实际尝试调用后的异常才计入该 Agent 的失败记录。
        agent.record_failure();
        return fail_task(task, error.what());
    }

    agent.reset_failures();
    const auto finished_at = std::chrono::system_clock::now();
    task.set_task_status(TaskStatus::FINISHED);
    task.set_error_summary("");
    task.set_finished_at(finished_at);
    task.set_updated_at(finished_at);
    if (!task_repository_.task_update_state_execute(sqlite_, task))
        return false;

    // 先持久化任务成功。会话时间写入失败时，已经完成的调用不会因此重跑。
    if (session != nullptr)
    {
        auto used_session = *session;
        used_session.set_last_used_at(finished_at);
        used_session.set_updated_at(finished_at);
        session_repository_->update_agent_session(sqlite_, used_session.get_session_id(), used_session);
    }
    return true;
}

bool TaskDispatcher::fail_task(Task &task, const std::string &reason)
{
    std::cerr << "Task " << task.get_task_id() << " failed: " << reason << '\n';
    task.set_task_status(TaskStatus::FAILED);
    task.set_error_summary(reason);
    task.set_updated_at(std::chrono::system_clock::now());
    return task_repository_.task_update_state_execute(sqlite_, task);
}
