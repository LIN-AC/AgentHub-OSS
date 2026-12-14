#ifndef AGENT_HUB_ERROR_HPP
#define AGENT_HUB_ERROR_HPP

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>

/**
 * @brief AGENTHUB 统一的运行错误类型，负责生成错误消息和格式化外部错误码。
 */
class AgentHubError : public std::runtime_error
{
public:
    explicit AgentHubError(const std::string &message);
    AgentHubError(const std::string &operation, const AgentHubError &cause);
    AgentHubError(const std::string &operation, std::int64_t code, const std::string &detail = {});

    std::optional<std::int64_t> code() const noexcept;

private:
    std::optional<std::int64_t> code_;
};

#endif
