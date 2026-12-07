#include "task_execution.hpp"

#include "agent_hub_error.hpp"

std::string invoke_task_cli(const Task &task, CliAdapter invoke, const std::string &model,
                            const AgentSession *session)
{
    // 各平台接收同一份任务内容，平台适配器只决定 CLI 参数。
    std::string prompt = "Task title\n" + task.get_title() + "\n\nInstructions\n" + task.get_instruction();
    if (!task.get_input_json().empty())
        prompt += "\n\nInput JSON\n" + task.get_input_json();
    return invoke(prompt, model, session);
}

void execute_scheduled_task(ScheduledTask &work)
{
    Task &task = work.task;
    try
    {
        if (work.adapter == nullptr)
            throw AgentHubError("Assigned Agent does not use a supported CLI");

        const AgentSession *session = work.session ? &*work.session : nullptr;
        task.set_result_summary(invoke_task_cli(task, work.adapter, work.agent.get_endpoint(), session));
        task.set_error_summary(std::string{});
        task.set_task_status(TaskStatus::FINISHED);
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

    const auto now = std::chrono::system_clock::now();
    task.set_updated_at(now);
    if (task.get_task_status() == TaskStatus::FINISHED)
        task.set_finished_at(now);
    else
    {
        task.set_result_summary(std::nullopt);
        task.set_finished_at(std::nullopt);
    }
}
