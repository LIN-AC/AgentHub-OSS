#include "task_scheduler.hpp"

#include <chrono>
#include <utility>

#include "agent_hub_tool.hpp"

namespace
{
std::string session_key(const ScheduledTask &work)
{
    if (!work.session)
        return {};

    // 重复的本地绑定也使用同一个原生会话占用标记。
    auto id = work.session->get_external_id();
    const auto trimmed_id = agent_hub_tool::trim(id);
    if (!trimmed_id.empty())
        id = std::string(trimmed_id);
    for (auto &character : id)
        character = agent_hub_tool::ascii_lower(character);
    return work.platform + '\0' + id;
}
}

// 首次派发的代次由 Scheduler 的创建时间和递增序号组成。
TaskScheduler::TaskScheduler(std::size_t worker_count)
    : worker_count_(worker_count),
      execution_base_(std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch()).count())
{
}

void TaskScheduler::enqueue(ScheduledTask work)
{
    pending_.push_back(std::move(work));
}

void TaskScheduler::enqueue_ready_retry(ScheduledTask work, std::size_t attempt)
{
    ready_retries_.push_back({std::move(work), attempt});
}

std::optional<TaskScheduler::Dispatch> TaskScheduler::take_next()
{
    if (occupied_workers_.size() >= worker_count_)
        return std::nullopt;

    // 到期重试已经占用会话，只补 Worker 空位。
    while (!ready_retries_.empty())
    {
        auto retry = std::move(ready_retries_.front());
        ready_retries_.pop_front();
        const auto execution_id = retry.work.execution_id;
        if (in_flight_.count(execution_id) != 0 && occupied_workers_.insert(execution_id).second)
            return retry;
    }

    for (auto next = pending_.begin(); next != pending_.end(); ++next)
    {
        auto key = session_key(*next);
        if (active_sessions_.count(key) != 0)
            continue;

        auto work = std::move(*next);
        pending_.erase(next);
        work.execution_id = execution_base_ + ++execution_sequence_;
        in_flight_.insert(work.execution_id);
        occupied_workers_.insert(work.execution_id);
        if (!key.empty())
            active_sessions_.emplace(std::move(key), work.execution_id);
        return Dispatch{std::move(work), 1};
    }
    return std::nullopt;
}

void TaskScheduler::release_worker(std::int64_t execution_id)
{
    occupied_workers_.erase(execution_id);
}

void TaskScheduler::finish_execution(const ScheduledTask &work)
{
    const auto execution = in_flight_.find(work.execution_id);
    if (execution == in_flight_.end() || occupied_workers_.count(work.execution_id) != 0)
        return;

    const auto owner = active_sessions_.find(session_key(work));
    if (owner != active_sessions_.end() && owner->second == work.execution_id)
        active_sessions_.erase(owner);
    in_flight_.erase(execution);
}

void TaskScheduler::abandon_ready_retries()
{
    while (!ready_retries_.empty())
    {
        finish_execution(ready_retries_.front().work);
        ready_retries_.pop_front();
    }
}

bool TaskScheduler::has_in_flight() const
{
    return !in_flight_.empty();
}
