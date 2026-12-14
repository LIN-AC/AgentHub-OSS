#ifndef SCHEDULED_TASK_HPP
#define SCHEDULED_TASK_HPP

#include <cstdint>
#include <optional>
#include <string>

#include "agent_session.hpp"
#include "cli_adapter.hpp"
#include "task.hpp"

/** @brief 等待派发或正在执行的任务、平台/模型及可选会话。首次派发时分配执行代次。 */
struct ScheduledTask
{
    Task task;
    std::string platform;
    std::string model;
    std::optional<AgentSession> session;
    std::int64_t execution_id = 0;
    CliInvocation invocation{};
};

#endif
