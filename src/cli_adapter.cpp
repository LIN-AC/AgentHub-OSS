#include "cli_adapter.hpp"

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "agent_session.hpp"
#include "codex_cli.hpp"
#include "qoder_cli.hpp"
#ifdef _WIN32
#include "task_cli_runtime.hpp"
#endif
#include "workbuddy_cli.hpp"

CliAdapter find_cli_adapter(std::string_view platform)
{
    struct PlatformAdapter
    {
        std::string_view platform;
        CliAdapter invoke;
    };
    constexpr PlatformAdapter adapters[]{
        {"codex", invoke_codex},
        {"qoder", invoke_qoder},
        {"workbuddy", invoke_workbuddy},
    };
    for (const auto &adapter : adapters)
    {
        if (adapter.platform == platform)
            return adapter.invoke;
    }
    return nullptr;
}

CliInvocation resolve_cli_invocation(std::string_view platform, std::string_view invoke_type)
{
#ifdef _WIN32
    if (platform == "opencode" && (invoke_type == "cli" || invoke_type == "cli_runtime"))
        return {nullptr, run_opencode_task_runtime};
    if (platform == "codex" && invoke_type == "cli_runtime")
        return {nullptr, run_codex_task_runtime};
#endif
    if (invoke_type == "cli")
        return {find_cli_adapter(platform), nullptr};
    return {};
}

std::filesystem::path cli_session_workspace(const AgentSession &session)
{
    const auto &id = session.get_external_id();
    const auto trimmed_id = agent_hub_tool::trim(id);
    if (trimmed_id.empty() || trimmed_id.front() == '-' || id.find('\0') != std::string::npos)
        throw AgentHubError("CLI session requires a valid native session ID");

    const auto &workspace = session.get_workspace();
    if (!workspace || workspace->empty() || workspace->find('\0') != std::string::npos)
        throw AgentHubError("CLI session requires an absolute workspace directory");

    std::filesystem::path directory;
    try
    {
        directory = std::filesystem::u8path(*workspace);
    }
    catch (const std::filesystem::filesystem_error &)
    {
        throw AgentHubError("Cannot decode CLI session workspace as UTF-8");
    }

    std::error_code error;
    if (!directory.is_absolute() || !std::filesystem::is_directory(directory, error))
        throw AgentHubError("CLI session workspace must be an existing absolute directory");
    return directory;
}
