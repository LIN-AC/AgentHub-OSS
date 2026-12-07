#include "cli_worker_pool.hpp"

#include <iostream>
#include <utility>

#include "agent_hub_error.hpp"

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

void CliWorkerPool::run()
{
    while (auto job = jobs_.pop())
    {
        try
        {
            execute_scheduled_task(job->work);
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
