#include "qoder_acp_runtime.hpp"

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "cli_runtime_jsonrpc.hpp"
#include "cli_runtime_process.hpp"
#include "find_execute.hpp"

namespace
{
constexpr std::size_t max_agent_text_length = 65536;
constexpr std::size_t max_evidence_length = 512;

std::string shorten(const std::string &text)
{
    if (text.size() <= max_evidence_length)
        return text;
    return text.substr(0, max_evidence_length);
}

std::string describe(const CliRuntimeJsonRpc::Reply &reply)
{
    switch (reply.kind)
    {
    case CliRuntimeJsonRpc::ReplyKind::Result:
        return "result " + shorten(reply.payload.dump());
    case CliRuntimeJsonRpc::ReplyKind::Error:
        return "error " + shorten(reply.payload.dump());
    case CliRuntimeJsonRpc::ReplyKind::Timeout:
        return "timeout";
    case CliRuntimeJsonRpc::ReplyKind::Disconnected:
        return "disconnected";
    case CliRuntimeJsonRpc::ReplyKind::Malformed:
        return "malformed reply " + shorten(reply.payload.dump());
    }
    return "unknown";
}

std::optional<nlohmann::json> answer_server_request(const std::string &method, const nlohmann::json &)
{
    // 权限请求一律不批准：按 ACP 的取消结果回应，其余服务端请求由传输层回 -32601。
    if (method == "session/request_permission")
        return nlohmann::json{{"outcome", {{"outcome", "cancelled"}}}};
    return std::nullopt;
}
}

struct QoderAcpRuntime::State
{
    explicit State(Options options_in) : options(std::move(options_in))
    {
    }

    State(const State &) = delete;
    State &operator=(const State &) = delete;

    // 分发线程会读写本对象的字段：必须先停线程，再让字段析构。
    ~State()
    {
        rpc.reset();
        process.reset();
    }

    void on_notification(const nlohmann::json &message)
    {
        const auto method = message.contains("method") && message["method"].is_string()
                                ? message["method"].get<std::string>()
                                : std::string{};
        if (method != "session/update")
            return;

        const auto params = message.contains("params") ? message["params"] : nlohmann::json::object();
        const auto update = params.contains("update") ? params["update"] : nlohmann::json::object();
        const auto kind = update.contains("sessionUpdate") && update["sessionUpdate"].is_string()
                              ? update["sessionUpdate"].get<std::string>()
                              : std::string{};

        const std::lock_guard<std::mutex> lock(mutex);
        if (kind == "agent_message_chunk")
        {
            const auto content = update.contains("content") ? update["content"] : nlohmann::json::object();
            if (content.contains("text") && content["text"].is_string())
            {
                agent_text.append(content["text"].get<std::string>());
                agent_hub_tool::keep_tail(agent_text, max_agent_text_length);
            }
            agent_output_seen = true;
        }
        ready.notify_all();
    }

    Options options;
    mutable std::mutex mutex;
    mutable std::condition_variable ready;
    std::string agent_version;
    std::string session_id;
    std::string agent_text;
    std::string last_append_evidence;
    std::int64_t pending_turn_request = -1;
    bool agent_output_seen = false;
    bool declared_prompt_queueing = false;

    // 连接与进程放在最后：析构时先收尾线程，再释放上面的字段。
    std::unique_ptr<CliRuntimeProcess> process;
    std::unique_ptr<CliRuntimeJsonRpc> rpc;
};

QoderAcpRuntime::QoderAcpRuntime(Options options)
    : state_(std::make_unique<State>(std::move(options)))
{
    State &state = *state_;
    if (state.options.workspace.empty())
        throw AgentHubError("Qoder ACP runtime requires a workspace directory");

    CliRuntimeProcess::Options process_options;
    process_options.executable = state.options.executable.empty() ? find_executable("qoderclicn")
                                                                 : state.options.executable;
    process_options.arguments = {"--acp", "--permission-mode", "dont_ask", "--tools", ""};
    if (!state.options.model.empty())
    {
        process_options.arguments.push_back("--model");
        process_options.arguments.push_back(state.options.model);
    }
    process_options.working_directory = state.options.workspace;
    process_options.write_timeout = state.options.timeout;
    state.process = std::make_unique<CliRuntimeProcess>(std::move(process_options));

    State *const self = state_.get();
    state.rpc = std::make_unique<CliRuntimeJsonRpc>(
        *state.process, [self](const nlohmann::json &message) { self->on_notification(message); },
        answer_server_request);

    const auto initialize = state.rpc->request(
        "initialize",
        nlohmann::json{{"protocolVersion", 1},
                       {"clientCapabilities",
                        {{"fs", {{"readTextFile", false}, {"writeTextFile", false}}},
                         {"terminal", false}}}},
        state.options.timeout);
    if (initialize.kind != CliRuntimeJsonRpc::ReplyKind::Result)
        throw AgentHubError("Qoder ACP did not accept initialize: " + describe(initialize));

    const auto &result = initialize.payload;
    if (result.contains("agentInfo") && result["agentInfo"].contains("version") &&
        result["agentInfo"]["version"].is_string())
        state.agent_version = result["agentInfo"]["version"].get<std::string>();
    if (result.contains("agentCapabilities"))
    {
        const auto &capabilities = result["agentCapabilities"];
        if (capabilities.contains("_meta") && capabilities["_meta"].contains("qoder"))
        {
            const auto &qoder = capabilities["_meta"]["qoder"];
            state.declared_prompt_queueing =
                qoder.contains("promptQueueing") && qoder["promptQueueing"].is_boolean() &&
                qoder["promptQueueing"].get<bool>();
        }
    }

    const auto session = state.rpc->request(
        "session/new",
        nlohmann::json{{"cwd", agent_hub_tool::path_to_utf8(state.options.workspace)},
                       {"mcpServers", nlohmann::json::array()}},
        state.options.timeout);
    if (session.kind != CliRuntimeJsonRpc::ReplyKind::Result)
        throw AgentHubError("Qoder ACP did not create a session: " + describe(session));
    if (!session.payload.contains("sessionId") || !session.payload["sessionId"].is_string())
        throw AgentHubError("Qoder ACP session/new reply has no sessionId");
    state.session_id = session.payload["sessionId"].get<std::string>();
}

QoderAcpRuntime::~QoderAcpRuntime()
{
    state_->rpc.reset();
    state_->process.reset();
}

std::string QoderAcpRuntime::start_turn(const std::string &prompt)
{
    State &state = *state_;
    // ACP 的 session/prompt 没有受理回执，结果在整轮结束时才返回；
    // 这里只发送一次请求，在途状态由输出块确认。
    const auto request_id = state.rpc->send_request(
        "session/prompt",
        nlohmann::json{{"sessionId", state.session_id},
                       {"prompt", nlohmann::json::array(
                                      {nlohmann::json{{"type", "text"}, {"text", prompt}}})}});
    {
        const std::lock_guard<std::mutex> lock(state.mutex);
        state.pending_turn_request = request_id;
    }
    wait_for_agent_output(state.options.timeout);
    return state.session_id;
}

AppendOutcome QoderAcpRuntime::append_message(const std::string &, MessageIntent)
{
    // 两种意图都关闭：实测的 ACP 行为会中断当前轮，不满足任何一个意图。
    const std::lock_guard<std::mutex> lock(state_->mutex);
    state_->last_append_evidence =
        "unsupported: measured ACP session/prompt during a turn interrupts that turn; nothing sent";
    return AppendOutcome::Unsupported;
}

bool QoderAcpRuntime::wait_for_agent_output(std::chrono::milliseconds timeout) const
{
    const State &state = *state_;
    std::unique_lock<std::mutex> lock(state.mutex);
    return state.ready.wait_for(lock, timeout, [&state] { return state.agent_output_seen; });
}

std::string QoderAcpRuntime::take_turn_result()
{
    State &state = *state_;
    std::int64_t request_id = -1;
    {
        const std::lock_guard<std::mutex> lock(state.mutex);
        request_id = state.pending_turn_request;
    }
    if (request_id < 0)
        return {};

    const auto reply = state.rpc->take_reply(request_id);
    if (!reply)
        return {};
    {
        const std::lock_guard<std::mutex> lock(state.mutex);
        state.pending_turn_request = -1;
    }
    if (reply->kind != CliRuntimeJsonRpc::ReplyKind::Result)
        return describe(*reply);
    if (reply->payload.contains("stopReason") && reply->payload["stopReason"].is_string())
        return reply->payload["stopReason"].get<std::string>();
    return "result-without-stop-reason";
}

std::uint32_t QoderAcpRuntime::process_id() const
{
    return state_->process ? state_->process->process_id() : 0;
}

std::string QoderAcpRuntime::agent_version() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->agent_version;
}

std::string QoderAcpRuntime::session_id() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->session_id;
}

std::string QoderAcpRuntime::agent_text() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->agent_text;
}

bool QoderAcpRuntime::declared_prompt_queueing() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->declared_prompt_queueing;
}

std::string QoderAcpRuntime::last_append_evidence() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->last_append_evidence;
}
