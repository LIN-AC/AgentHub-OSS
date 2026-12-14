#include "codex_app_server_runtime.hpp"

#include <algorithm>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <set>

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
    // 审批一律拒绝：命令与文件改动都不放行，其余服务端请求由传输层回 -32601。
    if (method == "item/commandExecution/requestApproval" || method == "item/fileChange/requestApproval")
        return nlohmann::json{{"decision", "decline"}};
    return std::nullopt;
}

nlohmann::json text_input(const std::string &text)
{
    return nlohmann::json::array({nlohmann::json{{"type", "text"}, {"text", text}}});
}
}

struct CodexAppServerRuntime::State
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
        const auto params = message.contains("params") ? message["params"] : nlohmann::json::object();

        const std::lock_guard<std::mutex> lock(mutex);
        const auto notification_thread = params.find("threadId");
        if (thread_id.empty() || notification_thread == params.end() || *notification_thread != thread_id)
            return;
        if (method == "turn/started")
        {
            const auto turn = params.contains("turn") ? params["turn"] : nlohmann::json::object();
            const auto id = turn.contains("id") && turn["id"].is_string() ? turn["id"].get<std::string>()
                                                                         : std::string{};
            if (!id.empty())
            {
                // 已经收到终态的轮次不能再被标成活跃。
                if (completed_turn_ids.count(id) == 0)
                    active_turn_id = id;
            }
            ++turn_started_count;
        }
        else if (method == "turn/completed")
        {
            const auto turn = params.contains("turn") ? params["turn"] : nlohmann::json::object();
            const auto id = turn.contains("id") && turn["id"].is_string() ? turn["id"].get<std::string>()
                                                                         : std::string{};
            if (!id.empty())
                completed_turn_ids.insert(id);
            if (id == active_turn_id)
                active_turn_id.clear();
            last_completed_turn_id = id;
            last_turn_status = turn.contains("status") && turn["status"].is_string()
                ? turn["status"].get<std::string>() : std::string{};
            last_turn_error = turn.contains("error") && !turn["error"].is_null() ? turn["error"].dump()
                                                                                : std::string{};
            ++turn_completed_count;
        }
        else if (method == "item/agentMessage/delta")
        {
            if (!active_turn_id.empty() && params.contains("turnId") && params["turnId"] == active_turn_id &&
                params.contains("delta") && params["delta"].is_string())
            {
                agent_text.append(params["delta"].get<std::string>());
                agent_hub_tool::keep_tail(agent_text, max_agent_text_length);
                agent_output_seen = true;
            }
        }
        ready.notify_all();
    }

    Options options;
    mutable std::mutex mutex;
    mutable std::condition_variable ready;
    std::string server_version;
    std::string thread_id;
    std::string active_turn_id;
    std::string last_turn_id;
    std::string last_completed_turn_id;
    std::string last_turn_status;
    std::string agent_text;
    std::string last_append_evidence;
    std::string last_turn_error;
    std::set<std::string> completed_turn_ids;
    std::size_t turn_started_count = 0;
    std::size_t turn_completed_count = 0;
    bool agent_output_seen = false;

    // 连接与进程放在最后：析构时先收尾线程，再释放上面的字段。
    std::unique_ptr<CliRuntimeProcess> process;
    std::unique_ptr<CliRuntimeJsonRpc> rpc;
};

CodexAppServerRuntime::CodexAppServerRuntime(Options options)
    : state_(std::make_unique<State>(std::move(options)))
{
    State &state = *state_;
    if (state.options.workspace.empty())
        throw AgentHubError("Codex runtime requires a workspace directory");

    CliRuntimeProcess::Options process_options;
    process_options.executable = state.options.executable.empty() ? find_executable("codex")
                                                                 : state.options.executable;
    process_options.arguments = {"app-server"};
    process_options.working_directory = state.options.workspace;
    process_options.write_timeout = state.options.timeout;
    state.process = std::make_unique<CliRuntimeProcess>(std::move(process_options));

    State *const self = state_.get();
    state.rpc = std::make_unique<CliRuntimeJsonRpc>(
        *state.process, [self](const nlohmann::json &message) { self->on_notification(message); },
        answer_server_request);

    const auto initialize = state.rpc->request(
        "initialize",
        nlohmann::json{{"clientInfo", {{"name", "agenthub-cli-runtime"}, {"version", "1.0.0"}}}},
        state.options.timeout);
    if (initialize.kind != CliRuntimeJsonRpc::ReplyKind::Result)
        throw AgentHubError("Codex app-server did not accept initialize: " + describe(initialize));
    state.server_version = initialize.payload.contains("userAgent") && initialize.payload["userAgent"].is_string()
                               ? initialize.payload["userAgent"].get<std::string>()
                               : std::string{};
    state.rpc->notify("initialized", nlohmann::json::object());

    nlohmann::json thread_params{{"cwd", agent_hub_tool::path_to_utf8(state.options.workspace)},
                                 {"sandbox", state.options.sandbox},
                                 {"approvalPolicy", state.options.approval_policy},
                                 {"ephemeral", true}};
    if (!state.options.model.empty())
        thread_params["model"] = state.options.model;

    const auto thread = state.rpc->request("thread/start", thread_params, state.options.timeout);
    if (thread.kind != CliRuntimeJsonRpc::ReplyKind::Result)
        throw AgentHubError("Codex app-server did not start a thread: " + describe(thread));
    if (!thread.payload.contains("thread") || !thread.payload["thread"].contains("id") ||
        !thread.payload["thread"]["id"].is_string())
        throw AgentHubError("Codex app-server thread/start reply has no thread id");
    auto thread_id = thread.payload["thread"]["id"].get<std::string>();
    if (!agent_hub_tool::has_text(thread_id))
        throw AgentHubError("Codex app-server thread/start reply has no thread id");
    const std::lock_guard<std::mutex> lock(state.mutex);
    state.thread_id = std::move(thread_id);
}

CodexAppServerRuntime::~CodexAppServerRuntime()
{
    state_->rpc.reset();
    state_->process.reset();
}

std::string CodexAppServerRuntime::start_turn(const std::string &prompt)
{
    State &state = *state_;
    const auto reply = state.rpc->request(
        "turn/start", nlohmann::json{{"threadId", state.thread_id}, {"input", text_input(prompt)}},
        state.options.timeout);
    if (reply.kind != CliRuntimeJsonRpc::ReplyKind::Result)
        throw AgentHubError("Codex app-server did not start a turn: " + describe(reply));
    if (!reply.payload.contains("turn") || !reply.payload["turn"].contains("id") ||
        !reply.payload["turn"]["id"].is_string())
        throw AgentHubError("Codex app-server turn/start reply has no turn id");

    const auto turn_id = reply.payload["turn"]["id"].get<std::string>();
    if (!agent_hub_tool::has_text(turn_id))
        throw AgentHubError("Codex app-server turn/start reply has no turn id");
    const std::lock_guard<std::mutex> lock(state.mutex);
    state.last_turn_id = turn_id;
    // 回执晚于 turn/completed 到达时，轮次已是终态，不能再标成活跃。
    if (state.completed_turn_ids.count(turn_id) == 0)
        state.active_turn_id = turn_id;
    return turn_id;
}

AppendOutcome CodexAppServerRuntime::append_message(const std::string &body, MessageIntent intent)
{
    State &state = *state_;
    if (intent != MessageIntent::AppendToCurrentTurn)
    {
        // app-server 上没有已验证的入队方法，保持关闭；不把补充当前轮改写成别的调用。
        const std::lock_guard<std::mutex> lock(state.mutex);
        state.last_append_evidence = "unsupported: no verified queue method on codex app-server";
        return AppendOutcome::Unsupported;
    }

    std::string expected_turn_id;
    {
        const std::lock_guard<std::mutex> lock(state.mutex);
        // 没有活动轮时仍按最后一个已知轮次发送，由 CLI 给出明确拒绝，而不是本地猜测。
        expected_turn_id = state.active_turn_id.empty() ? state.last_turn_id : state.active_turn_id;
    }

    const auto reply = state.rpc->request(
        "turn/steer",
        nlohmann::json{{"threadId", state.thread_id},
                       {"expectedTurnId", expected_turn_id},
                       {"input", text_input(body)}},
        state.options.timeout);

    AppendOutcome outcome = AppendOutcome::DeliveryUnknown;
    std::string evidence;
    switch (reply.kind)
    {
    case CliRuntimeJsonRpc::ReplyKind::Result:
    {
        const auto turn_id = reply.payload.contains("turnId") && reply.payload["turnId"].is_string()
                                 ? reply.payload["turnId"].get<std::string>()
                                 : std::string{};
        if (turn_id.empty())
        {
            // 没有可核对的轮次 id 就不能算受理。
            evidence = "turn/steer reply has no turn id; delivery unknown, not resent";
        }
        else if (turn_id != expected_turn_id)
        {
            // 回执必须对上本次请求的轮次，否则无法确认这条消息属于本次追加。
            evidence = "turn/steer reply turn id does not match the requested turn; "
                       "delivery unknown, not resent";
        }
        else
        {
            outcome = AppendOutcome::Accepted;
            evidence = "turn/steer accepted " + shorten(reply.payload.dump());
        }
        break;
    }
    case CliRuntimeJsonRpc::ReplyKind::Error:
        outcome = AppendOutcome::Rejected;
        evidence = "turn/steer rejected " + shorten(reply.payload.dump());
        break;
    case CliRuntimeJsonRpc::ReplyKind::Timeout:
        evidence = "turn/steer timed out; not resent";
        break;
    case CliRuntimeJsonRpc::ReplyKind::Disconnected:
        evidence = "turn/steer connection lost; not resent";
        break;
    case CliRuntimeJsonRpc::ReplyKind::Malformed:
        evidence = "turn/steer reply is malformed; delivery unknown, not resent";
        break;
    }

    const std::lock_guard<std::mutex> lock(state.mutex);
    state.last_append_evidence = evidence;
    return outcome;
}

bool CodexAppServerRuntime::wait_for_agent_output(std::chrono::milliseconds timeout) const
{
    const State &state = *state_;
    std::unique_lock<std::mutex> lock(state.mutex);
    return state.ready.wait_for(lock, timeout, [&state] { return state.agent_output_seen; });
}

bool CodexAppServerRuntime::wait_for_turn_completion(std::chrono::milliseconds timeout) const
{
    const State &state = *state_;
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + timeout;
    std::unique_lock<std::mutex> lock(state.mutex);
    while (state.last_turn_id.empty() || state.completed_turn_ids.count(state.last_turn_id) == 0)
    {
        const auto now = Clock::now();
        if (now >= deadline || !state.rpc->connected())
            return false;
        // 传输断开时不会再有轮次通知。仍需定期观察连接是否退出。
        state.ready.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds(250)));
    }
    return true;
}

bool CodexAppServerRuntime::turn_succeeded() const
{
    const State &state = *state_;
    const std::lock_guard<std::mutex> lock(state.mutex);
    return !state.last_turn_id.empty() && state.last_completed_turn_id == state.last_turn_id &&
           state.last_turn_status == "completed" && state.last_turn_error.empty();
}

std::uint32_t CodexAppServerRuntime::process_id() const
{
    return state_->process ? state_->process->process_id() : 0;
}

std::string CodexAppServerRuntime::server_version() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->server_version;
}

std::string CodexAppServerRuntime::thread_id() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->thread_id;
}

std::string CodexAppServerRuntime::active_turn_id() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->active_turn_id;
}

std::string CodexAppServerRuntime::agent_text() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->agent_text;
}

std::size_t CodexAppServerRuntime::turn_started_count() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->turn_started_count;
}

std::size_t CodexAppServerRuntime::turn_completed_count() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->turn_completed_count;
}

std::string CodexAppServerRuntime::last_append_evidence() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->last_append_evidence;
}

std::string CodexAppServerRuntime::last_turn_error() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->last_turn_error;
}
