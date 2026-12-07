#ifndef WORKBUDDY_CLI_HPP
#define WORKBUDDY_CLI_HPP

#include <string>

class AgentSession;

/**
 * @brief 同步调用 WorkBuddy Code CLI，从标准输入传入任务并返回文本答复。
 *        model 为指定的模型标识，留空时使用 CLI 默认模型。
 *        session 非空时，在该会话的工作目录内恢复指定的原生会话。
 *        支持 PATH 上的原生程序和 npm 安装。无答复、进程错误或非零退出时抛出 AgentHubError。
 */
std::string invoke_workbuddy(const std::string &prompt, const std::string &model = {},
                             const AgentSession *session = nullptr);

#endif
