#include "agent_hub_error.hpp"

AgentHubError::AgentHubError(const std::string &message)
    : std::runtime_error(message)
{
}

AgentHubError::AgentHubError(const std::string &operation, const AgentHubError &cause)
    : std::runtime_error(operation + ": " + cause.what()), code_(cause.code())
{
}

AgentHubError::AgentHubError(const std::string &operation, std::int64_t code, const std::string &detail)
    : std::runtime_error(operation + " (code " + std::to_string(code) + ")" + (detail.empty() ? "" : ": " + detail)),
      code_(code)
{
}

std::optional<std::int64_t> AgentHubError::code() const noexcept
{
    return code_;
}
