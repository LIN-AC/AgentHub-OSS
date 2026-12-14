#ifndef CLI_WORKER_POOL_HPP
#define CLI_WORKER_POOL_HPP

#include <atomic>
#include <cstddef>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

#include "cli_runtime.hpp"
#include "scheduled_task.hpp"
#include "thread_queue.hpp"

/** @brief 并行执行 CLI 任务。完成回调在工作线程内运行。析构时处理完队列并等待线程退出。 */
class CliWorkerPool
{
public:
    explicit CliWorkerPool(std::size_t concurrency);
    ~CliWorkerPool();

    CliWorkerPool(const CliWorkerPool &) = delete;
    CliWorkerPool &operator=(const CliWorkerPool &) = delete;

    void submit(ScheduledTask work, std::function<void(ScheduledTask)> complete);
#ifdef _WIN32
    /** @brief 绑定当前已发布的执行。不等待原生回执，未发布时返回空操作。 */
    BoundAppend bind_append_message(int task_id, const std::string &body, MessageIntent intent);
#endif

private:
    struct Job
    {
        ScheduledTask work;
        std::function<void(ScheduledTask)> complete;
    };

    void run();
    void close_and_join();

#ifdef _WIN32
    struct ActiveJob
    {
        explicit ActiveJob(bool use_runtime) : use_runtime(use_runtime), published(!use_runtime) {}

        std::mutex mutex;
        const bool use_runtime;
        std::atomic<bool> published; // 接入线程读取，不等待 mutex 下的原生发送。
        CliRuntime *runtime = nullptr; // 由执行此任务的 Worker 持有，退出前在同一把锁下清除。
    };

    void execute_active_job(ScheduledTask &work);
    std::mutex active_mutex_;
    std::unordered_map<int, std::shared_ptr<ActiveJob>> active_jobs_;
#endif

    ThreadQueue<Job> jobs_;
    std::vector<std::thread> workers_;
};

#endif
