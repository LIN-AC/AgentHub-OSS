#include "workbuddy_cli.hpp"

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "agent_session.hpp"
#include "cli_adapter.hpp"
#include "cli_process.hpp"
#include "find_execute.hpp"

#include <vector>

std::string invoke_workbuddy(const std::string &prompt, const std::string &model, const AgentSession *session)
{
    // 无头任务沿用已有授权，遇到需要确认的工具操作时直接拒绝。
    std::vector<std::string> arguments{"--print", "--input-format", "text", "--output-format", "text",
                                       "--permission-mode", "dontAsk"};
    if (!model.empty())
    {
        arguments.push_back("--model");
        arguments.push_back(model);
    }

    std::filesystem::path working_directory;
    if (session != nullptr)
    {
        working_directory = cli_session_workspace(*session);
        arguments.push_back("--resume");
        arguments.push_back(session->get_external_id());
    }

    std::filesystem::path executable;
    try
    {
        executable = find_executable("codebuddy");
    }
    catch (const AgentHubError &)
    {
#ifdef _WIN32
        // npm 的 .cmd 只用来定位安装目录。直接将官方包入口交给 Node，保持 stdin 和退出码。
        const auto npm_directory = find_executable("codebuddy.cmd").parent_path();
        const auto entry = npm_directory / "node_modules" / "@tencent-ai" / "codebuddy-code" / "bin" / "codebuddy";
        std::error_code error;
        if (!std::filesystem::is_regular_file(entry, error))
            throw AgentHubError("Cannot locate WorkBuddy Code CLI npm entry");

        executable = npm_directory / "node.exe";
        if (!std::filesystem::is_regular_file(executable, error))
            executable = find_executable("node");
        arguments.insert(arguments.begin(), agent_hub_tool::path_to_utf8(entry));
#else
        throw;
#endif
    }

    // WorkBuddy 可能在请求错误后仍以 0 退出。文本模式的成功结果应包含答复。
    std::string diagnostics;
    const std::string response = run_cli_process(executable, arguments, prompt, &diagnostics, working_directory);
    if (agent_hub_tool::is_blank(response))
        throw AgentHubError("WorkBuddy CLI returned no response", 0, diagnostics);
    return response;
}
