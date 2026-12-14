#ifndef TASK_SCHEDULER_HPP
#define TASK_SCHEDULER_HPP

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "scheduled_task.hpp"

/** @brief 由协调线程独占。管理派发顺序、执行代次以及 Worker 和原生会话的占用。 */
class TaskScheduler
{
public:
    struct Dispatch
    {
        ScheduledTask work;
        std::size_t attempt;
    };

    explicit TaskScheduler(std::size_t worker_count);

    void enqueue(ScheduledTask work);
    /** @brief 将已到期的抢占重试排到普通待办之前，保留原执行代次。 */
    void enqueue_ready_retry(ScheduledTask work, std::size_t attempt);
    std::optional<Dispatch> take_next();

    /** @brief 归还 Worker，当前代次与原生会话仍在途。 */
    void release_worker(std::int64_t execution_id);
    /** @brief 结束已归还 Worker 的代次，解除该代次自己的会话占用。 */
    void finish_execution(const ScheduledTask &work);
    /** @brief 停机时结束已到期但尚未再次抢占的代次。 */
    void abandon_ready_retries();
    bool has_in_flight() const;

private:
    std::deque<ScheduledTask> pending_;
    std::deque<Dispatch> ready_retries_;
    // Worker 归还后，执行代次继续在途，直到结算或放弃。
    std::unordered_set<std::int64_t> occupied_workers_;
    std::unordered_set<std::int64_t> in_flight_;
    std::unordered_map<std::string, std::int64_t> active_sessions_;
    const std::size_t worker_count_;
    const std::int64_t execution_base_;
    std::int64_t execution_sequence_ = 0;
};

#endif
