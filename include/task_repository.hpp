#ifndef TASK_REPOSITORY_HPP
#define TASK_REPOSITORY_HPP

#include "sqlite.hpp"
#include "task.hpp"

#include <optional>
#include <queue>

inline const char *TASK_TABLE_NAME = "tasks";

/**
 * @brief 处理任务的数据库查询、插入和更新，禁止删除任务。初始化时可同步载入待处理任务。
 * 该类使用SQLite数据库来读取数据库内任务信息，包括任务ID、标题、指令和状态等。本类保存持有task_stmt_，在析构函数中会调用sqlite3_finalize释放stmt资源，避免内存泄漏。
 * 初始化时同步加载未完成任务。分发层负责调度，并通过 task_update_state_execute 写回执行状态和结果。
 * 新建任务时，如果任务ID已存在，则会返回错误。分发层在插入成功后将新任务追加到队尾。
 * 初始化时读取除 FINISHED 以外的任务，包括 RUNNING。语句错误由本类捕获并返回 false。
 * 会话引用使用 agent_session_id，未绑定会话时保存为 SQL NULL。
 */

class TaskRepository
{
public:
    enum class PendingTasks
    {
        LOAD,
        SKIP // 校验表结构，跳过待处理任务的加载。
    };

    TaskRepository(Sqlite &sqlite, PendingTasks pending_tasks = PendingTasks::LOAD);
    TaskRepository(Sqlite &sqlite, const std::string &task_table_name, PendingTasks pending_tasks = PendingTasks::LOAD);

    // TaskRepository(const std::string &db_path, const std::string &db_name);
    TaskRepository(const TaskRepository &other) = delete;
    TaskRepository(TaskRepository &&other) = delete;
    TaskRepository &operator=(const TaskRepository &other) = delete;
    TaskRepository &operator=(TaskRepository &&other) = delete;

    ~TaskRepository();

    bool tasks_init(Sqlite &sqlite);
    bool is_initialized() const;
    bool task_insert_execute(Sqlite &sqlite, Task &task);
    /** @brief 插入新任务，由数据库分配 ID，落库成功后写回 task。 */
    TaskCreateStatus task_create_execute(Sqlite &sqlite, Task &task);
    /** @brief 查询持久化的状态和摘要，任务不存在时返回空值。 */
    std::optional<TaskSummary> task_summary(Sqlite &sqlite, int task_id);
    /** @brief 仅在任务为 PENDING 时写入 RUNNING。数据库错误抛出异常。 */
    bool task_mark_running(Sqlite &sqlite, int task_id, std::chrono::system_clock::time_point started_at);
    /** @brief 更新任务状态、结果、优先级和受派者。 */
    bool task_update_execute(Sqlite &sqlite, Task &task);
    /** @brief 按 task_id 写回执行状态、结果和时间。 */
    bool task_update_state_execute(Sqlite &sqlite, Task &task);

    std::queue<Task> &get_tasks();

    void finalize();

private:
    bool initialize_tasks(Sqlite &sqlite, PendingTasks pending_tasks);
    bool task_exists(Sqlite &sqlite, int task_id);
    TaskCreateStatus insert_task(Sqlite &sqlite, Task &task, std::optional<int> task_id);
    bool update_task(Sqlite &sqlite, Task &task, bool update_assignment);

    std::string task_table_name_;
    sqlite3_stmt *task_stmt_;
    std::queue<Task> tasks_;
    bool initialized_ = false;
};

#endif // TASK_REPOSITORY_HPP
