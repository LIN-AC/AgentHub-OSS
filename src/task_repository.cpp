#include "task_repository.hpp"

#include "agent_hub_error.hpp"

#include <algorithm>
#include <exception>

namespace
{
void execute_task_transaction(Sqlite &sqlite, const std::string &sql)
{
    const auto statement = sqlite.prepare_statement(sql);
    sqlite.step_statement(statement.get());
}

bool is_lower_hex(const std::string &value, std::size_t size)
{
    return value.size() == size && std::all_of(value.begin(), value.end(), [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
    });
}
}

TaskRepository::TaskRepository(Sqlite &sqlite, PendingTasks pending_tasks)
    : TaskRepository(sqlite, "tasks", pending_tasks)
{
}

TaskRepository::TaskRepository(Sqlite &sqlite, const std::string &task_table_name, PendingTasks pending_tasks)
    : task_table_name_(task_table_name)
{
    try
    {
        if (pending_tasks == PendingTasks::LOAD)
            verify_v1_database(sqlite);
        verify_task_runs(sqlite);
        verify_execution_id(sqlite);
        initialize_tasks(sqlite, pending_tasks);
    }
    catch (const AgentHubError &error)
    {
        throw AgentHubError("Cannot initialize TaskRepository (" + task_table_name_ + ")", error);
    }
}

void TaskRepository::verify_v1_database(Sqlite &sqlite)
{
    if (dag_submission_enabled(sqlite))
        throw AgentHubError("V1 cannot dispatch tasks while DAG submission is enabled");
    if (!has_table(sqlite, "task_dependencies"))
        return;

    const auto statement = sqlite.prepare_statement("SELECT 1 FROM main.task_dependencies LIMIT 1");
    if (sqlite.step_statement(statement.get()).code == SQLITE_ROW)
        throw AgentHubError("V1 cannot dispatch tasks with unsatisfied DAG dependencies");
}

bool TaskRepository::has_table(Sqlite &sqlite, const std::string &name)
{
    const auto statement = sqlite.prepare_statement(
        "SELECT type FROM main.sqlite_schema WHERE name = ? COLLATE NOCASE AND type IN ('table', 'view')");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, name);
    if (sqlite.step_statement(stmt).code != SQLITE_ROW)
        return false;
    if (sqlite.sqlite_column_text(stmt, 0) != "table")
        throw AgentHubError("Expected SQLite table " + name);
    return true;
}

void TaskRepository::verify_task_dependencies(Sqlite &sqlite)
{
    try
    {
        if (!has_table(sqlite, "task_dependencies"))
            throw AgentHubError("SQLite table task_dependencies not found");
        const auto statement = sqlite.prepare_statement(
            "SELECT task_id, prerequisite_task_id FROM main.task_dependencies LIMIT 0");
        sqlite.step_statement(statement.get());
    }
    catch (const AgentHubError &error)
    {
        throw AgentHubError(
            "DAG submission requires task_dependencies. Apply migrations/005_task_dependencies.sql", error);
    }
}

bool TaskRepository::dag_submission_enabled(Sqlite &sqlite)
{
    if (!has_table(sqlite, "hub_dag_settings"))
        return false;

    const auto statement = sqlite.prepare_statement("SELECT id, submit_enabled FROM main.hub_dag_settings");
    auto *stmt = statement.get();
    constexpr const char *invalid_settings =
        "hub_dag_settings must contain exactly one valid row (id=1, submit_enabled=0 or 1)";
    if (sqlite.step_statement(stmt).code != SQLITE_ROW || sqlite3_column_type(stmt, 0) != SQLITE_INTEGER ||
        sqlite3_column_int64(stmt, 0) != 1 || sqlite3_column_type(stmt, 1) != SQLITE_INTEGER)
        throw AgentHubError(invalid_settings);

    const auto enabled = sqlite3_column_int64(stmt, 1);
    if ((enabled != 0 && enabled != 1) || sqlite.step_statement(stmt).code != SQLITE_DONE)
        throw AgentHubError(invalid_settings);
    if (enabled == 1)
        verify_task_dependencies(sqlite);
    return enabled == 1;
}

std::string TaskRepository::dag_idempotency_database_id(Sqlite &sqlite)
{
    const auto statement = sqlite.prepare_statement("SELECT id, database_id FROM main.hub_dag_idempotency");
    auto *stmt = statement.get();
    constexpr const char *invalid_database_id = "Invalid DAG idempotency database ID";
    if (sqlite.step_statement(stmt).code != SQLITE_ROW || sqlite.sqlite_column_optional_int(stmt, 0) != 1 ||
        sqlite3_column_type(stmt, 1) != SQLITE_TEXT)
        throw AgentHubError(invalid_database_id);
    auto database_id = sqlite.sqlite_column_text(stmt, 1);
    if (!is_lower_hex(database_id, 32) || sqlite.step_statement(stmt).code != SQLITE_DONE)
        throw AgentHubError(invalid_database_id);
    return database_id;
}

std::optional<TaskBatchReceipt> TaskRepository::find_dag_receipt(Sqlite &sqlite, const TaskBatchIdempotency &idempotency)
{
    const auto statement = sqlite.prepare_statement(
        "SELECT r.fingerprint, t.position, t.task_id "
        "FROM main.task_dag_receipts AS r LEFT JOIN main.task_dag_receipt_tasks AS t "
        "ON t.principal_id = r.principal_id AND t.idempotency_key = r.idempotency_key "
        "WHERE r.principal_id = ? AND r.idempotency_key = ? ORDER BY t.position");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, idempotency.principal_id);
    sqlite.bind_statement(stmt, 2, idempotency.key);
    if (sqlite.step_statement(stmt).code != SQLITE_ROW)
        return std::nullopt;

    constexpr const char *invalid_receipt = "Invalid DAG idempotency receipt";
    if (sqlite3_column_type(stmt, 0) != SQLITE_TEXT)
        throw AgentHubError(invalid_receipt);
    TaskBatchReceipt receipt{sqlite.sqlite_column_text(stmt, 0), {}};
    if (!is_lower_hex(receipt.fingerprint, 64))
        throw AgentHubError(invalid_receipt);
    do
    {
        const auto position = sqlite.sqlite_column_optional_int64(stmt, 1);
        const auto task_id = sqlite.sqlite_column_optional_int(stmt, 2);
        if (position != static_cast<std::int64_t>(receipt.task_ids.size()) || !task_id || *task_id <= 0)
            throw AgentHubError(invalid_receipt);
        receipt.task_ids.push_back(*task_id);
    } while (sqlite.step_statement(stmt).code == SQLITE_ROW);
    return receipt;
}

void TaskRepository::add_dag_receipt(Sqlite &sqlite, const TaskBatchIdempotency &idempotency,
                                    const std::vector<int> &task_ids)
{
    {
        const auto statement = sqlite.prepare_statement(
            "INSERT INTO main.task_dag_receipts (principal_id, idempotency_key, fingerprint) VALUES (?, ?, ?)");
        auto *stmt = statement.get();
        sqlite.bind_statement(stmt, 1, idempotency.principal_id);
        sqlite.bind_statement(stmt, 2, idempotency.key);
        sqlite.bind_statement(stmt, 3, idempotency.fingerprint);
        if (sqlite.step_statement(stmt).changes != 1)
            throw AgentHubError("DAG idempotency receipt not inserted");
    }
    for (std::size_t position = 0; position < task_ids.size(); ++position)
    {
        const auto statement = sqlite.prepare_statement(
            "INSERT INTO main.task_dag_receipt_tasks (principal_id, idempotency_key, position, task_id) VALUES (?, ?, ?, ?)");
        auto *stmt = statement.get();
        sqlite.bind_statement(stmt, 1, idempotency.principal_id);
        sqlite.bind_statement(stmt, 2, idempotency.key);
        sqlite.bind_statement(stmt, 3, static_cast<std::int64_t>(position));
        sqlite.bind_statement(stmt, 4, task_ids[position]);
        if (sqlite.step_statement(stmt).changes != 1)
            throw AgentHubError("DAG idempotency task ID not inserted");
    }
}

void TaskRepository::verify_task_runs(Sqlite &sqlite)
{
    try
    {
        const auto statement = sqlite.prepare_statement(
            "SELECT task_id, execution_id, outcome FROM task_runs LIMIT 0");
        sqlite.step_statement(statement.get());
    }
    catch (const AgentHubError &error)
    {
        throw AgentHubError(
            "task_runs is missing the execution columns; apply migrations/003_task_runs_execution.sql", error);
    }
}

void TaskRepository::verify_execution_id(Sqlite &sqlite)
{
    try
    {
        const auto statement = sqlite.prepare_statement("SELECT execution_id FROM " + task_table_name_ + " LIMIT 0");
        sqlite.step_statement(statement.get());
    }
    catch (const AgentHubError &error)
    {
        throw AgentHubError(
            "tasks is missing the execution_id column; apply migrations/004_tasks_execution_id.sql", error);
    }
}

void TaskRepository::initialize_tasks(Sqlite &sqlite, PendingTasks pending_tasks)
{
    // 读完查询结果以后再替换队列，防止分发层拿到只加载了一部分的任务。
    std::queue<Task> loaded_tasks;
    std::string sql = "SELECT task_id,title,instruction,created_by,assigned_to,task_status,priority,"
                      "parent_task_id,input_json,result_summary,error_summary,created_at,updated_at,finished_at,"
                      "agent_session_id FROM " + task_table_name_ + " WHERE task_status <> ?";
    if (pending_tasks == PendingTasks::SKIP)
        sql += " LIMIT 0";
    const auto statement = sqlite.prepare_statement(sql);
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, static_cast<int>(TaskStatus::FINISHED));
    while (sqlite.step_statement(stmt).code == SQLITE_ROW)
    {
        Task task;
        const auto task_id = sqlite.sqlite_column_optional_int(stmt, 0);
        if (!task_id || *task_id <= 0)
            throw AgentHubError("Task ID must be a positive integer");
        task.set_task_id(*task_id);
        task.set_title(sqlite.sqlite_column_text(stmt, 1));
        task.set_instruction(sqlite.sqlite_column_text(stmt, 2));
        task.set_created_by(sqlite.sqlite_column_optional_int(stmt, 3));
        task.set_assigned_to(sqlite.sqlite_column_optional_int(stmt, 4));
        task.set_task_status(static_cast<TaskStatus>(sqlite3_column_int(stmt, 5)));
        task.set_priority(sqlite.sqlite_column_optional_int(stmt, 6));
        task.set_parent_task_id(sqlite.sqlite_column_optional_int(stmt, 7));
        task.set_input_json(sqlite.sqlite_column_text(stmt, 8));
        task.set_result_summary(sqlite.sqlite_column_optional_text(stmt, 9));
        task.set_error_summary(sqlite.sqlite_column_optional_text(stmt, 10));
        const auto created_at = sqlite.sqlite_column_optional_time(stmt, 11);
        if (!created_at)
            throw AgentHubError("Task created_at cannot be NULL");
        task.set_created_at(*created_at);
        task.set_updated_at(sqlite.sqlite_column_optional_time(stmt, 12));
        task.set_finished_at(sqlite.sqlite_column_optional_time(stmt, 13));
        task.set_agent_session_id(sqlite.sqlite_column_optional_int64(stmt, 14));
        loaded_tasks.push(task);
    }
    tasks_.swap(loaded_tasks);
}

bool TaskRepository::task_insert_execute(Sqlite &sqlite, Task &task)
{
    return insert_task(sqlite, task, task.get_task_id()) == TaskCreateStatus::CREATED;
}

TaskCreateStatus TaskRepository::task_create_execute(Sqlite &sqlite, Task &task)
{
    return insert_task(sqlite, task, std::nullopt);
}

void TaskRepository::add_dependency(Sqlite &sqlite, int task_id, int prerequisite_id)
{
    const auto statement = sqlite.prepare_statement(
        "INSERT INTO task_dependencies (task_id, prerequisite_task_id) VALUES (?, ?)");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, task_id);
    sqlite.bind_statement(stmt, 2, prerequisite_id);
    if (sqlite.step_statement(stmt).changes != 1)
        throw AgentHubError("Task dependency not inserted");
}

std::vector<int> TaskRepository::satisfy_dependencies(Sqlite &sqlite, int prerequisite_id)
{
    std::vector<int> dependents;
    {
        const auto statement = sqlite.prepare_statement(
            "DELETE FROM task_dependencies WHERE prerequisite_task_id = ? RETURNING task_id");
        auto *stmt = statement.get();
        sqlite.bind_statement(stmt, 1, prerequisite_id);
        while (sqlite.step_statement(stmt).code == SQLITE_ROW)
            dependents.push_back(sqlite.sqlite_column_optional_int(stmt, 0).value());
    }
    {
        // 即使触发器静默跳过某条 DELETE，也不能提交前置任务的终态。
        const auto statement = sqlite.prepare_statement(
            "SELECT 1 FROM task_dependencies WHERE prerequisite_task_id = ? LIMIT 1");
        auto *stmt = statement.get();
        sqlite.bind_statement(stmt, 1, prerequisite_id);
        if (sqlite.step_statement(stmt).code == SQLITE_ROW)
            throw AgentHubError("Task dependency not deleted");
    }

    std::sort(dependents.begin(), dependents.end()); // 同一次结算中，按原提交 ID 放行。
    std::vector<int> ready;
    for (const int task_id : dependents)
    {
        const auto statement = sqlite.prepare_statement(
            "SELECT 1 FROM task_dependencies WHERE task_id = ? LIMIT 1");
        auto *stmt = statement.get();
        sqlite.bind_statement(stmt, 1, task_id);
        if (sqlite.step_statement(stmt).code == SQLITE_DONE)
            ready.push_back(task_id);
    }
    return ready;
}

bool TaskRepository::task_exists(Sqlite &sqlite, int task_id)
{
    const auto statement = sqlite.prepare_statement("SELECT 1 FROM " + task_table_name_ + " WHERE task_id = ?");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, task_id);
    return sqlite.step_statement(stmt).code == SQLITE_ROW;
}

std::optional<TaskSummary> TaskRepository::task_summary(Sqlite &sqlite, int task_id, bool include_execution)
{
    const auto statement = sqlite.prepare_statement(
        "SELECT CASE task_status WHEN 0 THEN 0 WHEN 1 THEN 1 WHEN 2 THEN 2 WHEN 3 THEN 3 ELSE -1 END,"
        " result_summary, error_summary, execution_id FROM " + task_table_name_ + " WHERE task_id = ?");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, task_id);
    if (sqlite.step_statement(stmt).code != SQLITE_ROW)
        return std::nullopt;

    TaskSummary summary{task_id, static_cast<TaskStatus>(sqlite3_column_int(stmt, 0)),
                        sqlite.sqlite_column_optional_text(stmt, 1), sqlite.sqlite_column_optional_text(stmt, 2),
                        std::nullopt, sqlite.sqlite_column_optional_int64(stmt, 3), std::nullopt};
    const bool has_execution_id = summary.execution_id && *summary.execution_id > 0;
    if (include_execution)
        summary.execution.emplace();

    if (summary.status != TaskStatus::RUNNING)
    {
        if (include_execution && has_execution_id &&
            (summary.status == TaskStatus::FINISHED || summary.status == TaskStatus::FAILED))
        {
            summary.execution = TaskExecutionSummary{TaskExecutionSettlement::SETTLED,
                                                      summary.status == TaskStatus::FINISHED};
        }
        return summary;
    }

    // 保留停在 SQLITE_ROW 的任务查询，两次读取共享当前连接的读事务。
    // 无代次时只为原有的文字提示读取最新旧记录。
    const auto run = sqlite.prepare_statement(summary.execution_id
        ? "SELECT outcome FROM task_runs WHERE task_id = ? AND execution_id = ?"
        : "SELECT outcome FROM task_runs WHERE task_id = ? ORDER BY execution_id DESC LIMIT 1");
    auto *run_stmt = run.get();
    sqlite.bind_statement(run_stmt, 1, task_id);
    if (summary.execution_id)
        sqlite.bind_statement(run_stmt, 2, *summary.execution_id);
    if (sqlite.step_statement(run_stmt).code != SQLITE_ROW)
        return summary;

    summary.settlement_error = "执行结束，未结算";
    if (include_execution && has_execution_id && sqlite3_column_type(run_stmt, 0) == SQLITE_INTEGER)
    {
        const auto outcome = sqlite3_column_int64(run_stmt, 0);
        if (outcome == 0 || outcome == 1)
            summary.execution = TaskExecutionSummary{TaskExecutionSettlement::UNSETTLED, outcome == 1};
    }
    return summary;
}

bool TaskRepository::task_mark_start_failed(Sqlite &sqlite, int task_id, const std::string &error_summary)
{
    const auto statement = sqlite.prepare_statement(
        "UPDATE " + task_table_name_ +
        " SET task_status = ?, error_summary = ?, execution_id = NULL WHERE task_id = ? AND task_status = ?");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, static_cast<int>(TaskStatus::FAILED));
    sqlite.bind_statement(stmt, 2, error_summary);
    sqlite.bind_statement(stmt, 3, task_id);
    sqlite.bind_statement(stmt, 4, static_cast<int>(TaskStatus::PENDING));
    return sqlite.step_statement(stmt).changes == 1;
}

bool TaskRepository::task_mark_running(Sqlite &sqlite, int task_id, std::chrono::system_clock::time_point started_at,
                                       std::int64_t execution_id)
{
    const auto statement = sqlite.prepare_statement(
        "UPDATE " + task_table_name_ +
        " SET task_status = ?, updated_at = ?, execution_id = ? WHERE task_id = ? AND task_status = ?");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, static_cast<int>(TaskStatus::RUNNING));
    sqlite.bind_statement(stmt, 2, started_at);
    sqlite.bind_statement(stmt, 3, execution_id);
    sqlite.bind_statement(stmt, 4, task_id);
    sqlite.bind_statement(stmt, 5, static_cast<int>(TaskStatus::PENDING));
    return sqlite.step_statement(stmt).changes != 0;
}

void TaskRepository::task_clear_runs(Sqlite &sqlite, int task_id)
{
    const auto statement = sqlite.prepare_statement("DELETE FROM task_runs WHERE task_id = ?");
    sqlite.bind_statement(statement.get(), 1, task_id);
    sqlite.step_statement(statement.get());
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

        // INSERT 语句须在 RELEASE 或 ROLLBACK TO 保存点之前释放。
        {
            std::string sql = "INSERT INTO " + task_table_name_ +
                              " (task_id,title,instruction,created_by,assigned_to,task_status,priority,parent_task_id,"
                              "input_json,result_summary,error_summary,created_at,updated_at,finished_at,agent_session_id)"
                              " VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)";
            if (!task_id)
                sql += " RETURNING task_id";
            const auto statement = sqlite.prepare_statement(sql);
            auto *stmt = statement.get();
            sqlite.bind_statement(stmt, 1, task_id);
            sqlite.bind_statement(stmt, 2, task.get_title());
            sqlite.bind_statement(stmt, 3, task.get_instruction());
            sqlite.bind_statement(stmt, 4, task.get_created_by());
            sqlite.bind_statement(stmt, 5, task.get_assigned_to());
            sqlite.bind_statement(stmt, 6, static_cast<int>(task.get_task_status()));
            sqlite.bind_statement(stmt, 7, task.get_priority());
            sqlite.bind_statement(stmt, 8, parent_id);
            sqlite.bind_statement(stmt, 9, task.get_input_json());
            sqlite.bind_statement(stmt, 10, task.get_result_summary());
            sqlite.bind_statement(stmt, 11, task.get_error_summary());

            sqlite.bind_statement(stmt, 12, task.get_created_at());
            sqlite.bind_statement(stmt, 13, task.get_updated_at());
            sqlite.bind_statement(stmt, 14, task.get_finished_at());
            sqlite.bind_statement(stmt, 15, task.get_agent_session_id());

            if (!task_id)
            {
                if (sqlite.step_statement(stmt).code != SQLITE_ROW)
                    throw AgentHubError("Task insert did not return an ID");
                task_id = sqlite.sqlite_column_optional_int(stmt, 0);
                if (!task_id || *task_id <= 0)
                    throw AgentHubError("Database did not allocate a positive task ID");
                // SQLite 允许行引用自身，但新建任务只能引用此前存在的父任务。
                if (task_id == parent_id)
                {
                    failure = TaskCreateStatus::PARENT_NOT_FOUND;
                    throw AgentHubError("Task cannot reference itself as its parent");
                }
            }
            const auto result = sqlite.step_statement(stmt);
            if (result.code != SQLITE_DONE || result.changes == 0)
                throw AgentHubError("Task not inserted");
        }

        if (savepoint_open)
        {
            execute_task_transaction(sqlite, "RELEASE agent_hub_task_create");
            task.set_task_id(*task_id);
        }
        return TaskCreateStatus::CREATED;
    }
    catch (const std::exception &error)
    {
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
    return update_task(sqlite, task, /*update_assignment=*/true, std::nullopt) == TaskUpdateStatus::UPDATED;
}

bool TaskRepository::task_update_state_execute(Sqlite &sqlite, Task &task)
{
    // 分发只更新运行结果。保留数据库里受派者和优先级的原值，包括 NULL。
    return update_task(sqlite, task, /*update_assignment=*/false, std::nullopt) == TaskUpdateStatus::UPDATED;
}

TaskUpdateStatus TaskRepository::task_settle_state_execute(Sqlite &sqlite, Task &task, std::int64_t execution_id)
{
    return update_task(sqlite, task, /*update_assignment=*/false, execution_id);
}

TaskUpdateStatus TaskRepository::update_task(Sqlite &sqlite, Task &task, bool update_assignment,
                                             std::optional<std::int64_t> execution_id)
{
    try
    {
        std::string sql = "UPDATE " + task_table_name_ +
                          " SET task_status=?,result_summary=?,error_summary=?,updated_at=?,finished_at=?";
        if (update_assignment)
            sql += ",priority=?,assigned_to=?";
        // 无代次的状态写回不能沿用上次 V2 执行的代次。
        if (!execution_id)
            sql += ",execution_id=NULL";
        sql += " WHERE task_id=?";
        // 常驻模式按执行代次核对，迟到的旧回报匹配不到行，不会覆盖新执行的结果。
        if (execution_id)
            sql += " AND execution_id=?";
        const auto statement = sqlite.prepare_statement(sql);
        auto *stmt = statement.get();
        sqlite.bind_statement(stmt, 1, static_cast<int>(task.get_task_status()));
        sqlite.bind_statement(stmt, 2, task.get_result_summary());
        sqlite.bind_statement(stmt, 3, task.get_error_summary());
        sqlite.bind_statement(stmt, 4, task.get_updated_at());
        sqlite.bind_statement(stmt, 5, task.get_finished_at());
        int task_id_parameter = 6;
        if (update_assignment)
        {
            sqlite.bind_statement(stmt, 6, task.get_priority());
            sqlite.bind_statement(stmt, 7, task.get_assigned_to());
            task_id_parameter = 8;
        }
        sqlite.bind_statement(stmt, task_id_parameter, task.get_task_id());
        if (execution_id)
            sqlite.bind_statement(stmt, task_id_parameter + 1, *execution_id);

        if (sqlite.step_statement(stmt).changes == 0)
        {
            // 零行匹配不是可恢复故障：任务行不存在，或者这一行已经属于更新的执行代次。
            std::cerr << "TaskRepository: cannot update task " << task.get_task_id() << ": Task not found\n";
            return TaskUpdateStatus::NOT_FOUND;
        }
    }
    catch (const AgentHubError &error)
    {
        std::cerr << "TaskRepository: cannot update task " << task.get_task_id() << ": " << error.what() << '\n';
        return is_retryable_sqlite_error(error) ? TaskUpdateStatus::RETRYABLE : TaskUpdateStatus::PERMANENT;
    }

    return TaskUpdateStatus::UPDATED;
}

std::queue<Task> &TaskRepository::get_tasks()
{
    return tasks_;
}

void TaskRepository::task_run_record(Sqlite &sqlite, int task_id, std::int64_t execution_id, bool cli_succeeded)
{
    // 只保存识别同一次执行所需的键和调用结果，不复制 tasks 的业务约束，也不保存输出正文。
    const auto statement = sqlite.prepare_statement(
        "INSERT OR REPLACE INTO task_runs (task_id, execution_id, outcome) VALUES (?,?,?)");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, task_id);
    sqlite.bind_statement(stmt, 2, execution_id);
    sqlite.bind_statement(stmt, 3, cli_succeeded ? 1 : 0);
    if (sqlite.step_statement(stmt).changes != 1)
        throw AgentHubError("Unsettled task run not recorded");
}
