#include "cli_worker_pool.hpp"

#include <iostream>
#include <utility>

#include "agent_hub_error.hpp"
#include "task_execution.hpp"

CliWorkerPool::CliWorkerPool(std::size_t concurrency)
{
    if (concurrency == 0)
        throw AgentHubError("CLI worker count must be positive");

    workers_.reserve(concurrency);
    try
    {
        while (workers_.size() < concurrency)
            workers_.emplace_back(&CliWorkerPool::run, this);
    }
    catch (...)
    {
        close_and_join();
        throw;
    }
}

CliWorkerPool::~CliWorkerPool()
{
    close_and_join();
}

void CliWorkerPool::submit(ScheduledTask work, std::function<void(ScheduledTask)> complete)
{
    if (!complete)
        throw AgentHubError("CLI task requires a completion callback");
    if (!jobs_.push({std::move(work), std::move(complete)}))
        throw AgentHubError("CLI worker pool is closed");
}

#ifdef _WIN32
BoundAppend CliWorkerPool::bind_append_message(int task_id, const std::string &body, MessageIntent intent)
{
    std::shared_ptr<ActiveJob> job;
    {
        const std::lock_guard<std::mutex> lock(active_mutex_);
        const auto active = active_jobs_.find(task_id);
        if (active == active_jobs_.end() || !active->second->published.load())
            return {};
        job = active->second;
    }

    return [job = std::move(job), body = std::string(body), intent]() -> std::optional<AppendOutcome> {
        // 出队后只复核绑定的执行。此锁同时保护 Runtime 的发送和销毁。
        const std::lock_guard<std::mutex> lock(job->mutex);
        if (!job->published.load())
            return std::nullopt;
        if (!job->use_runtime)
            return AppendOutcome::Unsupported;
        if (!job->runtime)
            return std::nullopt;
        try
        {
            return job->runtime->append_message(body, intent);
        }
        catch (...)
        {
            return AppendOutcome::DeliveryUnknown;
        }
    };
}

void CliWorkerPool::execute_active_job(ScheduledTask &work)
{
    const int task_id = work.task.get_task_id();
    const auto runtime_adapter = work.invocation.runtime;
    const auto job = std::make_shared<ActiveJob>(runtime_adapter != nullptr);
    {
        const std::lock_guard<std::mutex> lock(active_mutex_);
        active_jobs_.insert_or_assign(task_id, job);
    }
    if (runtime_adapter)
    {
        const auto publish = [&](CliRuntime *runtime) {
            // 撤下入口时先拒绝新请求和排队请求，再等待已开始的发送。
            if (!runtime)
                job->published.store(false);
            const std::lock_guard<std::mutex> lock(job->mutex);
            job->runtime = runtime;
            if (runtime)
                job->published.store(true);
        };
        execute_scheduled_task(work, [&](const std::string &prompt) {
            return runtime_adapter(prompt, work.model, publish);
        });
    }
    else
    {
        execute_scheduled_task(work);
    }
    job->published.store(false);
    {
        const std::lock_guard<std::mutex> lock(active_mutex_);
        const auto active = active_jobs_.find(task_id);
        // 共享对象的身份绑定本次执行。迟到的清理不能移除另一执行的入口。
        if (active != active_jobs_.end() && active->second == job)
            active_jobs_.erase(active);
    }
}
#endif

void CliWorkerPool::run()
{
    while (auto job = jobs_.pop())
    {
        try
        {
#ifdef _WIN32
            execute_active_job(job->work);
#else
            execute_scheduled_task(job->work);
#endif
            job->complete(std::move(job->work));
        }
        catch (...)
        {
            std::cerr << "CLI worker could not report task completion\n";
        }
    }
}

void CliWorkerPool::close_and_join()
{
    jobs_.close();
    for (auto &worker : workers_)
        worker.join();
}
