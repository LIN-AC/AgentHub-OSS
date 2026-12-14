#ifndef TASK_COORDINATOR_HPP
#define TASK_COORDINATOR_HPP

#include <chrono>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "cli_worker_pool.hpp"
#include "task.hpp"
#include "task_batch.hpp"
#include "task_database_executor.hpp"
#include "task_scheduler.hpp"
#include "thread_queue.hpp"

struct TaskSubmitResult
{
    TaskSubmitStatus status;
    int task_id = 0;
};

/** @brief 协调 V2 的事件、任务派发和数据库回执。调度状态由协调线程内的 Scheduler 管理。 */
class TaskCoordinator
{
public:
    TaskCoordinator(const std::filesystem::path &database, std::size_t worker_count);
    ~TaskCoordinator();

    TaskSubmitResult submit(Task task);
    /** @brief 提交同批任务和显式依赖，或重放持久化的幂等回执。 */
    TaskBatchSubmitResult submit_batch(std::vector<TaskBatchEntry> batch,
                                      std::optional<TaskBatchIdempotency> idempotency = std::nullopt);
    std::string dag_idempotency_scope(std::int64_t principal_id);
    std::optional<TaskSummary> query(int task_id, bool include_execution = false);
#ifdef _WIN32
    /** @brief 绑定当前已发布的 Worker 执行。调用返回的操作才等待追加回执。 */
    BoundAppend bind_append_message(int task_id, const std::string &body, MessageIntent intent);
#endif

private:
    using Clock = std::chrono::steady_clock;
    using Event = std::function<void()>;
    using SubmissionReply = std::shared_ptr<std::promise<TaskSubmitResult>>;
    using BatchReply = std::shared_ptr<std::promise<TaskBatchSubmitResult>>;

    enum class TaskStart
    {
        STARTED,
        NOT_PENDING,
        UNAVAILABLE, // 锁争用等暂时性故障，可退避重试
        REJECTED     // 永久错误，CLI 未启动，直接放弃
    };

    struct DatabaseRetry
    {
        Clock::time_point at;
        std::size_t attempt;
        Event run;
    };

    void run();
    TaskSubmitStatus prepare_submission(const Task &task, ScheduledTask &work) const;
    void resolve_submission(ScheduledTask work, SubmissionReply reply);
    void persist_submission(ScheduledTask work, SubmissionReply reply);
    void resolve_batch_submission(std::vector<ScheduledTask> work, TaskBatchDependencies dependencies,
                                  std::optional<TaskBatchIdempotency> idempotency, BatchReply reply);
    void persist_batch_submission(std::vector<ScheduledTask> work, TaskBatchDependencies dependencies,
                                  std::optional<TaskBatchIdempotency> idempotency, BatchReply reply);
    void dispatch_ready();
    void mark_running(ScheduledTask work, std::size_t attempt);
    void on_mark_running(ScheduledTask work, TaskStart outcome, std::chrono::system_clock::time_point started_at,
                         std::size_t attempt);
    void on_worker_done(ScheduledTask work);
    void save_result(ScheduledTask work, std::size_t attempt);
    void enqueue_ready_retry(ScheduledTask work, std::size_t attempt);
    void retry_database(Event operation, std::size_t attempt);

    ThreadQueue<Event> events_;
    CliWorkerPool workers_;
    TaskScheduler scheduler_;
    TaskDatabaseExecutor database_executor_;
    const std::unordered_map<int, Agent> agents_;
    std::thread coordinator_thread_;

    std::deque<DatabaseRetry> database_retries_;
    // 仅保留本进程已提交的阻塞任务。前置 ID 标识哪些 FINISHED 写回需要走屏障事务。
    std::unordered_map<int, ScheduledTask> blocked_tasks_;
    std::unordered_set<int> prerequisites_;
    /** @brief 未持久化的启动失败，仅在本进程查询到任务仍为 PENDING 时展示。 */
    std::unordered_map<int, std::string> start_failures_;
    /** @brief 结算失败的任务、执行代次及原因。整库都写不进去时只能留在内存里，重启后丢失。 */
    std::map<std::pair<int, std::int64_t>, std::string> settlement_failures_;
    bool stopping_ = false;
};

#endif
