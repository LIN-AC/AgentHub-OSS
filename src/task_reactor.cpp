#include "task_reactor.hpp"

#include "agent_hub_tool.hpp"

#include <algorithm>
#include <iostream>
#include <utility>

#include "cli_adapter.hpp"
#include "task_database.hpp"

namespace
{
bool has_submission_text(const std::string &text)
{
    return text.find_first_not_of(" \t\r\n") != std::string::npos && text.find('\0') == std::string::npos;
}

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
    return work.agent.get_platform() + '\0' + id;
}
}

TaskReactor::TaskReactor(const std::filesystem::path &database, std::size_t worker_count)
    : workers_(worker_count), worker_count_(worker_count)
{
    std::promise<std::unordered_map<int, Agent>> startup;
    auto started = startup.get_future();
    database_thread_ = std::thread([this, database, startup = std::move(startup)]() mutable {
        std::optional<TaskDatabase> storage;
        try
        {
            // SQLite、仓储和语句都在本线程构造、调用和析构。
            storage.emplace(database);
            startup.set_value(storage->agents());
        }
        catch (...)
        {
            startup.set_exception(std::current_exception());
            return;
        }
        while (auto command = database_commands_.pop())
            (*command)(*storage);
    });

    try
    {
        agents_ = started.get();
        reactor_thread_ = std::thread([this] { run(); });
    }
    catch (...)
    {
        database_commands_.close();
        database_thread_.join();
        throw;
    }
}

TaskReactor::~TaskReactor()
{
    events_.push([this] { stopping_ = true; });
    reactor_thread_.join();
    database_commands_.close();
    database_thread_.join();
}

TaskSubmitResult TaskReactor::submit(Task task)
{
    auto reply = std::make_shared<std::promise<TaskSubmitResult>>();
    auto response = reply->get_future();
    events_.push([this, reply, task = std::move(task)]() mutable {
        const auto assigned_to = task.get_assigned_to();
        if (!assigned_to || *assigned_to <= 0)
        {
            reply->set_value({TaskSubmitStatus::INVALID_TASK});
            return;
        }

        const auto agent = agents_.find(*assigned_to);
        if (agent == agents_.end() || !agent->second.get_enabled() || agent->second.get_invoke_type() != "cli")
        {
            reply->set_value({TaskSubmitStatus::AGENT_UNAVAILABLE});
            return;
        }

        const auto adapter = find_cli_adapter(agent->second.get_platform());
        if (adapter == nullptr)
        {
            reply->set_value({TaskSubmitStatus::AGENT_UNAVAILABLE});
            return;
        }

        const auto parent_id = task.get_parent_task_id();
        const auto session_id = task.get_agent_session_id();
        if (!has_submission_text(task.get_title()) || !has_submission_text(task.get_instruction()) ||
            (parent_id && *parent_id < 0) || (session_id && *session_id <= 0))
        {
            reply->set_value({TaskSubmitStatus::INVALID_TASK});
            return;
        }
        resolve_submission({std::move(task), agent->second, std::nullopt, adapter}, reply);
    });
    return response.get();
}

void TaskReactor::resolve_submission(ScheduledTask work, SubmissionReply reply)
{
    const auto session_id = work.task.get_agent_session_id();
    if (!session_id)
    {
        persist_submission(std::move(work), reply);
        return;
    }

    database_commands_.push([this, work = std::move(work), reply, session_id](TaskDatabase &database) mutable {
        try
        {
            // 数据库线程只取事实，由调度线程判断引用是否满足任务要求。
            auto session = database.find_session(*session_id);
            events_.push([this, work = std::move(work), reply, session = std::move(session)]() mutable {
                if (!session || session->get_agent_id() != work.agent.get_agent_id())
                {
                    const auto parent_id = work.task.get_parent_task_id();
                    if (!parent_id)
                    {
                        reply->set_value({TaskSubmitStatus::SESSION_MISMATCH});
                        return;
                    }

                    // 请求已因会话无效而拒绝。双重错误仍优先报告缺少父任务。
                    database_commands_.push([reply, parent_id](TaskDatabase &database) {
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

void TaskReactor::persist_submission(ScheduledTask work, SubmissionReply reply)
{
    Task &task = work.task;
    task.set_task_status(TaskStatus::PENDING);
    task.set_created_at(std::chrono::system_clock::now());
    task.set_updated_at(std::nullopt);
    task.set_finished_at(std::nullopt);
    task.set_result_summary(std::nullopt);
    task.set_error_summary(std::nullopt);
    if (task.get_input_json().empty())
        task.set_input_json("{}");

    database_commands_.push([this, work = std::move(work), reply](TaskDatabase &database) mutable {
        try
        {
            const auto outcome = database.create_task(work.task);
            if (outcome != TaskCreateStatus::CREATED)
            {
                reply->set_value({outcome == TaskCreateStatus::PARENT_NOT_FOUND
                                      ? TaskSubmitStatus::PARENT_NOT_FOUND : TaskSubmitStatus::UNAVAILABLE});
                return;
            }

            events_.push([this, work = std::move(work), reply]() mutable {
                const int task_id = work.task.get_task_id();
                pending_.push_back(std::move(work));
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

std::optional<TaskSummary> TaskReactor::query(int task_id)
{
    if (task_id <= 0)
        return std::nullopt;

    auto reply = std::make_shared<std::promise<std::optional<TaskSummary>>>();
    auto response = reply->get_future();
    events_.push([this, reply, task_id] {
        database_commands_.push([reply, task_id](TaskDatabase &database) {
            try
            {
                reply->set_value(database.query(task_id));
            }
            catch (...)
            {
                reply->set_exception(std::current_exception());
            }
        });
    });
    return response.get();
}

void TaskReactor::run()
{
    for (;;)
    {
        while (!database_retries_.empty() && (stopping_ || database_retries_.front().at <= Clock::now()))
        {
            auto retry = std::move(database_retries_.front().run);
            database_retries_.pop_front();
            retry();
        }
        dispatch_ready();
        if (stopping_ && in_flight_ == 0)
            return;

        auto event = database_retries_.empty() ? events_.pop() : events_.pop_until(database_retries_.front().at);
        if (event)
            (*event)();
    }
}

void TaskReactor::dispatch_ready()
{
    // 有空位时持续派发就绪任务。被占用的会话可以让位给其他会话。
    while (!stopping_ && occupied_workers_ < worker_count_)
    {
        const auto next = std::find_if(pending_.begin(), pending_.end(), [this](const ScheduledTask &work) {
            return active_sessions_.count(session_key(work)) == 0;
        });
        if (next == pending_.end())
            return;

        auto work = std::move(*next);
        pending_.erase(next);
        const auto key = session_key(work);
        if (!key.empty())
            active_sessions_.insert(key);
        ++occupied_workers_;
        ++in_flight_;
        mark_running(std::move(work));
    }
}

void TaskReactor::mark_running(ScheduledTask work)
{
    database_commands_.push([this, work = std::move(work)](TaskDatabase &database) mutable {
        auto outcome = TaskStart::UNAVAILABLE;
        const auto started_at = std::chrono::system_clock::now();
        try
        {
            outcome = database.mark_running(work.task.get_task_id(), started_at) ? TaskStart::STARTED : TaskStart::NOT_PENDING;
        }
        catch (const std::exception &error)
        {
            std::cerr << "Cannot mark task running: " << error.what() << '\n';
        }
        events_.push([this, work = std::move(work), outcome, started_at]() mutable {
            on_mark_running(std::move(work), outcome, started_at);
        });
    });
}

void TaskReactor::on_mark_running(ScheduledTask work, TaskStart outcome, std::chrono::system_clock::time_point started_at)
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
        retry_database([this, work = std::move(work)]() mutable { mark_running(std::move(work)); });
    }
    else
    {
        --occupied_workers_;
        release(work);
    }
}

void TaskReactor::on_worker_done(ScheduledTask work)
{
    --occupied_workers_;
    auto &agent = agents_.at(work.agent.get_agent_id());
    if (work.task.get_task_status() == TaskStatus::FINISHED)
        agent.reset_failures();
    else
        agent.record_failure();
    save_result(std::move(work));
}

void TaskReactor::save_result(ScheduledTask work)
{
    const auto session_finished_at = work.task.get_task_status() == TaskStatus::FINISHED && work.session
        ? work.task.get_finished_at() : std::nullopt;
    database_commands_.push([this, work = std::move(work), session_finished_at](TaskDatabase &database) mutable {
        bool persisted = false;
        try
        {
            persisted = database.save_result(work.task);
        }
        catch (const std::exception &error)
        {
            std::cerr << "Cannot save task result: " << error.what() << '\n';
        }
        if (persisted && session_finished_at)
        {
            try
            {
                database.touch_session(*work.session, *session_finished_at);
            }
            catch (const std::exception &error)
            {
                std::cerr << "Cannot update session time for task " << work.task.get_task_id() << ": " << error.what() << '\n';
            }
        }
        events_.push([this, work = std::move(work), persisted]() mutable {
            if (persisted || stopping_)
                release(work);
            else
            {
                // SQLite 写失败时保留同一份执行结果，补写期间会话仍由此任务占用。
                retry_database([this, work = std::move(work)]() mutable { save_result(std::move(work)); });
            }
        });
    });
}

void TaskReactor::release(const ScheduledTask &work)
{
    active_sessions_.erase(session_key(work));
    --in_flight_;
}

void TaskReactor::retry_database(Event operation)
{
    database_retries_.push_back({Clock::now() + std::chrono::seconds{1}, std::move(operation)});
}
