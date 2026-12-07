#ifndef CLI_WORKER_POOL_HPP
#define CLI_WORKER_POOL_HPP

#include <cstddef>
#include <functional>
#include <thread>
#include <vector>

#include "task_execution.hpp"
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

private:
    struct Job
    {
        ScheduledTask work;
        std::function<void(ScheduledTask)> complete;
    };

    void run();
    void close_and_join();

    ThreadQueue<Job> jobs_;
    std::vector<std::thread> workers_;
};

#endif
