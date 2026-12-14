#include "task_coordinator.hpp"

#include <algorithm>
#include <exception>
#include <iostream>
#include <utility>

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "cli_adapter.hpp"
#include "task_database.hpp"

namespace
{
void initialize_pending(Task &task)
{
    task.set_task_status(TaskStatus::PENDING);
    task.set_created_at(std::chrono::system_clock::now());
    task.set_updated_at(std::nullopt);
    task.set_finished_at(std::nullopt);
    task.set_result_summary(std::nullopt);
    task.set_error_summary(std::nullopt);
    if (task.get_input_json().empty())
        task.set_input_json("{}");
}

TaskSubmitStatus submission_status(TaskCreateStatus result)
{
    return result == TaskCreateStatus::PARENT_NOT_FOUND ? TaskSubmitStatus::PARENT_NOT_FOUND
                                                       : TaskSubmitStatus::UNAVAILABLE;
}
}

TaskCoordinator::TaskCoordinator(const std::filesystem::path &database, std::size_t worker_count)
    : workers_(worker_count), scheduler_(worker_count), agents_(database_executor_.start(database))
{
    coordinator_thread_ = std::thread([this] { run(); });
}

TaskCoordinator::~TaskCoordinator()
{
    events_.push([this] { stopping_ = true; });
    coordinator_thread_.join();
    database_executor_.close_and_join();
}

TaskSubmitResult TaskCoordinator::submit(Task task)
{
    auto reply = std::make_shared<std::promise<TaskSubmitResult>>();
    auto response = reply->get_future();
    events_.push([this, reply, task = std::move(task)]() mutable {
        ScheduledTask work;
        const auto status = prepare_submission(task, work);
        if (status != TaskSubmitStatus::ACCEPTED)
        {
            reply->set_value({status});
            return;
        }
        resolve_submission(std::move(work), reply);
    });
    return response.get();
}

TaskBatchSubmitResult TaskCoordinator::submit_batch(std::vector<TaskBatchEntry> batch,
                                                    std::optional<TaskBatchIdempotency> idempotency)
{
    if (idempotency)
    {
        // 已提交批次可以重放，即使 Agent 或会话配置已经改变。
        auto lookup = std::make_shared<std::promise<std::optional<TaskBatchSubmitResult>>>();
        auto found = lookup->get_future();
        database_executor_.post([lookup, key = *idempotency, count = batch.size()](TaskDatabase &database) {
            try
            {
                lookup->set_value(database.find_batch_submission(key, count));
            }
            catch (...)
            {
                lookup->set_exception(std::current_exception());
            }
        });
        if (auto existing = found.get())
            return std::move(*existing);
    }

    auto dependencies = resolve_batch_dependencies(batch);
    if (!dependencies)
        return {TaskSubmitStatus::INVALID_TASK};

    auto reply = std::make_shared<std::promise<TaskBatchSubmitResult>>();
    auto response = reply->get_future();
    events_.push([this, reply, batch = std::move(batch), dependencies = std::move(*dependencies),
                  idempotency = std::move(idempotency)]() mutable {
        std::vector<ScheduledTask> work;
        work.reserve(batch.size());
        for (const auto &entry : batch)
        {
            const auto status = prepare_submission(entry.task, work.emplace_back());
            if (status != TaskSubmitStatus::ACCEPTED)
            {
                reply->set_value({status});
                return;
            }
        }
        resolve_batch_submission(std::move(work), std::move(dependencies), std::move(idempotency), reply);
    });
    return response.get();
}

std::string TaskCoordinator::dag_idempotency_scope(std::int64_t principal_id)
{
    auto reply = std::make_shared<std::promise<std::string>>();
    auto response = reply->get_future();
    database_executor_.post([reply, principal_id](TaskDatabase &database) {
        try
        {
            reply->set_value(database.dag_idempotency_scope(principal_id));
        }
        catch (...)
        {
            reply->set_exception(std::current_exception());
        }
    });
    return response.get();
}

TaskSubmitStatus TaskCoordinator::prepare_submission(const Task &task, ScheduledTask &work) const
{
    const auto assigned_to = task.get_assigned_to();
    if (!assigned_to || *assigned_to <= 0)
        return TaskSubmitStatus::INVALID_TASK;

    const auto agent = agents_.find(*assigned_to);
    if (agent == agents_.end() || !agent->second.get_enabled())
        return TaskSubmitStatus::AGENT_UNAVAILABLE;
    const auto &config = agent->second;
    const auto invocation = resolve_cli_invocation(config.get_platform(), config.get_invoke_type());
    if (!invocation.cli && !invocation.runtime)
        return TaskSubmitStatus::AGENT_UNAVAILABLE;

    const auto parent_id = task.get_parent_task_id();
    const auto session_id = task.get_agent_session_id();
    if (!agent_hub_tool::has_text(task.get_title()) || !agent_hub_tool::has_text(task.get_instruction()) ||
        (parent_id && *parent_id < 0) || (session_id && *session_id <= 0))
        return TaskSubmitStatus::INVALID_TASK;
    if (invocation.runtime && session_id)
        return TaskSubmitStatus::SESSION_UNSUPPORTED;

    work.task = task;
    work.platform = config.get_platform();
    work.model = config.get_endpoint();
    work.invocation = invocation;
    return TaskSubmitStatus::ACCEPTED;
}

#ifdef _WIN32
BoundAppend TaskCoordinator::bind_append_message(int task_id, const std::string &body, MessageIntent intent)
{
    return workers_.bind_append_message(task_id, body, intent);
}
#endif

void TaskCoordinator::resolve_submission(ScheduledTask work, SubmissionReply reply)
{
    const auto session_id = work.task.get_agent_session_id();
    if (!session_id)
    {
        persist_submission(std::move(work), reply);
        return;
    }

    database_executor_.post([this, work = std::move(work), reply, session_id](TaskDatabase &database) mutable {
        try
        {
            // 数据库线程只取事实，由调度线程判断引用是否满足任务要求。
            auto session = database.find_session(*session_id);
            events_.push([this, work = std::move(work), reply, session = std::move(session)]() mutable {
                if (!session || work.task.get_assigned_to() != session->get_agent_id())
                {
                    const auto parent_id = work.task.get_parent_task_id();
                    if (!parent_id)
                    {
                        reply->set_value({TaskSubmitStatus::SESSION_MISMATCH});
                        return;
                    }

                    // 请求已因会话无效而拒绝。双重错误仍优先报告缺少父任务。
                    database_executor_.post([reply, parent_id](TaskDatabase &database) {
                        try
                        {
                            const auto status = database.query(*parent_id) ? TaskSubmitStatus::SESSION_MISMATCH
                                                                           : TaskSubmitStatus::PARENT_NOT_FOUND;
                            reply->set_value({status});
                        }
                        catch (const std::exception &error)
                        {
                            std::cerr << "Cannot read parent task: " << error.what() << '\n';
                            reply->set_value({TaskSubmitStatus::UNAVAILABLE});
                        }
                    });
                    return;
                }

                work.session = std::move(session);
                persist_submission(std::move(work), reply);
            });
        }
        catch (const std::exception &error)
        {
            std::cerr << "Cannot read task session: " << error.what() << '\n';
            reply->set_value({TaskSubmitStatus::UNAVAILABLE});
        }
    });
}

void TaskCoordinator::persist_submission(ScheduledTask work, SubmissionReply reply)
{
    initialize_pending(work.task);

    database_executor_.post([this, work = std::move(work), reply](TaskDatabase &database) mutable {
        try
        {
            const auto outcome = database.create_task(work.task);
            if (outcome != TaskCreateStatus::CREATED)
            {
                reply->set_value({submission_status(outcome)});
                return;
            }

            events_.push([this, work = std::move(work), reply]() mutable {
                const int task_id = work.task.get_task_id();
                scheduler_.enqueue(std::move(work));
                reply->set_value({TaskSubmitStatus::ACCEPTED, task_id});
            });
        }
        catch (const std::exception &error)
        {
            std::cerr << "Cannot submit task: " << error.what() << '\n';
            reply->set_value({TaskSubmitStatus::UNAVAILABLE});
        }
    });
}

void TaskCoordinator::resolve_batch_submission(std::vector<ScheduledTask> work, TaskBatchDependencies dependencies,
                                                std::optional<TaskBatchIdempotency> idempotency, BatchReply reply)
{
    database_executor_.post([this, work = std::move(work), dependencies = std::move(dependencies),
                             idempotency = std::move(idempotency), reply](TaskDatabase &database) mutable {
        try
        {
            for (auto &item : work)
            {
                if (const auto session_id = item.task.get_agent_session_id())
                    item.session = database.find_session(*session_id);
            }
            events_.push([this, work = std::move(work), dependencies = std::move(dependencies),
                          idempotency = std::move(idempotency), reply]() mutable {
                for (const auto &item : work)
                {
                    if (item.task.get_agent_session_id() &&
                        (!item.session || item.task.get_assigned_to() != item.session->get_agent_id()))
                    {
                        reply->set_value({TaskSubmitStatus::SESSION_MISMATCH});
                        return;
                    }
                }
                persist_batch_submission(std::move(work), std::move(dependencies), std::move(idempotency), reply);
            });
        }
        catch (const std::exception &error)
        {
            std::cerr << "Cannot read task batch sessions: " << error.what() << '\n';
            reply->set_value({TaskSubmitStatus::UNAVAILABLE});
        }
    });
}

void TaskCoordinator::persist_batch_submission(std::vector<ScheduledTask> work, TaskBatchDependencies dependencies,
                                                std::optional<TaskBatchIdempotency> idempotency, BatchReply reply)
{
    std::vector<Task> tasks;
    tasks.reserve(work.size());
    for (auto &item : work)
    {
        initialize_pending(item.task);
        tasks.push_back(item.task);
    }
    database_executor_.post([this, work = std::move(work), tasks = std::move(tasks),
                             dependencies = std::move(dependencies), idempotency = std::move(idempotency), reply]
                            (TaskDatabase &database) mutable {
        try
        {
            auto result = database.create_batch(tasks, dependencies, idempotency);
            if (result.status != TaskSubmitStatus::ACCEPTED || result.replayed)
            {
                reply->set_value(std::move(result));
                return;
            }

            events_.push([this, work = std::move(work), dependencies = std::move(dependencies),
                          result = std::move(result), reply]() mutable {
                const auto &ids = result.task_ids;
                // 已提交的阻塞任务只留在协调线程。按提交顺序把根任务交给 Scheduler。
                for (std::size_t index = 0; index < work.size(); ++index)
                {
                    for (const auto prerequisite : dependencies[index])
                        prerequisites_.insert(ids[prerequisite]);
                    work[index].task.set_task_id(ids[index]);
                    if (dependencies[index].empty())
                        scheduler_.enqueue(std::move(work[index]));
                    else
                        blocked_tasks_.emplace(ids[index], std::move(work[index]));
                }
                reply->set_value(std::move(result));
            });
        }
        catch (const std::exception &error)
        {
            std::cerr << "Cannot submit task batch: " << error.what() << '\n';
            reply->set_value({TaskSubmitStatus::UNAVAILABLE});
        }
    });
}

std::optional<TaskSummary> TaskCoordinator::query(int task_id, bool include_execution)
{
    if (task_id <= 0)
        return std::nullopt;

    auto reply = std::make_shared<std::promise<std::optional<TaskSummary>>>();
    auto response = reply->get_future();
    events_.push([this, reply, task_id, include_execution] {
        database_executor_.post([this, reply, task_id, include_execution](TaskDatabase &database) {
            std::optional<TaskSummary> summary;
            try
            {
                summary = database.query(task_id, include_execution);
            }
            catch (...)
            {
                // 必须在 catch 内取当前异常；等到事件回调执行时它已经不在生效范围里。
                const auto error = std::current_exception();
                events_.push([reply, error] { reply->set_exception(error); });
                return;
            }
            events_.push([this, reply, summary = std::move(summary)]() mutable {
                if (summary && summary->status == TaskStatus::PENDING)
                {
                    const auto failure = start_failures_.find(summary->task_id);
                    if (failure != start_failures_.end())
                        summary->error_summary = failure->second;
                }
                else if (summary && summary->status == TaskStatus::RUNNING && !summary->settlement_error &&
                         summary->execution_id)
                {
                    // 数据库没有执行记录时，内存里的结算提示也只认当前执行代次。
                    const auto failure = settlement_failures_.find({summary->task_id, *summary->execution_id});
                    if (failure != settlement_failures_.end())
                    {
                        summary->settlement_error = failure->second;
                        if (summary->execution && *summary->execution_id > 0)
                            summary->execution->settlement = TaskExecutionSettlement::UNKNOWN;
                    }
                }
                reply->set_value(std::move(summary));
            });
        });
    });
    return response.get();
}

void TaskCoordinator::run()
{
    for (;;)
    {
        while (!database_retries_.empty() && (stopping_ || database_retries_.front().at <= Clock::now()))
        {
            auto retry = std::move(database_retries_.front().run);
            database_retries_.pop_front();
            retry();
        }
        if (stopping_)
        {
            scheduler_.abandon_ready_retries();
            if (!scheduler_.has_in_flight())
                return;
        }
        else
        {
            dispatch_ready();
        }

        auto event = database_retries_.empty() ? events_.pop() : events_.pop_until(database_retries_.front().at);
        if (event)
            (*event)();
    }
}

void TaskCoordinator::dispatch_ready()
{
    while (auto dispatch = scheduler_.take_next())
        mark_running(std::move(dispatch->work), dispatch->attempt);
}

void TaskCoordinator::mark_running(ScheduledTask work, std::size_t attempt)
{
    database_executor_.post([this, work = std::move(work), attempt](TaskDatabase &database) mutable {
        // 默认按永久错误处理，只有明确可恢复的故障才进入退避重试。
        auto outcome = TaskStart::REJECTED;
        const int task_id = work.task.get_task_id();
        const auto started_at = std::chrono::system_clock::now();
        std::string error_reason;
        try
        {
            outcome = database.mark_running(task_id, started_at, work.execution_id)
                ? TaskStart::STARTED : TaskStart::NOT_PENDING;
        }
        catch (const AgentHubError &error)
        {
            error_reason = error.what();
            outcome = is_retryable_sqlite_error(error) ? TaskStart::UNAVAILABLE : TaskStart::REJECTED;
        }
        catch (const std::exception &error)
        {
            error_reason = error.what();
        }
        if (outcome == TaskStart::UNAVAILABLE || outcome == TaskStart::REJECTED)
            std::cerr << "Cannot mark task running: " << error_reason << '\n';

        std::optional<std::string> unpersisted_failure;
        if (outcome == TaskStart::REJECTED)
        {
            bool recorded = false;
            try
            {
                recorded = database.mark_start_failed(task_id, "启动失败，CLI 尚未执行：" + error_reason);
            }
            catch (const std::exception &error)
            {
                std::cerr << "Cannot record task " << task_id << " start failure: " << error.what() << '\n';
            }
            if (!recorded)
                unpersisted_failure = "启动失败，CLI 尚未执行，失败状态未持久化：" + error_reason;
        }
        events_.push([this, work = std::move(work), outcome, started_at, attempt,
                      unpersisted_failure = std::move(unpersisted_failure)]() mutable {
            if (unpersisted_failure)
                start_failures_.insert_or_assign(work.task.get_task_id(), std::move(*unpersisted_failure));
            on_mark_running(std::move(work), outcome, started_at, attempt);
        });
    });
}

void TaskCoordinator::on_mark_running(ScheduledTask work, TaskStart outcome, std::chrono::system_clock::time_point started_at,
                                  std::size_t attempt)
{
    if (outcome == TaskStart::STARTED)
    {
        work.task.set_task_status(TaskStatus::RUNNING);
        work.task.set_updated_at(started_at);
        workers_.submit(std::move(work), [this](ScheduledTask completed) {
            events_.push([this, completed = std::move(completed)]() mutable { on_worker_done(std::move(completed)); });
        });
    }
    else if (outcome == TaskStart::UNAVAILABLE && !stopping_)
    {
        // CLI 尚未启动：释放 Worker 空位，原生会话继续占用以保持顺序。
        // 数据库故障按退避重试；退避到期后进入就绪队列等下一个空位，不再因为没空位而再次退避。
        scheduler_.release_worker(work.execution_id);
        retry_database([this, work = std::move(work), attempt]() mutable {
            enqueue_ready_retry(std::move(work), attempt + 1);
        }, attempt);
    }
    else
    {
        if (outcome == TaskStart::REJECTED)
        {
            // 永久错误不会自行消失。CLI 未启动，交还 Worker 和原生会话，避免后续同会话任务卡住。
            std::cerr << "Task " << work.task.get_task_id()
                      << " cannot be started permanently; releasing worker and native session\n";
        }
        // 本次抢占已结束且 CLI 未执行，后面不会再有此任务的结算回执。依赖边仍保留在库中。
        prerequisites_.erase(work.task.get_task_id());
        scheduler_.release_worker(work.execution_id);
        scheduler_.finish_execution(work);
    }
}

void TaskCoordinator::enqueue_ready_retry(ScheduledTask work, std::size_t attempt)
{
    if (stopping_)
    {
        // 关闭时不再等待数据库恢复，交还会话占用以便调度线程退出。
        scheduler_.finish_execution(work);
        return;
    }
    // 退避已到期：进入就绪队列等下一个空位。空位不足只是排队，不是数据库故障，不再退避。
    scheduler_.enqueue_ready_retry(std::move(work), attempt);
}

void TaskCoordinator::on_worker_done(ScheduledTask work)
{
    scheduler_.release_worker(work.execution_id);
    save_result(std::move(work), 1);
}

void TaskCoordinator::save_result(ScheduledTask work, std::size_t attempt)
{
    const bool release_dependencies = prerequisites_.count(work.task.get_task_id()) != 0;
    database_executor_.post([this, work = std::move(work), attempt, release_dependencies](TaskDatabase &database) mutable {
        const auto *session = work.session ? &*work.session : nullptr;
        auto settlement = database.settle_result(work.task, work.execution_id, session, release_dependencies);
        events_.push([this, work = std::move(work), settlement = std::move(settlement), attempt]() mutable {
            const auto outcome = settlement.outcome;
            if (outcome == TaskUpdateStatus::RETRYABLE && !stopping_)
            {
                // SQLite 写失败时保留同一份执行结果，只补写，不重跑 CLI。补写期间会话仍由此任务占用。
                retry_database([this, work = std::move(work), attempt]() mutable {
                    save_result(std::move(work), attempt + 1);
                }, attempt);
                return;
            }
            if (outcome == TaskUpdateStatus::PERMANENT || outcome == TaskUpdateStatus::RETRYABLE)
            {
                // CLI 已执行完成但结果写不进去：既不是 CLI 失败也不能重跑 CLI。
                if (settlement.recorded)
                {
                    std::cerr << "Task " << work.task.get_task_id()
                              << " execution finished but not settled; recorded in task_runs\n";
                }
                else
                {
                    // 连执行记录也写不进去，跨重启不可见，只能在当前进程内保留「结果未知」。
                    settlement_failures_[{work.task.get_task_id(), work.execution_id}] = "结果未知";
                    std::cerr << "Task " << work.task.get_task_id()
                              << " settlement failed and the run could not be recorded; result unknown\n";
                }
            }
            else if (outcome == TaskUpdateStatus::NOT_FOUND)
            {
                // 零行匹配不是可恢复故障：任务行不存在，或者这一行已经属于更新的执行代次。
                // 两种情况都不能补写，否则会覆盖新执行的结果。
                std::cerr << "Task " << work.task.get_task_id()
                          << " settlement matched no row (row gone or superseded by a newer execution); "
                          << "abandoning result write-back\n";
            }
            scheduler_.finish_execution(work);
            prerequisites_.erase(work.task.get_task_id());
            for (const int task_id : settlement.ready_task_ids)
            {
                // 只消费事务已提交的放行回执。取出即移除，后续回执不能再次入队。
                auto ready = blocked_tasks_.extract(task_id);
                if (!ready.empty())
                    scheduler_.enqueue(std::move(ready.mapped()));
            }
        });
    });
}

void TaskCoordinator::retry_database(Event operation, std::size_t attempt)
{
    // 指数退避，上限 16 秒，避免数据库持续故障时高频重试。
    constexpr std::size_t max_shift = 4;
    const auto shift = std::min(attempt > 0 ? attempt - 1 : std::size_t{0}, max_shift);
    const auto delay = std::chrono::seconds{1} * static_cast<std::int64_t>(std::size_t{1} << shift);
    const auto at = Clock::now() + delay;
    // 保持按触发时间有序，调度循环只比较队首。
    const auto position = std::find_if(database_retries_.begin(), database_retries_.end(),
                                       [at](const DatabaseRetry &retry) { return retry.at > at; });
    database_retries_.insert(position, {at, attempt, std::move(operation)});
}
