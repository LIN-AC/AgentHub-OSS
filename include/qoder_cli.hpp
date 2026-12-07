#ifndef QODER_CLI_HPP
#define QODER_CLI_HPP

#include <string>

class AgentSession;

/**
 * @brief 同步调用 Qoder CLI CN，以非交互方式执行任务并返回标准输出。
 *        model 为空时沿用 CLI 默认模型。进程错误或非零退出时抛出 AgentHubError。
 *        session 有值时在绑定的工作目录中续接指定会话。
 */
std::string invoke_qoder(const std::string &prompt, const std::string &model, const AgentSession *session = nullptr);

#endif
