#include "cli_runtime_jsonrpc.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "agent_hub_error.hpp"

namespace
{
bool is_valid_error_object(const nlohmann::json &error)
{
    // JSON-RPC 的错误对象必须是带整数 code 和字符串 message 的对象，data 可选。
    if (!error.is_object())
        return false;
    if (!error.contains("code") || !error["code"].is_number_integer())
        return false;
    if (!error.contains("message") || !error["message"].is_string())
        return false;
    return true;
}

CliRuntimeJsonRpc::Reply classify(const nlohmann::json &reply)
{
    // 只有合法错误对象才算明确拒绝；字段冲突、error 不是对象、缺 code 或 message 一律按坏回执处理。
    const bool has_error_field = reply.contains("error");
    const bool has_result_field = reply.contains("result");
    if (has_error_field && has_result_field)
        return CliRuntimeJsonRpc::Reply{CliRuntimeJsonRpc::ReplyKind::Malformed, reply};
    if (has_error_field)
    {
        if (!is_valid_error_object(reply["error"]))
            return CliRuntimeJsonRpc::Reply{CliRuntimeJsonRpc::ReplyKind::Malformed, reply};
        return CliRuntimeJsonRpc::Reply{CliRuntimeJsonRpc::ReplyKind::Error, reply["error"]};
    }
    if (has_result_field && !reply["result"].is_null())
        return CliRuntimeJsonRpc::Reply{CliRuntimeJsonRpc::ReplyKind::Result, reply["result"]};
    return CliRuntimeJsonRpc::Reply{CliRuntimeJsonRpc::ReplyKind::Malformed, reply};
}

void handle_line(CliRuntimeProcess &process,
                 const std::function<void(const nlohmann::json &)> &on_notification,
                 const std::function<std::optional<nlohmann::json>(const std::string &,
                                                                   const nlohmann::json &)> &responder,
                 std::mutex &mutex, std::condition_variable &ready, std::set<std::int64_t> &waiting,
                 std::map<std::int64_t, nlohmann::json> &replies, const std::string &line)
{
    nlohmann::json message;
    try
    {
        message = nlohmann::json::parse(line);
    }
    catch (const nlohmann::json::exception &)
    {
        return;
    }
    if (!message.is_object())
        return;

    const bool has_method = message.contains("method") && message["method"].is_string();
    const bool has_id = message.contains("id") && !message["id"].is_null();

    if (has_method && has_id)
    {
        // 服务端请求：是否同意完全由 responder 决定，运行时自身不批准。
        const auto method = message["method"].get<std::string>();
        const auto params = message.contains("params") ? message["params"] : nlohmann::json::object();
        std::optional<nlohmann::json> result;
        try
        {
            result = responder(method, params);
        }
        catch (const std::exception &)
        {
            result = std::nullopt;
        }

        nlohmann::json response{{"jsonrpc", "2.0"}, {"id", message["id"]}};
        if (result)
            response["result"] = *result;
        else
            response["error"] = {{"code", -32601}, {"message", "request not supported by this runtime"}};
        try
        {
            process.write_line(response.dump());
        }
        catch (const AgentHubError &)
        {
            // 连接已断，无法回应；由调用方的回执状态反映。
        }
        return;
    }

    if (has_method)
    {
        try
        {
            on_notification(message);
        }
        catch (const std::exception &)
        {
            // 通知处理失败不影响连接。
        }
        return;
    }

    if (!has_id || !message["id"].is_number_integer())
        return;

    const auto id = message["id"].get<std::int64_t>();
    {
        const std::lock_guard<std::mutex> lock(mutex);
        if (waiting.count(id) == 0)
            return;
        replies[id] = message;
    }
    ready.notify_all();
}
}

struct CliRuntimeJsonRpc::State
{
    State(CliRuntimeProcess &process_in, NotificationHandler on_notification_in,
          ServerRequestResponder responder_in)
        : process(process_in), on_notification(std::move(on_notification_in)),
          responder(std::move(responder_in))
    {
    }

    void dispatch()
    {
        for (;;)
        {
            if (stopping.load())
                break;
            std::string line;
            const auto status = process.read_line(std::chrono::milliseconds(200), line);
            if (status == CliRuntimeProcess::LineStatus::Closed)
                break;
            if (status == CliRuntimeProcess::LineStatus::Timeout)
                continue;
            handle_line(process, on_notification, responder, mutex, ready, waiting, replies, line);
        }
        {
            const std::lock_guard<std::mutex> lock(mutex);
            disconnected.store(true);
        }
        ready.notify_all();
    }

    CliRuntimeProcess &process;
    NotificationHandler on_notification;
    ServerRequestResponder responder;
    std::atomic<bool> stopping{false};
    std::atomic<bool> disconnected{false};
    std::mutex mutex;
    std::condition_variable ready;
    std::set<std::int64_t> waiting;
    std::map<std::int64_t, nlohmann::json> replies;
    std::int64_t next_id = 0;
    std::thread dispatcher;
};

CliRuntimeJsonRpc::CliRuntimeJsonRpc(CliRuntimeProcess &process, NotificationHandler on_notification,
                                     ServerRequestResponder responder)
    : state_(std::make_unique<State>(process, std::move(on_notification), std::move(responder)))
{
    state_->dispatcher = std::thread([this] { state_->dispatch(); });
}

CliRuntimeJsonRpc::~CliRuntimeJsonRpc()
{
    state_->stopping.store(true);
    if (state_->dispatcher.joinable())
        state_->dispatcher.join();
}

CliRuntimeJsonRpc::Reply CliRuntimeJsonRpc::request(const std::string &method,
                                                   const nlohmann::json &params,
                                                   std::chrono::milliseconds timeout)
{
    State &state = *state_;
    std::int64_t id = 0;
    try
    {
        id = send_request(method, params);
    }
    catch (const AgentHubError &)
    {
        // 写入失败时无法确认 CLI 是否已收到，按送达未知处理，不重发。
        return Reply{ReplyKind::Disconnected, nlohmann::json::object()};
    }

    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock<std::mutex> lock(state.mutex);
    for (;;)
    {
        const auto found = state.replies.find(id);
        if (found != state.replies.end())
        {
            const auto reply = std::move(found->second);
            state.replies.erase(found);
            state.waiting.erase(id);
            return classify(reply);
        }
        if (state.disconnected.load())
        {
            state.waiting.erase(id);
            return Reply{ReplyKind::Disconnected, nlohmann::json::object()};
        }
        if (state.ready.wait_until(lock, deadline) == std::cv_status::timeout)
        {
            if (state.replies.count(id) != 0)
                continue;
            state.waiting.erase(id);
            return Reply{ReplyKind::Timeout, nlohmann::json::object()};
        }
    }
}

std::int64_t CliRuntimeJsonRpc::send_request(const std::string &method, const nlohmann::json &params)
{
    State &state = *state_;
    std::int64_t id = 0;
    {
        const std::lock_guard<std::mutex> lock(state.mutex);
        id = state.next_id++;
        state.waiting.insert(id);
    }

    const nlohmann::json message{{"jsonrpc", "2.0"}, {"id", id}, {"method", method}, {"params", params}};
    try
    {
        state.process.write_line(message.dump());
    }
    catch (const AgentHubError &)
    {
        const std::lock_guard<std::mutex> lock(state.mutex);
        state.waiting.erase(id);
        throw;
    }
    return id;
}

std::optional<CliRuntimeJsonRpc::Reply> CliRuntimeJsonRpc::take_reply(std::int64_t id)
{
    State &state = *state_;
    const std::lock_guard<std::mutex> lock(state.mutex);
    const auto found = state.replies.find(id);
    if (found == state.replies.end())
    {
        if (state.disconnected.load())
        {
            state.waiting.erase(id);
            return Reply{ReplyKind::Disconnected, nlohmann::json::object()};
        }
        return std::nullopt;
    }

    const auto reply = std::move(found->second);
    state.replies.erase(found);
    state.waiting.erase(id);
    return classify(reply);
}

void CliRuntimeJsonRpc::notify(const std::string &method, const nlohmann::json &params)
{
    const nlohmann::json message{{"jsonrpc", "2.0"}, {"method", method}, {"params", params}};
    state_->process.write_line(message.dump());
}

bool CliRuntimeJsonRpc::connected() const
{
    return !state_->disconnected.load();
}
