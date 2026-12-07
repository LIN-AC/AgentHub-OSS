#ifndef TASK_DATABASE_HPP
#define TASK_DATABASE_HPP

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <unordered_map>

#include "agent_repository.hpp"
#include "agent_session.hpp"
#include "task_repository.hpp"

/**
 * @brief SQLite 线程独占的持久化入口。构造、调用和析构均在 SQLite 线程完成。
 *        按需查询和写回任务及会话。初始化时校验任务表结构。
 */
class TaskDatabase
{
public:
    explicit TaskDatabase(const std::filesystem::path &database);

    std::unordered_map<int, Agent> agents() const;
    std::optional<AgentSession> find_session(std::int64_t session_id);
    TaskCreateStatus create_task(Task &task);
    std::optional<TaskSummary> query(int task_id);
    bool mark_running(int task_id, std::chrono::system_clock::time_point started_at);
    bool save_result(Task &task);
    void touch_session(const AgentSession &session, std::chrono::system_clock::time_point finished_at);

private:
    Sqlite sqlite_;
    AgentRepository agents_;
    TaskRepository tasks_;
};

#endif
