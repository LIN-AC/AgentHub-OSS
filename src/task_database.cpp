#include "task_database.hpp"

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "agent_session_repository.hpp"

TaskDatabase::TaskDatabase(const std::filesystem::path &database)
    : sqlite_(database.has_parent_path() ? agent_hub_tool::path_to_utf8(database.parent_path()) : ".", agent_hub_tool::path_to_utf8(database.filename())),
      agents_(sqlite_), tasks_(sqlite_, TaskRepository::PendingTasks::SKIP)
{
    if (!agents_.is_initialized() || !tasks_.is_initialized())
        throw AgentHubError("Cannot initialize task repositories");
    sqlite_.enable_foreign_keys();
}

std::unordered_map<int, Agent> TaskDatabase::agents() const
{
    return agents_.get_agents();
}

std::optional<AgentSession> TaskDatabase::find_session(std::int64_t session_id)
{
    return AgentSessionRepository::find_agent_session_binding(sqlite_, session_id);
}

TaskCreateStatus TaskDatabase::create_task(Task &task)
{
    return tasks_.task_create_execute(sqlite_, task);
}

std::optional<TaskSummary> TaskDatabase::query(int task_id)
{
    return tasks_.task_summary(sqlite_, task_id);
}

bool TaskDatabase::mark_running(int task_id, std::chrono::system_clock::time_point started_at)
{
    return tasks_.task_mark_running(sqlite_, task_id, started_at);
}

bool TaskDatabase::save_result(Task &task)
{
    return tasks_.task_update_state_execute(sqlite_, task);
}

void TaskDatabase::touch_session(const AgentSession &session, std::chrono::system_clock::time_point finished_at)
{
    AgentSessionRepository::touch_agent_session_binding(sqlite_, session, finished_at);
}
