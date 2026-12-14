#include "task_cli_runtime.hpp"

#include <chrono>
#include <filesystem>
#include <utility>

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "codex_app_server_runtime.hpp"
#include "opencode_session_runtime.hpp"

namespace
{
constexpr auto turn_timeout = std::chrono::minutes(30);

class PublishedRuntime
{
public:
    PublishedRuntime(CliRuntime &runtime, const std::function<void(CliRuntime *)> &publish)
        : publish_(publish)
    {
        publish_(&runtime);
    }

    ~PublishedRuntime()
    {
        publish_(nullptr);
    }

private:
    const std::function<void(CliRuntime *)> &publish_;
};
}

std::string run_codex_task_runtime(const std::string &prompt, const std::string &model,
                                   const std::function<void(CliRuntime *)> &publish)
{
    CodexAppServerRuntime::Options options;
    options.workspace = std::filesystem::current_path();
    options.model = model;
    CodexAppServerRuntime runtime(std::move(options));
    runtime.start_turn(prompt);
    {
        const PublishedRuntime active(runtime, publish);
        if (!runtime.wait_for_turn_completion(turn_timeout))
            throw AgentHubError("Codex runtime did not confirm turn completion before disconnect or timeout");
    }
    if (!runtime.turn_succeeded())
        throw AgentHubError("Codex runtime turn did not complete successfully");
    const auto result = runtime.agent_text();
    if (agent_hub_tool::is_blank(result))
        throw AgentHubError("Codex runtime returned no response");
    return result;
}

std::string run_opencode_task_runtime(const std::string &prompt, const std::string &model,
                                      const std::function<void(CliRuntime *)> &publish)
{
    OpenCodeSessionRuntime::Options options;
    options.workspace = std::filesystem::current_path();
    options.port = 0; // 由系统分配端口，多个 Worker 可以启动不同的本机服务。
    if (!model.empty())
    {
        const auto separator = model.find('/');
        if (separator == std::string::npos || separator == 0 || separator + 1 == model.size())
            throw AgentHubError("OpenCode endpoint must be provider/model");
        options.provider = model.substr(0, separator);
        options.model = model.substr(separator + 1);
    }

    OpenCodeSessionRuntime runtime(std::move(options));
    runtime.start_turn(prompt);
    const auto deadline = std::chrono::steady_clock::now() + turn_timeout;
    {
        const PublishedRuntime active(runtime, publish);
        runtime.wait_for_idle(turn_timeout);
    }
    // 撤下入口会等在途追加返回。再等一次，收回首次空闲回执与撤下入口之间已受理的下一轮。
    const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (remaining <= std::chrono::milliseconds::zero())
        throw AgentHubError("OpenCode runtime did not become idle within 30 minutes");
    runtime.wait_for_idle(remaining);
    return runtime.result_summary();
}
