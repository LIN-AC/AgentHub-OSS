#ifndef TASK_DATABASE_EXECUTOR_HPP
#define TASK_DATABASE_EXECUTOR_HPP

#include <filesystem>
#include <functional>
#include <thread>
#include <unordered_map>

#include "agent.hpp"
#include "thread_queue.hpp"

class TaskCoordinator;
class TaskDatabase;

/** @brief 持有 SQLite 专用线程。任务数据库只在该线程构造、调用和销毁。 */
class TaskDatabaseExecutor
{
public:
    using AgentSnapshot = std::unordered_map<int, Agent>;
    using Command = std::function<void(TaskDatabase &)>;

    TaskDatabaseExecutor() = default;
    ~TaskDatabaseExecutor();

    TaskDatabaseExecutor(const TaskDatabaseExecutor &) = delete;
    TaskDatabaseExecutor &operator=(const TaskDatabaseExecutor &) = delete;

    /** @brief 命令在数据库线程执行，由提交方负责错误处理和回执。 */
    void post(Command command);
    /** @brief 由持有方关闭入口，排空命令，再等待数据库线程退出。 */
    void close_and_join();

private:
    friend class TaskCoordinator;
    /** @brief 仅由 Coordinator 构造时调用。启动数据库线程并交接只读配置。 */
    AgentSnapshot start(const std::filesystem::path &database);

    ThreadQueue<Command> commands_;
    std::thread thread_;
};

#endif
