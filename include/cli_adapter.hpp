#ifndef CLI_ADAPTER_HPP
#define CLI_ADAPTER_HPP

#include <filesystem>
#include <string>
#include <string_view>

class AgentSession;

// 适配器接收任务、模型及可选的绑定会话，负责本平台的 CLI 参数和答复验证。
using CliAdapter = std::string (*)(const std::string &prompt, const std::string &model, const AgentSession *session);

/** @brief 查找已接入的平台适配器，未知平台返回 nullptr。 */
CliAdapter find_cli_adapter(std::string_view platform);

/** @brief 验证绑定会话的原生 ID 和绝对工作目录，校验失败时抛出 AgentHubError。 */
std::filesystem::path cli_session_workspace(const AgentSession &session);

#endif
