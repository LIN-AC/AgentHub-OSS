#ifndef TASK_HPP
#define TASK_HPP
#include <string>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <optional>

/***
 * 任务类
 * 任务类包含任务的基本信息，包括任务ID、标题、指令和状态等。只负责设计任务对象的属性和状态，不负责数据库操作，数据库操作由TaskRepository类负责。
 * 可空字段使用 std::optional 保留数据库中的 NULL。
 * agent_session_id 对应 agent_sessions 表的内部会话主键。
 */

enum class TaskStatus : int
{
    PENDING = 0,  // 待执行
    RUNNING = 1,  // 正在执行
    FINISHED = 2, // 已完成
    FAILED = 3    // 执行失败
};

/** @brief 新任务的持久化结果。 */
enum class TaskCreateStatus
{
    CREATED,
    PARENT_NOT_FOUND,
    FAILED
};

/** @brief 按 task_id 写回任务终态的结果，区分零行匹配、可重试故障与永久错误。 */
enum class TaskUpdateStatus
{
    UPDATED,   // 写入成功
    NOT_FOUND, // 零行匹配，任务行不存在，重试无意义
    RETRYABLE, // 锁争用等暂时性故障，可退避重试
    PERMANENT  // 约束、只读、损坏等永久错误，重试不会改变结果
};

enum class TaskSubmitStatus
{
    ACCEPTED,
    INVALID_TASK,
    AGENT_UNAVAILABLE,
    PARENT_NOT_FOUND,
    SESSION_MISMATCH,
    SESSION_UNSUPPORTED,
    IDEMPOTENCY_CONFLICT,
    UNAVAILABLE
};

enum class TaskExecutionSettlement
{
    SETTLED,
    UNSETTLED,
    UNKNOWN,
    NO_EVIDENCE
};

/** @brief 当前代次的执行证据。适配器结果可用时才设置 adapter_succeeded。 */
struct TaskExecutionSummary
{
    TaskExecutionSettlement settlement = TaskExecutionSettlement::NO_EVIDENCE;
    std::optional<bool> adapter_succeeded;
};

/** @brief 查询任务时返回的持久化状态和摘要。 */
struct TaskSummary
{
    int task_id;
    TaskStatus status;
    std::optional<std::string> result_summary;
    std::optional<std::string> error_summary;
    /** @brief 结算提示，来自数据库的执行记录或进程内记录的结算失败。 */
    std::optional<std::string> settlement_error;
    /** @brief 主表当前记录的执行代次。004 迁移前的旧任务为空。 */
    std::optional<std::int64_t> execution_id;
    /** @brief 调用方显式请求时，提供同一次查询的执行证据。 */
    std::optional<TaskExecutionSummary> execution;
};

class Task
{
public:
    Task();
    Task(int task_id, std::optional<int> parent_task_id, TaskStatus task_status, std::optional<int> priority,
         std::optional<int> created_by, std::optional<int> assigned_to,
         const std::string &title, const std::string &instruction, const std::string &input_json,
         const std::optional<std::string> &result_summary, const std::optional<std::string> &error_summary,
         const std::chrono::system_clock::time_point &created_at,
         const std::optional<std::chrono::system_clock::time_point> &updated_at,
         const std::optional<std::chrono::system_clock::time_point> &finished_at);
    Task(const Task &other) = default;            // Copy constructor
    Task &operator=(const Task &other) = default; // Copy assignment operator
    ~Task() = default;                            // Destructor

    const int get_task_id() const;
    std::optional<int> get_parent_task_id() const;
    const TaskStatus get_task_status() const;
    std::optional<int> get_priority() const;
    std::optional<int> get_created_by() const;
    std::optional<int> get_assigned_to() const;
    std::optional<std::int64_t> get_agent_session_id() const;

    const std::string &get_title() const;
    const std::string &get_instruction() const;
    const std::string &get_input_json() const;
    const std::optional<std::string> &get_result_summary() const;
    const std::optional<std::string> &get_error_summary() const;

    const std::chrono::system_clock::time_point &get_created_at() const;
    const std::optional<std::chrono::system_clock::time_point> &get_updated_at() const;
    const std::optional<std::chrono::system_clock::time_point> &get_finished_at() const;

    void set_task_id(int task_id);
    void set_parent_task_id(std::optional<int> parent_task_id);
    void set_task_status(TaskStatus task_status);
    void set_priority(std::optional<int> priority);
    void set_created_by(std::optional<int> created_by);
    void set_assigned_to(std::optional<int> assigned_to);
    void set_agent_session_id(std::optional<std::int64_t> agent_session_id);

    void set_title(const std::string &title);
    void set_instruction(const std::string &instruction);
    void set_input_json(const std::string &input_json);
    void set_result_summary(const std::optional<std::string> &result_summary);
    void set_error_summary(const std::optional<std::string> &error_summary);

    void set_created_at(const std::chrono::system_clock::time_point &created_at);
    void set_updated_at(const std::optional<std::chrono::system_clock::time_point> &updated_at);
    void set_finished_at(const std::optional<std::chrono::system_clock::time_point> &finished_at);

private:
    int task_id_ = 0;
    std::optional<int> parent_task_id_;
    TaskStatus task_status_ = TaskStatus::PENDING;
    std::optional<int> priority_;
    std::optional<int> created_by_;
    std::optional<int> assigned_to_;
    std::optional<std::int64_t> agent_session_id_;

    std::string title_;
    std::string instruction_;
    std::string input_json_;
    std::optional<std::string> result_summary_;
    std::optional<std::string> error_summary_;

    std::chrono::system_clock::time_point created_at_;
    std::optional<std::chrono::system_clock::time_point> updated_at_;
    std::optional<std::chrono::system_clock::time_point> finished_at_;
};
std::ostream &operator<<(std::ostream &os, const Task &task);
#endif
