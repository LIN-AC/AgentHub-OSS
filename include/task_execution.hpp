#ifndef TASK_EXECUTION_HPP
#define TASK_EXECUTION_HPP

#include <functional>
#include <string>

#include "cli_adapter.hpp"
#include "scheduled_task.hpp"

/** @brief 调用一次已选定的 CLI，成功时更新任务对象；异常及持久化由调用方处理。 */
void execute_task_cli(Task &task, CliAdapter invoke, const std::string &model, const AgentSession *session);

/** @brief 执行单个任务并设置本次结果和状态。调用方负责持久化。 */
void execute_scheduled_task(ScheduledTask &work,
                            const std::function<std::string(const std::string &)> &runtime = {});

#endif
