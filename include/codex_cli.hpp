#ifndef CODEX_CLI_HPP
#define CODEX_CLI_HPP

#include <string>

class AgentSession;

/**
 * @brief 同步调用本机 codex exec，将分发层准备的任务文本送入标准输入。
 *        model 为指定的模型标识，留空时由 CLI 选择。
 *        提供 session 时，在其工作目录中继续指定的 Codex 原生会话。
 *        退出码为 0 时返回标准输出中的最终答复，答复可以为空。
 *        绑定的会话无效、进程出错或非零退出时抛出 AgentHubError。
 */
std::string invoke_codex(const std::string &prompt, const std::string &model = {},
                         const AgentSession *session = nullptr);

#endif
