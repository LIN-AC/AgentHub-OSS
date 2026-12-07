#include "task_repository.hpp"
#include "agent_hub_error.hpp"

#include <exception>
#include <memory>

namespace
{
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

Statement prepare(Sqlite &sqlite, std::string sql)
{
    sqlite3_stmt *statement = nullptr;
    sqlite.prepare_statement(statement, sql);
    return Statement(statement, sqlite3_finalize);
}

void execute_task_transaction(Sqlite &sqlite, const std::string &sql)
{
    const auto statement = prepare(sqlite, sql);
    auto *stmt = statement.get();
    sqlite.step_statement(stmt);
}
}

TaskRepository::TaskRepository(Sqlite &sqlite, PendingTasks pending_tasks)
    : TaskRepository(sqlite, TASK_TABLE_NAME, pending_tasks)
{
}

TaskRepository::TaskRepository(Sqlite &sqlite, const std::string &task_table_name, PendingTasks pending_tasks)
    : task_table_name_(task_table_name), task_stmt_(nullptr)
{
    initialize_tasks(sqlite, pending_tasks);
}

TaskRepository::~TaskRepository()
{
    finalize();
}

bool TaskRepository::tasks_init(Sqlite &sqlite)
{
    return initialize_tasks(sqlite, PendingTasks::LOAD);
}

bool TaskRepository::initialize_tasks(Sqlite &sqlite, PendingTasks pending_tasks)
{
    if (!tasks_.empty())
    {
        std::cerr << "TaskRepository: tasks already initialized\n";
        return false;
    }

    initialized_ = false;
    // 读完查询结果以后再替换队列，防止分发层拿到只加载了一部分的任务。
    std::queue<Task> loaded_tasks;
    try
    {
        std::string sql = "SELECT task_id,title,instruction,created_by,assigned_to,task_status,priority,"
                          "parent_task_id,input_json,result_summary,error_summary,created_at,updated_at,finished_at,"
                          "agent_session_id FROM " + task_table_name_ + " WHERE task_status <> ?";
        if (pending_tasks == PendingTasks::SKIP)
            sql += " LIMIT 0";
        sqlite.prepare_statement(task_stmt_, sql, static_cast<int>(TaskStatus::FINISHED));
        while (sqlite.step_statement(task_stmt_).code == SQLITE_ROW)
        {
            Task task;
            task.set_task_id(sqlite3_column_int(task_stmt_, 0));
            task.set_title(sqlite.sqlite_column_text(task_stmt_, 1));
            task.set_instruction(sqlite.sqlite_column_text(task_stmt_, 2));
            task.set_created_by(sqlite.sqlite_column_optional_int(task_stmt_, 3));
            task.set_assigned_to(sqlite.sqlite_column_optional_int(task_stmt_, 4));
            task.set_task_status(static_cast<TaskStatus>(sqlite3_column_int(task_stmt_, 5)));
            task.set_priority(sqlite.sqlite_column_optional_int(task_stmt_, 6));
            task.set_parent_task_id(sqlite.sqlite_column_optional_int(task_stmt_, 7));
            task.set_input_json(sqlite.sqlite_column_text(task_stmt_, 8));
            task.set_result_summary(sqlite.sqlite_column_optional_text(task_stmt_, 9));
            task.set_error_summary(sqlite.sqlite_column_optional_text(task_stmt_, 10));
            const auto created_at = sqlite.sqlite_column_optional_time(task_stmt_, 11);
            if (!created_at)
                throw AgentHubError("Task created_at cannot be NULL");
            task.set_created_at(*created_at);
            task.set_updated_at(sqlite.sqlite_column_optional_time(task_stmt_, 12));
            task.set_finished_at(sqlite.sqlite_column_optional_time(task_stmt_, 13));
            task.set_agent_session_id(sqlite.sqlite_column_optional_int64(task_stmt_, 14));
            loaded_tasks.push(task);
        }
    }
    catch (const AgentHubError &error)
    {
        finalize();
        std::cerr << "TaskRepository: cannot load tasks: " << error.what() << '\n';
        return false;
    }

    finalize();
    tasks_.swap(loaded_tasks);
    initialized_ = true;
    return true;
}

bool TaskRepository::is_initialized() const
{
    return initialized_;
}

bool TaskRepository::task_insert_execute(Sqlite &sqlite, Task &task)
{
    return insert_task(sqlite, task, task.get_task_id()) == TaskCreateStatus::CREATED;
}

TaskCreateStatus TaskRepository::task_create_execute(Sqlite &sqlite, Task &task)
{
    return insert_task(sqlite, task, std::nullopt);
}

bool TaskRepository::task_exists(Sqlite &sqlite, int task_id)
{
    const auto statement = prepare(sqlite, "SELECT 1 FROM " + task_table_name_ + " WHERE task_id = ?");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, task_id);
    return sqlite.step_statement(stmt).code == SQLITE_ROW;
}

std::optional<TaskSummary> TaskRepository::task_summary(Sqlite &sqlite, int task_id)
{
    const auto statement = prepare(sqlite, "SELECT CASE task_status WHEN 0 THEN 0 WHEN 1 THEN 1 WHEN 2 THEN 2"
                                           " WHEN 3 THEN 3 ELSE -1 END, result_summary, error_summary FROM " +
                                           task_table_name_ + " WHERE task_id = ?");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, task_id);
    if (sqlite.step_statement(stmt).code != SQLITE_ROW)
        return std::nullopt;

    return TaskSummary{task_id, static_cast<TaskStatus>(sqlite3_column_int(stmt, 0)), sqlite.sqlite_column_optional_text(stmt, 1),
                       sqlite.sqlite_column_optional_text(stmt, 2)};
}

bool TaskRepository::task_mark_running(Sqlite &sqlite, int task_id, std::chrono::system_clock::time_point started_at)
{
    const auto statement = prepare(sqlite,
        "UPDATE " + task_table_name_ + " SET task_status = ?, updated_at = ? WHERE task_id = ? AND task_status = ?");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, static_cast<int>(TaskStatus::RUNNING));
    sqlite.bind_statement(stmt, 2, started_at);
    sqlite.bind_statement(stmt, 3, task_id);
    sqlite.bind_statement(stmt, 4, static_cast<int>(TaskStatus::PENDING));
    return sqlite.step_statement(stmt).changes != 0;
}

TaskCreateStatus TaskRepository::insert_task(Sqlite &sqlite, Task &task, std::optional<int> task_id)
{
    const auto parent_id = task.get_parent_task_id();
    auto failure = TaskCreateStatus::FAILED;
    bool savepoint_open = false;
    try
    {
        // RETURNING 产出 ID 后仍可回滚，超出 Task 表示范围的自动 ID 不会写入数据库。
        if (!task_id)
        {
            execute_task_transaction(sqlite, "SAVEPOINT agent_hub_task_create");
            savepoint_open = true;
        }

        std::string sql = "INSERT INTO " + task_table_name_ +
                          " (task_id,title,instruction,created_by,assigned_to,task_status,priority,parent_task_id,"
                          "input_json,result_summary,error_summary,created_at,updated_at,finished_at,agent_session_id)"
                          " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";
        if (!task_id)
            sql += " RETURNING task_id";
        sqlite.prepare_statement(task_stmt_, sql);
        sqlite.bind_statement(task_stmt_, 1, task_id);
        sqlite.bind_statement(task_stmt_, 2, task.get_title());
        sqlite.bind_statement(task_stmt_, 3, task.get_instruction());
        sqlite.bind_statement(task_stmt_, 4, task.get_created_by());
        sqlite.bind_statement(task_stmt_, 5, task.get_assigned_to());
        sqlite.bind_statement(task_stmt_, 6, static_cast<int>(task.get_task_status()));
        sqlite.bind_statement(task_stmt_, 7, task.get_priority());
        sqlite.bind_statement(task_stmt_, 8, parent_id);
        sqlite.bind_statement(task_stmt_, 9, task.get_input_json());
        sqlite.bind_statement(task_stmt_, 10, task.get_result_summary());
        sqlite.bind_statement(task_stmt_, 11, task.get_error_summary());

        sqlite.bind_statement(task_stmt_, 12, task.get_created_at());
        sqlite.bind_statement(task_stmt_, 13, task.get_updated_at());
        sqlite.bind_statement(task_stmt_, 14, task.get_finished_at());
        sqlite.bind_statement(task_stmt_, 15, task.get_agent_session_id());

        if (!task_id)
        {
            if (sqlite.step_statement(task_stmt_).code != SQLITE_ROW)
                throw AgentHubError("Task insert did not return an ID");
            task_id = sqlite.sqlite_column_optional_int(task_stmt_, 0);
            if (!task_id || *task_id <= 0)
                throw AgentHubError("Database did not allocate a positive task ID");
            // SQLite 允许行引用自身，但新建任务只能引用此前存在的父任务。
            if (task_id == parent_id)
            {
                failure = TaskCreateStatus::PARENT_NOT_FOUND;
                throw AgentHubError("Task cannot reference itself as its parent");
            }
        }
        const auto result = sqlite.step_statement(task_stmt_);
        if (result.code != SQLITE_DONE || result.changes == 0)
            throw AgentHubError("Task not inserted");

        finalize();
        if (savepoint_open)
        {
            execute_task_transaction(sqlite, "RELEASE agent_hub_task_create");
            task.set_task_id(*task_id);
        }
        return TaskCreateStatus::CREATED;
    }
    catch (const std::exception &error)
    {
        finalize();
        if (savepoint_open)
        {
            try
            {
                execute_task_transaction(sqlite, "ROLLBACK TO agent_hub_task_create");
                // SQLite 的外键错误不指明字段。回滚后、释放事务前检查是否缺少父任务。
                const auto *database_error = dynamic_cast<const AgentHubError *>(&error);
                if (parent_id && database_error && database_error->code() == SQLITE_CONSTRAINT_FOREIGNKEY)
                {
                    try
                    {
                        if (!task_exists(sqlite, *parent_id))
                            failure = TaskCreateStatus::PARENT_NOT_FOUND;
                    }
                    catch (const std::exception &lookup_error)
                    {
                        std::cerr << "TaskRepository: cannot identify failed foreign key: " << lookup_error.what() << '\n';
                    }
                }
                execute_task_transaction(sqlite, "RELEASE agent_hub_task_create");
            }
            catch (const std::exception &rollback_error)
            {
                std::cerr << "TaskRepository: cannot roll back task creation: " << rollback_error.what() << '\n';
                failure = TaskCreateStatus::FAILED;
            }
        }
        if (failure == TaskCreateStatus::FAILED)
            std::cerr << "TaskRepository: cannot insert task " << task.get_task_id() << ": " << error.what() << '\n';
        return failure;
    }
}

bool TaskRepository::task_update_execute(Sqlite &sqlite, Task &task)
{
    return update_task(sqlite, task, /*update_assignment=*/true);
}

bool TaskRepository::task_update_state_execute(Sqlite &sqlite, Task &task)
{
    // 分发只更新运行结果。保留数据库里受派者和优先级的原值，包括 NULL。
    return update_task(sqlite, task, /*update_assignment=*/false);
}

bool TaskRepository::update_task(Sqlite &sqlite, Task &task, bool update_assignment)
{
    try
    {
        std::string sql = "UPDATE " + task_table_name_ +
                          " SET task_status=?,result_summary=?,error_summary=?,updated_at=?,finished_at=?";
        if (update_assignment)
            sql += ",priority=?,assigned_to=?";
        sql += " WHERE task_id=?";
        sqlite.prepare_statement(task_stmt_, sql);
        sqlite.bind_statement(task_stmt_, 1, static_cast<int>(task.get_task_status()));
        sqlite.bind_statement(task_stmt_, 2, task.get_result_summary());
        sqlite.bind_statement(task_stmt_, 3, task.get_error_summary());
        sqlite.bind_statement(task_stmt_, 4, task.get_updated_at());
        sqlite.bind_statement(task_stmt_, 5, task.get_finished_at());
        int task_id_parameter = 6;
        if (update_assignment)
        {
            sqlite.bind_statement(task_stmt_, 6, task.get_priority());
            sqlite.bind_statement(task_stmt_, 7, task.get_assigned_to());
            task_id_parameter = 8;
        }
        sqlite.bind_statement(task_stmt_, task_id_parameter, task.get_task_id());

        if (sqlite.step_statement(task_stmt_).changes == 0)
            throw AgentHubError("Task not found");
    }
    catch (const AgentHubError &error)
    {
        finalize();
        std::cerr << "TaskRepository: cannot update task " << task.get_task_id() << ": " << error.what() << '\n';
        return false;
    }

    finalize();
    return true;
}

std::queue<Task> &TaskRepository::get_tasks()
{
    return tasks_;
}

void TaskRepository::finalize()
{
    if (task_stmt_ != nullptr)
    {
        sqlite3_finalize(task_stmt_);
        task_stmt_ = nullptr;
    }
}
