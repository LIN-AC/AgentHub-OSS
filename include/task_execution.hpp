#ifndef TASK_EXECUTION_HPP
#define TASK_EXECUTION_HPP

#include <optional>
#include <string>

#include "agent.hpp"
#include "agent_session.hpp"
#include "cli_adapter.hpp"
#include "task.hpp"

/** @brief 分发成功后交给执行线程的任务、Agent、可选会话和已选适配器。 */
struct ScheduledTask
{
    Task task;
    Agent agent;
    std::optional<AgentSession> session;
    CliAdapter adapter = nullptr;
};

/** @brief 组装任务文本并调用已选定的 CLI 适配器。 */
std::string invoke_task_cli(const Task &task, CliAdapter invoke, const std::string &model,
                            const AgentSession *session);

/** @brief 执行单个任务并设置本次结果和状态。调用方负责持久化。 */
void execute_scheduled_task(ScheduledTask &work);

#endif
