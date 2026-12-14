#ifndef TASK_DATABASE_HPP
#define TASK_DATABASE_HPP

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <unordered_map>

#include "agent.hpp"
#include "agent_session_repository.hpp"
#include "task_batch.hpp"
#include "task_repository.hpp"

struct TaskSettlementResult
{
    TaskUpdateStatus outcome;
    bool recorded;
    std::vector<int> ready_task_ids{};
};

/**
 * @brief SQLite 线程独占的持久化入口。构造、调用和析构均在 SQLite 线程完成。
 *        按需查询和写回任务及会话。初始化时校验任务表结构。
 */
class TaskDatabase
{
public:
    explicit TaskDatabase(const std::filesystem::path &database);

    std::unordered_map<int, Agent> load_agents();
    std::optional<AgentSession> find_session(std::int64_t session_id);
    TaskCreateStatus create_task(Task &task);
    std::string dag_idempotency_scope(std::int64_t principal_id);
    std::optional<TaskBatchSubmitResult> find_batch_submission(const TaskBatchIdempotency &idempotency,
                                                              std::size_t task_count);
    /** @brief 事务内重查幂等回执，或一起写入批次的任务、依赖边和回执。 */
    TaskBatchSubmitResult create_batch(std::vector<Task> &tasks, const TaskBatchDependencies &dependencies,
                                      const std::optional<TaskBatchIdempotency> &idempotency);
    std::optional<TaskSummary> query(int task_id, bool include_execution = false);
    /** @brief 在同一事务内抢占 PENDING 任务并清理其旧执行记录，提交后才返回成功。 */
    bool mark_running(int task_id, std::chrono::system_clock::time_point started_at, std::int64_t execution_id);
    /** @brief 结束失败的抢占事务后，独立写回启动失败。 */
    bool mark_start_failed(int task_id, const std::string &error_summary);
    /** @brief 写回当前代次。屏障任务成功结算时，同时提交依赖边变更并回传可放行的 ID。 */
    TaskSettlementResult settle_result(Task &task, std::int64_t execution_id, const AgentSession *session,
                                       bool release_dependencies);

private:
    Sqlite sqlite_;
    TaskRepository tasks_;
    AgentSessionRepository sessions_;
};

#endif
