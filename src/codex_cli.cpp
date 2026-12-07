#include "codex_cli.hpp"

#include "agent_hub_tool.hpp"
#include "agent_session.hpp"
#include "cli_adapter.hpp"
#include "cli_process.hpp"
#include "find_execute.hpp"

std::string invoke_codex(const std::string &prompt, const std::string &model, const AgentSession *session)
{
    std::vector<std::string> arguments{"exec", "--color", "never"};
    std::filesystem::path workspace;
    if (session != nullptr)
    {
        workspace = cli_session_workspace(*session);
        // 工作目录选项属于 exec，必须放在 resume 子命令之前。
        arguments.insert(arguments.end(), {"-C", agent_hub_tool::path_to_utf8(workspace), "resume"});
    }
    if (!model.empty())
    {
        arguments.push_back("--model");
        arguments.push_back(model);
    }
    if (session != nullptr)
        arguments.push_back(session->get_external_id());

    // 末尾的 '-' 指定从标准输入读取任务。最终答复由 Codex 写入标准输出。
    arguments.push_back("-");
    return run_cli_process(find_executable("codex"), arguments, prompt, nullptr, workspace);
}
