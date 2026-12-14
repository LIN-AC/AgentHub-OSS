#include "task_scheduler.hpp"

#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

namespace
{
void require(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}

ScheduledTask make_work(int task_id, const std::string &platform = "codex", const char *native_id = nullptr,
                        int binding_id = 0)
{
    Task task;
    task.set_task_id(task_id);
    std::optional<AgentSession> session;
    if (native_id != nullptr)
    {
        session.emplace();
        session->set_session_id(binding_id);
        session->set_agent_id(1);
        session->set_external_id(native_id);
    }

    return {std::move(task), platform, {}, std::move(session)};
}

auto take(TaskScheduler &scheduler, int task_id, const char *when)
{
    auto dispatch = scheduler.take_next();
    if (!dispatch)
        throw std::runtime_error(std::string(when) + ": no dispatch returned");

    const int actual = dispatch->work.task.get_task_id();
    if (actual != task_id)
        throw std::runtime_error(std::string(when) + ": expected task " + std::to_string(task_id) +
                                 ", got " + std::to_string(actual));
    require(dispatch->work.execution_id > 0, "a dispatch should carry a positive execution generation");
    return std::move(*dispatch);
}

void complete(TaskScheduler &scheduler, const ScheduledTask &work)
{
    scheduler.release_worker(work.execution_id);
    scheduler.finish_execution(work);
}

void capacity_and_fifo()
{
    TaskScheduler scheduler(2);
    require(!scheduler.has_in_flight() && !scheduler.take_next(), "an empty scheduler should be idle");

    scheduler.enqueue(make_work(1));
    scheduler.enqueue(make_work(2));
    scheduler.enqueue(make_work(3));
    scheduler.enqueue(make_work(4));
    require(!scheduler.has_in_flight(), "enqueue should not count as an active execution");

    const auto first = take(scheduler, 1, "first available worker");
    const auto second = take(scheduler, 2, "second available worker");
    require(first.attempt == 1 && second.attempt == 1, "fresh dispatches should begin at attempt one");
    require(first.work.execution_id != second.work.execution_id, "concurrent tasks should have different generations");
    require(scheduler.has_in_flight(), "dispatch should track both active executions");
    require(!scheduler.take_next(), "two occupied workers should prevent a third dispatch");
    scheduler.finish_execution(first.work);
    require(!scheduler.take_next(), "settlement must not free a worker that has not returned");

    scheduler.release_worker(first.work.execution_id);
    scheduler.release_worker(first.work.execution_id);
    require(scheduler.has_in_flight(), "releasing a worker should keep the execution active until settlement");
    const auto third = take(scheduler, 3, "freed worker before first result is settled");
    require(!scheduler.take_next(), "a duplicate worker return must not create another slot");
    complete(scheduler, second.work);
    const auto fourth = take(scheduler, 4, "next FIFO job when the second worker returns");
    complete(scheduler, third.work);
    complete(scheduler, fourth.work);
    require(scheduler.has_in_flight(), "the first execution should still be active");
    scheduler.finish_execution(first.work);
    require(!scheduler.has_in_flight() && !scheduler.take_next(), "settling every execution should return to idle");
}

void busy_session_does_not_block_other_work()
{
    TaskScheduler scheduler(2);
    scheduler.enqueue(make_work(10, "codex", "Native-Foo", 101));
    scheduler.enqueue(make_work(11, "codex", "\t native-foo \r", 102));
    scheduler.enqueue(make_work(12, "codex", "other-native", 103));
    scheduler.enqueue(make_work(13, "qoder", "Native-Foo", 104));

    const auto first = take(scheduler, 10, "first local binding");
    const auto unrelated = take(scheduler, 12, "skip a busy native session");
    complete(scheduler, unrelated.work);
    const auto other_platform = take(scheduler, 13, "same native text on a different platform");
    complete(scheduler, other_platform.work);

    scheduler.release_worker(first.work.execution_id);
    require(!scheduler.take_next(), "releasing a worker must not release its native session");
    scheduler.finish_execution(first.work);
    const auto alias = take(scheduler, 11, "second local binding after native session settlement");
    complete(scheduler, alias.work);
    require(!scheduler.has_in_flight(), "all native-session work should settle");
}

void stale_generation_cannot_release_current_work()
{
    TaskScheduler scheduler(1);
    scheduler.enqueue(make_work(20, "codex", "native", 201));
    const auto previous = take(scheduler, 20, "original execution");
    complete(scheduler, previous.work);

    scheduler.enqueue(make_work(20, "codex", "native", 201));
    scheduler.enqueue(make_work(21, "codex", "NATIVE", 202));
    scheduler.enqueue(make_work(22));
    const auto current = take(scheduler, 20, "new execution of the same task");
    require(previous.work.execution_id != current.work.execution_id, "a new execution must receive a different generation");

    scheduler.release_worker(previous.work.execution_id);
    scheduler.finish_execution(previous.work);
    require(scheduler.has_in_flight(), "a late settlement must not retire the current generation");
    require(!scheduler.take_next(), "a late worker return must not free the current worker");

    scheduler.release_worker(current.work.execution_id);
    const auto independent = take(scheduler, 22, "the current worker may return while the session stays busy");
    complete(scheduler, independent.work);
    require(!scheduler.take_next(), "a late settlement must not release the current generation's session");
    scheduler.finish_execution(current.work);
    const auto next = take(scheduler, 21, "next task once the current generation settles");
    complete(scheduler, next.work);
    require(!scheduler.has_in_flight(), "the stale notification must not upset the execution count");
}

void ready_retry_takes_next_worker()
{
    TaskScheduler scheduler(1);
    scheduler.enqueue(make_work(30, "codex", "retry-session", 301));
    scheduler.enqueue(make_work(31, "codex", "retry-session", 302));
    scheduler.enqueue(make_work(32, "codex", "independent-session", 303));

    const auto original = take(scheduler, 30, "first attempt");
    scheduler.release_worker(original.work.execution_id);
    const auto independent = take(scheduler, 32, "run other work during the retry backoff");

    scheduler.enqueue_ready_retry(original.work, 2);
    scheduler.enqueue(make_work(33, "codex", "another-session", 304));
    require(!scheduler.take_next(), "a ready retry must wait when no worker is available");
    complete(scheduler, independent.work);

    const auto retry = take(scheduler, 30, "ready retry ahead of a fresh pending task");
    require(retry.attempt == 2, "redispatch should preserve the supplied retry attempt");
    require(retry.work.execution_id == original.work.execution_id, "retry should preserve its execution generation");
    scheduler.release_worker(retry.work.execution_id);

    const auto fresh = take(scheduler, 33, "independent work while the retried session is still finishing");
    complete(scheduler, fresh.work);
    require(!scheduler.take_next(), "the follow-up must wait for the retry to settle");
    scheduler.finish_execution(retry.work);
    const auto follow_up = take(scheduler, 31, "follow-up after the retry settles");
    complete(scheduler, follow_up.work);
    require(!scheduler.has_in_flight(), "a retried execution must be retired once");
}

void abandon_ready_retries()
{
    TaskScheduler scheduler(2);
    scheduler.enqueue(make_work(40, "codex", "first-session", 401));
    scheduler.enqueue(make_work(41, "codex", "second-session", 402));
    scheduler.enqueue(make_work(42));
    const auto first = take(scheduler, 40, "first retry candidate");
    const auto second = take(scheduler, 41, "second retry candidate");

    scheduler.release_worker(first.work.execution_id);
    const auto running = take(scheduler, 42, "other execution still running at shutdown");
    scheduler.release_worker(second.work.execution_id);
    scheduler.enqueue_ready_retry(first.work, 2);
    scheduler.enqueue_ready_retry(second.work, 2);

    scheduler.abandon_ready_retries();
    scheduler.abandon_ready_retries();
    require(scheduler.has_in_flight(), "abandoning ready retries must keep an unrelated execution active");
    require(!scheduler.take_next(), "abandoned work must not be dispatched");

    scheduler.enqueue(make_work(43, "codex", "first-session", 403));
    scheduler.enqueue(make_work(44, "codex", "second-session", 404));
    const auto next_first = take(scheduler, 43, "first abandoned retry should release its session");
    require(!scheduler.take_next(), "abandoning retries must not return the unrelated worker");
    complete(scheduler, running.work);
    const auto next_second = take(scheduler, 44, "second abandoned retry should release its session");
    complete(scheduler, next_first.work);
    complete(scheduler, next_second.work);
    require(!scheduler.has_in_flight(), "abandoning ready retries must let the scheduler reach idle");
}
}

int main()
{
    try
    {
        capacity_and_fifo();
        busy_session_does_not_block_other_work();
        stale_generation_cannot_release_current_work();
        ready_retry_takes_next_worker();
        abandon_ready_retries();
    }
    catch (const std::exception &error)
    {
        std::cerr << "Scheduler test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "Scheduler tests passed\n";
}
