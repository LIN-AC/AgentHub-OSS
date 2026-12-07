#include "qoder_cli.hpp"

#include "agent_session.hpp"
#include "cli_adapter.hpp"
#include "cli_process.hpp"
#include "find_execute.hpp"

std::string invoke_qoder(const std::string &prompt, const std::string &model, const AgentSession *session)
{
    // --print 进入非交互模式，模型参数只对本次调用生效。
    std::vector<std::string> arguments{"--print", "--input-format", "text", "--output-format", "text"};
    if (!model.empty())
    {
        arguments.push_back("--model");
        arguments.push_back(model);
    }
    std::filesystem::path directory;
    if (session != nullptr)
    {
        directory = cli_session_workspace(*session);
        arguments.push_back("--resume");
        arguments.push_back(session->get_external_id());
    }
    return run_cli_process(find_executable("qoderclicn"), arguments, prompt, nullptr, directory);
}
