#include "task_execution.hpp"

#include "agent_hub_error.hpp"

namespace
{
std::string task_prompt(const Task &task)
{
    std::string prompt = "Task title\n" + task.get_title() + "\n\nInstructions\n" + task.get_instruction();
    if (!task.get_input_json().empty())
        prompt += "\n\nInput JSON\n" + task.get_input_json();
    return prompt;
}

void finish_task(Task &task, const std::string &result)
{
    task.set_result_summary(result);
    const auto finished_at = std::chrono::system_clock::now();
    task.set_error_summary(std::string{});
    task.set_task_status(TaskStatus::FINISHED);
    task.set_updated_at(finished_at);
    task.set_finished_at(finished_at);
}
}

void execute_task_cli(Task &task, CliAdapter invoke, const std::string &model, const AgentSession *session)
{
    finish_task(task, invoke(task_prompt(task), model, session));
}

void execute_scheduled_task(ScheduledTask &work,
                            const std::function<std::string(const std::string &)> &runtime)
{
    Task &task = work.task;
    try
    {
        if (runtime)
        {
            finish_task(task, runtime(task_prompt(task)));
            return;
        }
        const auto adapter = work.invocation.cli;
        if (adapter == nullptr)
            throw AgentHubError("Assigned Agent does not use a supported CLI");

        const AgentSession *session = work.session ? &*work.session : nullptr;
        execute_task_cli(task, adapter, work.model, session);
        return;
    }
    catch (const std::exception &error)
    {
        task.set_error_summary(error.what());
        task.set_task_status(TaskStatus::FAILED);
    }
    catch (...)
    {
        task.set_error_summary("Unexpected CLI execution error");
        task.set_task_status(TaskStatus::FAILED);
    }

    task.set_updated_at(std::chrono::system_clock::now());
    task.set_result_summary(std::nullopt);
    task.set_finished_at(std::nullopt);
}
