#ifndef TASK_REPOSITORY_HPP
#define TASK_REPOSITORY_HPP

#include "sqlite.hpp"
#include "task_batch.hpp"

#include <optional>
#include <queue>
#include <vector>

/**
 * @brief 处理任务的数据库查询、插入和更新，禁止删除任务。初始化时可同步载入待处理任务。
 * 该类负责 tasks、task_runs、任务依赖边和 DAG 提交设置及回执的 SQL；语句由各方法的局部 RAII 对象管理。
 * LOAD 同步加载未完成任务，SKIP 仅校验表结构；初始化失败抛出带原始诊断的错误。
 * 新建任务时，如果任务ID已存在，则会返回错误。分发层在插入成功后将新任务追加到队尾。
 * LOAD 读取除 FINISHED 以外的任务，包括 RUNNING；分发层负责调度与执行结果写回。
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

    bool task_insert_execute(Sqlite &sqlite, Task &task);
    /** @brief 插入新任务，由数据库分配 ID，落库成功后写回 task。 */
    TaskCreateStatus task_create_execute(Sqlite &sqlite, Task &task);
    /** @brief 读取 DAG 提交开关。缺设置表为关闭，存在无效设置或启用时缺依赖表结构则抛异常。 */
    bool dag_submission_enabled(Sqlite &sqlite);
    /** @brief 读取幂等数据库标识，缺迁移或标识无效时抛异常。 */
    std::string dag_idempotency_database_id(Sqlite &sqlite);
    std::optional<TaskBatchReceipt> find_dag_receipt(Sqlite &sqlite, const TaskBatchIdempotency &idempotency);
    /** @brief 在提交批次的事务中写入回执及按输入排序的任务 ID。 */
    void add_dag_receipt(Sqlite &sqlite, const TaskBatchIdempotency &idempotency, const std::vector<int> &task_ids);
    /** @brief 写入一条未满足的依赖。调用者负责整个批次的事务。 */
    void add_dependency(Sqlite &sqlite, int task_id, int prerequisite_id);
    /** @brief 删除已满足的边，返回其中已无剩余依赖的下游 ID。由调用者提交事务。 */
    std::vector<int> satisfy_dependencies(Sqlite &sqlite, int prerequisite_id);
    /** @brief 同一快照读取任务及执行记录，按需返回结构化证据。任务不存在时返回空值。 */
    std::optional<TaskSummary> task_summary(Sqlite &sqlite, int task_id, bool include_execution = false);
    /** @brief 仅在任务为 PENDING 时写入 RUNNING 和当前执行代次。抢占事务由调用方管理。 */
    bool task_mark_running(Sqlite &sqlite, int task_id, std::chrono::system_clock::time_point started_at,
                           std::int64_t execution_id);
    /** @brief 抢占成功后，在同一事务中清理该任务的旧执行记录。 */
    void task_clear_runs(Sqlite &sqlite, int task_id);
    /** @brief 仅将仍为 PENDING 的原任务标记为启动失败。返回是否写入一行。 */
    bool task_mark_start_failed(Sqlite &sqlite, int task_id, const std::string &error_summary);
    /** @brief 更新任务状态、结果、优先级和受派者。 */
    bool task_update_execute(Sqlite &sqlite, Task &task);
    /** @brief 按 task_id 写回执行状态、结果和时间。 */
    bool task_update_state_execute(Sqlite &sqlite, Task &task);
    /** @brief 按 task_id 和执行代次写回终态，并区分零行匹配与数据库故障。代次不符时不会覆盖新执行的结果。 */
    TaskUpdateStatus task_settle_state_execute(Sqlite &sqlite, Task &task, std::int64_t execution_id);
    /** @brief 记录一次执行已结束但主表未能结算。未写入一行时抛出异常。 */
    void task_run_record(Sqlite &sqlite, int task_id, std::int64_t execution_id, bool cli_succeeded);
    std::queue<Task> &get_tasks();

private:
    void verify_v1_database(Sqlite &sqlite);
    bool has_table(Sqlite &sqlite, const std::string &name);
    void verify_task_dependencies(Sqlite &sqlite);
    void verify_task_runs(Sqlite &sqlite);
    void verify_execution_id(Sqlite &sqlite);
    void initialize_tasks(Sqlite &sqlite, PendingTasks pending_tasks);
    bool task_exists(Sqlite &sqlite, int task_id);
    TaskCreateStatus insert_task(Sqlite &sqlite, Task &task, std::optional<int> task_id);
    TaskUpdateStatus update_task(Sqlite &sqlite, Task &task, bool update_assignment,
                                 std::optional<std::int64_t> execution_id);

    std::string task_table_name_;
    std::queue<Task> tasks_;
};

#endif // TASK_REPOSITORY_HPP
