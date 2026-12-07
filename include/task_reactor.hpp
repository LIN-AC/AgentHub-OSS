#ifndef TASK_REACTOR_HPP
#define TASK_REACTOR_HPP

#include <chrono>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "cli_worker_pool.hpp"
#include "task.hpp"
#include "thread_queue.hpp"

class TaskDatabase;

struct TaskSubmitResult
{
    TaskSubmitStatus status;
    int task_id = 0;
};

/** @brief 持有 V2 的任务队列、运行状态及会话占用。在各线程之间传递任务和回执。 */
class TaskReactor
{
public:
    TaskReactor(const std::filesystem::path &database, std::size_t worker_count);
    ~TaskReactor();

    TaskSubmitResult submit(Task task);
    std::optional<TaskSummary> query(int task_id);

private:
    using Clock = std::chrono::steady_clock;
    using Event = std::function<void()>;
    using DatabaseCommand = std::function<void(TaskDatabase &)>;
    using SubmissionReply = std::shared_ptr<std::promise<TaskSubmitResult>>;

    enum class TaskStart
    {
        STARTED,
        NOT_PENDING,
        UNAVAILABLE
    };

    struct DatabaseRetry
    {
        Clock::time_point at;
        Event run;
    };

    void run();
    void resolve_submission(ScheduledTask work, SubmissionReply reply);
    void persist_submission(ScheduledTask work, SubmissionReply reply);
    void dispatch_ready();
    void mark_running(ScheduledTask work);
    void on_mark_running(ScheduledTask work, TaskStart outcome, std::chrono::system_clock::time_point started_at);
    void on_worker_done(ScheduledTask work);
    void save_result(ScheduledTask work);
    void release(const ScheduledTask &work);
    void retry_database(Event operation);

    ThreadQueue<Event> events_;
    ThreadQueue<DatabaseCommand> database_commands_;
    CliWorkerPool workers_;
    std::thread database_thread_;
    std::thread reactor_thread_;

    std::deque<ScheduledTask> pending_;
    std::deque<DatabaseRetry> database_retries_;
    std::unordered_set<std::string> active_sessions_;
    std::unordered_map<int, Agent> agents_;
    std::size_t worker_count_;
    std::size_t occupied_workers_ = 0;
    std::size_t in_flight_ = 0;
    bool stopping_ = false;
};

#endif
