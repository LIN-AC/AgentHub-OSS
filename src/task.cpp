#include "task.hpp"

Task::Task() = default;

Task::Task(int task_id, std::optional<int> parent_task_id, TaskStatus task_status, std::optional<int> priority,
           std::optional<int> created_by, std::optional<int> assigned_to,
           const std::string &title, const std::string &instruction, const std::string &input_json,
           const std::optional<std::string> &result_summary, const std::optional<std::string> &error_summary,
           const std::chrono::system_clock::time_point &created_at,
           const std::optional<std::chrono::system_clock::time_point> &updated_at,
           const std::optional<std::chrono::system_clock::time_point> &finished_at)
    : task_id_(task_id), parent_task_id_(parent_task_id), task_status_(task_status), priority_(priority),
      created_by_(created_by), assigned_to_(assigned_to), title_(title), instruction_(instruction),
      input_json_(input_json), result_summary_(result_summary), error_summary_(error_summary),
      created_at_(created_at), updated_at_(updated_at), finished_at_(finished_at) {}

Task::~Task() {}

/**
 * @brief 测试输出用，正式项目删除或者用作测试输出
 *
 * @param os
 * @param task
 * @return std::ostream&
 */
std::ostream &operator<<(std::ostream &os, const Task &task)
{
    const auto display_integer = [](std::optional<int> value)
    {
        return value ? std::to_string(*value) : "NULL";
    };
    os << "Task ID: " << task.get_task_id() << "\n"
       << "Parent Task ID: " << display_integer(task.get_parent_task_id()) << "\n"
       << "Task Status: " << static_cast<int>(task.get_task_status()) << "\n"
       << "Priority: " << display_integer(task.get_priority()) << "\n"
       << "Created By: " << display_integer(task.get_created_by()) << "\n"
       << "Assigned To: " << display_integer(task.get_assigned_to()) << "\n"
       << "Title: " << task.get_title() << "\n"
       << "Instruction: " << task.get_instruction() << "\n"
       << "Input JSON: " << task.get_input_json() << "\n"
       << "Result Summary: " << task.get_result_summary().value_or("NULL") << "\n"
       << "Error Summary: " << task.get_error_summary().value_or("NULL") << "\n";
    return os;
}

const int Task::get_task_id() const { return task_id_; }

std::optional<int> Task::get_parent_task_id() const { return parent_task_id_; }

const TaskStatus Task::get_task_status() const { return task_status_; }

std::optional<int> Task::get_priority() const { return priority_; }

std::optional<int> Task::get_created_by() const { return created_by_; }

std::optional<int> Task::get_assigned_to() const { return assigned_to_; }

std::optional<std::int64_t> Task::get_agent_session_id() const { return agent_session_id_; }

const std::string &Task::get_title() const { return title_; }

const std::string &Task::get_instruction() const { return instruction_; }

const std::string &Task::get_input_json() const
{
    return input_json_;
}

const std::optional<std::string> &Task::get_result_summary() const
{
    return result_summary_;
}

const std::optional<std::string> &Task::get_error_summary() const
{
    return error_summary_;
}

const std::chrono::system_clock::time_point &Task::get_created_at() const
{
    return created_at_;
}

const std::optional<std::chrono::system_clock::time_point> &Task::get_updated_at() const
{
    return updated_at_;
}

const std::optional<std::chrono::system_clock::time_point> &Task::get_finished_at() const
{
    return finished_at_;
}

void Task::set_task_id(int task_id)
{
    task_id_ = task_id;
}

void Task::set_parent_task_id(std::optional<int> parent_task_id) { parent_task_id_ = parent_task_id; }

void Task::set_task_status(TaskStatus task_status) { task_status_ = task_status; }

void Task::set_priority(std::optional<int> priority) { priority_ = priority; }

void Task::set_created_by(std::optional<int> created_by) { created_by_ = created_by; }

void Task::set_assigned_to(std::optional<int> assigned_to) { assigned_to_ = assigned_to; }

void Task::set_agent_session_id(std::optional<std::int64_t> agent_session_id) { agent_session_id_ = agent_session_id; }

void Task::set_title(const std::string &title) { title_ = title; }

void Task::set_instruction(const std::string &instruction) { instruction_ = instruction; }

void Task::set_input_json(const std::string &input_json) { input_json_ = input_json; }

void Task::set_result_summary(const std::optional<std::string> &result_summary) { result_summary_ = result_summary; }

void Task::set_error_summary(const std::optional<std::string> &error_summary) { error_summary_ = error_summary; }

void Task::set_created_at(const std::chrono::system_clock::time_point &created_at) { created_at_ = created_at; }

void Task::set_updated_at(const std::optional<std::chrono::system_clock::time_point> &updated_at) { updated_at_ = updated_at; }

void Task::set_finished_at(const std::optional<std::chrono::system_clock::time_point> &finished_at) { finished_at_ = finished_at; }
