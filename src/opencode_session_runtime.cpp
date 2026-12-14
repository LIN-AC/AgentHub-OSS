#include "opencode_session_runtime.hpp"

#include <chrono>
#include <cstdio>
#include <limits>
#include <mutex>
#include <random>
#include <string_view>
#include <thread>

#include <nlohmann/json.hpp>

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "cli_runtime_http_client.hpp"
#include "cli_runtime_process.hpp"
#include "find_execute.hpp"

namespace
{
constexpr std::size_t max_evidence_length = 512;
constexpr char loopback_host[] = "127.0.0.1";

std::string shorten(const std::string &text)
{
    if (text.size() <= max_evidence_length)
        return text;
    return text.substr(0, max_evidence_length);
}

std::string random_hex(std::size_t length)
{
    std::random_device device;
    std::string text;
    while (text.size() < length)
    {
        char buffer[9];
        std::snprintf(buffer, sizeof(buffer), "%08x", static_cast<unsigned>(device()));
        text += buffer;
    }
    text.resize(length);
    return text;
}

std::string base64(const std::string &input)
{
    static constexpr char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string output;
    std::size_t index = 0;
    while (index + 2 < input.size())
    {
        const unsigned value = (static_cast<unsigned char>(input[index]) << 16) |
                               (static_cast<unsigned char>(input[index + 1]) << 8) |
                               static_cast<unsigned char>(input[index + 2]);
        output.push_back(alphabet[(value >> 18) & 0x3F]);
        output.push_back(alphabet[(value >> 12) & 0x3F]);
        output.push_back(alphabet[(value >> 6) & 0x3F]);
        output.push_back(alphabet[value & 0x3F]);
        index += 3;
    }

    const auto remaining = input.size() - index;
    if (remaining == 1)
    {
        const unsigned value = static_cast<unsigned char>(input[index]) << 16;
        output.push_back(alphabet[(value >> 18) & 0x3F]);
        output.push_back(alphabet[(value >> 12) & 0x3F]);
        output.append("==");
    }
    else if (remaining == 2)
    {
        const unsigned value = (static_cast<unsigned char>(input[index]) << 16) |
                               (static_cast<unsigned char>(input[index + 1]) << 8);
        output.push_back(alphabet[(value >> 18) & 0x3F]);
        output.push_back(alphabet[(value >> 12) & 0x3F]);
        output.push_back(alphabet[(value >> 6) & 0x3F]);
        output.push_back('=');
    }
    return output;
}

nlohmann::json parse_json(const std::string &text, const std::string &what)
{
    try
    {
        return nlohmann::json::parse(text);
    }
    catch (const nlohmann::json::exception &error)
    {
        throw AgentHubError("Cannot parse " + what + ": " + error.what());
    }
}

nlohmann::json parse_reply_object(const std::string &text, const std::string &description)
{
    auto parsed = nlohmann::json::parse(text, nullptr, false);
    if (!parsed.is_object())
        throw AgentHubError("Malformed OpenCode " + description);
    return parsed;
}

bool wait_for_loopback_listener(std::uint16_t port, std::uint32_t process_id,
                                std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;)
    {
        if (loopback_listener_belongs_to(port, process_id))
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

std::uint16_t parse_service_port(const std::string &line)
{
    const auto parsed = parse_reply_object(line, "service address");
    if (!parsed.contains("url") || !parsed["url"].is_string())
        throw AgentHubError("OpenCode service address has no url");

    constexpr std::string_view scheme = "http://";
    const std::string_view url = parsed["url"].get_ref<const std::string &>();
    if (url.substr(0, scheme.size()) != scheme)
        throw AgentHubError("OpenCode service address must use HTTP");

    const auto authority = url.substr(scheme.size());
    const auto host_port = authority.substr(0, authority.find('/'));
    const auto colon = host_port.rfind(':');
    if (colon == std::string::npos)
        throw AgentHubError("OpenCode service address has no port");
    if (host_port.substr(0, colon) != loopback_host)
        throw AgentHubError("OpenCode service address is not the loopback interface");

    const auto port = agent_hub_tool::parse_integer<std::uint16_t>(host_port.substr(colon + 1));
    if (!port || *port == 0)
        throw AgentHubError("OpenCode service address has an invalid port");
    return *port;
}

std::string string_field(const nlohmann::json &value, const char *key)
{
    if (value.contains(key) && value[key].is_string())
        return value[key].get<std::string>();
    return {};
}

nlohmann::json read_session_data(CliRuntimeHttpClient &client, const std::string &path,
                                  const std::string &description)
{
    const auto response = client.request("GET", path, {});
    if (response.status != 200)
        throw AgentHubError("OpenCode service did not return " + description, response.status);
    auto parsed = parse_reply_object(response.body, description);
    if (!parsed.contains("data"))
        throw AgentHubError("Malformed OpenCode " + description);
    return std::move(parsed["data"]);
}
}

struct OpenCodeSessionRuntime::State
{
    explicit State(Options options_in) : options(std::move(options_in))
    {
    }

    Options options;
    std::string password;
    std::uint16_t port = 0;
    std::unique_ptr<CliRuntimeProcess> process;
    std::unique_ptr<CliRuntimeHttpClient> http;

    mutable std::mutex mutex;
    std::string server_version;
    std::uint32_t server_process_id = 0;
    std::string session_id;
    std::string last_append_evidence;
};

OpenCodeSessionRuntime::OpenCodeSessionRuntime(Options options)
    : state_(std::make_unique<State>(std::move(options)))
{
    State &state = *state_;
    if (state.options.workspace.empty())
        throw AgentHubError("OpenCode runtime requires a workspace directory");

    state.password = random_hex(24);

    CliRuntimeProcess::Options process_options;
    process_options.executable = state.options.executable;
    if (process_options.executable.empty())
    {
        try
        {
            process_options.executable = find_executable("opencode");
        }
        catch (const AgentHubError &)
        {
            process_options.executable = find_executable("opencode-cli");
        }
    }
    // 显式绑定回环，不依赖 CLI 的默认监听地址。
    process_options.arguments = {"serve", "--stdio", "--hostname", loopback_host, "--port",
                                 std::to_string(state.options.port), "--log-level", "warn"};
    process_options.working_directory = state.options.workspace;
    process_options.extra_environment = {{"OPENCODE_PASSWORD", state.password}};
    process_options.write_timeout = state.options.timeout;
    state.process = std::make_unique<CliRuntimeProcess>(std::move(process_options));

    std::string line;
    if (state.process->read_line(state.options.timeout, line) != CliRuntimeProcess::LineStatus::Line)
        throw AgentHubError("OpenCode service did not report its address");

    state.port = parse_service_port(line);
    // 指定 0 时读取服务实际分配的端口。指定固定端口时必须与回执一致。
    if (state.options.port != 0 && state.port != state.options.port)
        throw AgentHubError("OpenCode service reported an unexpected port");
    // 发送凭证之前先确认监听者就是本次启动的子进程。
    if (!wait_for_loopback_listener(state.port, state.process->process_id(), state.options.timeout))
        throw AgentHubError("OpenCode service port is not owned by the started process");

    state.http = std::make_unique<CliRuntimeHttpClient>(loopback_host, state.port,
                                                        base64("opencode:" + state.password),
                                                        state.process->process_id(),
                                                        state.options.timeout);

    const auto info = state.http->request("GET", "/api/info", {});
    if (info.status != 200)
        throw AgentHubError("OpenCode service rejected /api/info", info.status);
    const auto info_json = parse_reply_object(info.body, "service info");
    state.server_version = string_field(info_json, "version");
    if (!info_json.contains("pid") || !info_json["pid"].is_number_unsigned())
        throw AgentHubError("OpenCode service info has no pid");
    // 服务自报的身份必须就是本次启动的子进程，否则不再继续。
    if (info_json["pid"].get<std::uint64_t>() != state.process->process_id())
        throw AgentHubError("OpenCode service pid does not match the started process");
    state.server_process_id = state.process->process_id();

    nlohmann::json create{{"title", "agenthub cli runtime"},
                          {"location", {{"directory", agent_hub_tool::path_to_utf8(state.options.workspace)}}}};
    if (!state.options.model.empty() && !state.options.provider.empty())
        create["model"] = {{"id", state.options.model}, {"providerID", state.options.provider}};

    const auto created = state.http->request("POST", "/api/session", create.dump());
    if (created.status != 200)
        throw AgentHubError("OpenCode service did not create a session", created.status);
    const auto created_json = parse_reply_object(created.body, "session reply");
    if (created_json.contains("data"))
        state.session_id = string_field(created_json["data"], "id");
    constexpr std::string_view id_characters = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-";
    if (state.session_id.empty() || state.session_id.find_first_not_of(id_characters) != std::string::npos)
        throw AgentHubError("OpenCode session reply has no valid id");
}

OpenCodeSessionRuntime::~OpenCodeSessionRuntime()
{
    state_->http.reset();
    state_->process.reset();
}

std::string OpenCodeSessionRuntime::start_turn(const std::string &prompt)
{
    State &state = *state_;
    const nlohmann::json request{{"text", prompt}};
    const auto response =
        state.http->request("POST", "/api/session/" + state.session_id + "/prompt", request.dump());
    if (response.status != 200)
        throw AgentHubError("OpenCode service did not accept the first prompt", response.status);
    const auto parsed = parse_reply_object(response.body, "prompt reply");
    if (!parsed.contains("data"))
        throw AgentHubError("OpenCode prompt reply has no inbox id");
    if (string_field(parsed["data"], "sessionID") != state.session_id)
        throw AgentHubError("OpenCode prompt reply belongs to another session");
    auto inbox_id = string_field(parsed["data"], "id");
    if (!agent_hub_tool::has_text(inbox_id))
        throw AgentHubError("OpenCode prompt reply has no inbox id");
    return inbox_id;
}

void OpenCodeSessionRuntime::wait_for_idle(std::chrono::milliseconds timeout) const
{
    if (timeout.count() <= 0 || timeout.count() > std::numeric_limits<std::uint32_t>::max())
        throw AgentHubError("OpenCode idle wait timeout is out of range");

    const State &state = *state_;
    CliRuntimeHttpClient client(loopback_host, state.port, base64("opencode:" + state.password),
                                state.server_process_id, timeout);
    const auto response = client.request("POST", "/api/experimental/session/" + state.session_id + "/wait", {});
    if (response.status != 204)
        throw AgentHubError("OpenCode service did not confirm session idle", response.status);
}

std::string OpenCodeSessionRuntime::result_summary() const
{
    const State &state = *state_;
    const auto path = "/api/session/" + state.session_id;
    const auto inbox = read_session_data(*state.http, path + "/inbox", "session inbox");
    if (!inbox.is_array())
        throw AgentHubError("Malformed OpenCode session inbox");
    if (!inbox.empty())
        throw AgentHubError("OpenCode session still has queued inbox items");

    const auto session = read_session_data(*state.http, path, "session info");
    if (string_field(session, "id") != state.session_id)
        throw AgentHubError("Malformed OpenCode session info");
    if (session.contains("outcome") && string_field(session, "outcome") != "succeeded")
        throw AgentHubError("OpenCode session execution did not succeed");

    const auto messages = read_session_data(*state.http, path + "/message?order=desc&limit=1&type=assistant",
                                            "assistant message list");
    if (!messages.is_array() || messages.size() > 1)
        throw AgentHubError("Malformed OpenCode assistant message list");
    if (messages.empty())
        throw AgentHubError("OpenCode session has no assistant reply");

    const auto &message = messages.front();
    if (string_field(message, "type") != "assistant" || !agent_hub_tool::has_text(string_field(message, "id")) ||
        !message.contains("content") || !message["content"].is_array())
        throw AgentHubError("Malformed OpenCode assistant reply");

    const auto time = message.find("time");
    if (time == message.end() || !time->contains("completed") || !(*time)["completed"].is_number() ||
        string_field(message, "finish") != "stop" || (message.contains("error") && !message["error"].is_null()))
        throw AgentHubError("OpenCode assistant reply did not complete successfully");

    std::string result;
    for (const auto &part : message["content"])
    {
        const auto type = string_field(part, "type");
        if (type == "text" && part.contains("text") && part["text"].is_string())
            result += part["text"].get_ref<const std::string &>();
        else if (type != "reasoning" && type != "tool")
            throw AgentHubError("Malformed OpenCode assistant reply content");
    }
    if (!agent_hub_tool::has_text(result))
        throw AgentHubError("OpenCode assistant reply has no text");
    return result;
}

AppendOutcome OpenCodeSessionRuntime::append_message(const std::string &body, MessageIntent intent)
{
    State &state = *state_;
    if (intent != MessageIntent::QueueForNextTurn)
    {
        const std::lock_guard<std::mutex> lock(state.mutex);
        state.last_append_evidence = "unsupported: native steer delivery is not enabled for this runtime";
        return AppendOutcome::Unsupported;
    }

    // 消息 id 让调用方自己的重试保持幂等；本实现只发送一次，不自动重发。
    const auto sent_id = "msg_" + random_hex(24);
    const nlohmann::json request{{"text", body}, {"delivery", "queue"}, {"id", sent_id}};

    CliRuntimeHttpClient::Response response;
    try
    {
        response = state.http->request("POST", "/api/session/" + state.session_id + "/prompt",
                                       request.dump());
    }
    catch (const AgentHubError &error)
    {
        const std::lock_guard<std::mutex> lock(state.mutex);
        state.last_append_evidence =
            "prompt transport failed: " + shorten(error.what()) + "; not resent";
        return AppendOutcome::DeliveryUnknown;
    }

    AppendOutcome outcome = AppendOutcome::DeliveryUnknown;
    std::string evidence;
    if (response.status == 200)
    {
        // 200 只是传输成功：必须有可核对的 inbox 项，且投递方式确实是我们要求的排队。
        try
        {
            const auto parsed = parse_json(response.body, "OpenCode prompt reply");
            const auto &data = parsed.contains("data") ? parsed["data"] : nlohmann::json::object();
            const auto id = string_field(data, "id");
            const auto delivery = string_field(data, "delivery");
            const auto session = string_field(data, "sessionID");
            if (id.empty())
            {
                evidence = "prompt reply has no inbox id; delivery unknown, not resent";
            }
            else if (id != sent_id)
            {
                // 回执必须对上本次发送的消息 id。
                evidence = "prompt reply id does not match the sent message id; "
                           "delivery unknown, not resent";
            }
            else if (session != state.session_id)
            {
                // 回执必须属于本次绑定的会话。
                evidence = "prompt reply session does not match the bound session; "
                           "delivery unknown, not resent";
            }
            else if (delivery != "queue")
            {
                evidence = "prompt reply delivery is '" + delivery +
                           "' instead of queue; delivery unknown, not resent";
            }
            else
            {
                outcome = AppendOutcome::Accepted;
                evidence = "prompt queued id=" + id + " session=" + session + " delivery=" + delivery;
            }
        }
        catch (const AgentHubError &error)
        {
            evidence = "prompt reply unreadable: " + shorten(error.what()) +
                       "; delivery unknown, not resent";
        }
    }
    else if (response.status >= 400 && response.status < 500)
    {
        outcome = AppendOutcome::Rejected;
        evidence = "prompt rejected HTTP " + std::to_string(response.status) + ": " +
                   shorten(response.body);
    }
    else
    {
        evidence = "prompt returned HTTP " + std::to_string(response.status) +
                   "; delivery unknown, not resent";
    }

    const std::lock_guard<std::mutex> lock(state.mutex);
    state.last_append_evidence = evidence;
    return outcome;
}

std::vector<OpenCodeSessionRuntime::AssistantMessage> OpenCodeSessionRuntime::assistant_messages() const
{
    const State &state = *state_;
    const auto response =
        state.http->request("GET", "/api/session/" + state.session_id + "/message?order=asc", {});
    if (response.status != 200)
        throw AgentHubError("OpenCode service did not list messages", response.status,
                            shorten(response.body));

    std::vector<AssistantMessage> messages;
    const auto parsed = parse_json(response.body, "OpenCode message list");
    if (!parsed.contains("data") || !parsed["data"].is_array())
        return messages;

    for (const auto &item : parsed["data"])
    {
        if (string_field(item, "type") != "assistant")
            continue;
        AssistantMessage message;
        message.id = string_field(item, "id");
        if (item.contains("content") && item["content"].is_array())
        {
            for (const auto &part : item["content"])
            {
                if (string_field(part, "type") == "text")
                    message.text += string_field(part, "text");
            }
        }
        const auto time = item.contains("time") ? item["time"] : nlohmann::json::object();
        message.completed = time.contains("completed") && !time["completed"].is_null();
        message.finish = string_field(item, "finish");
        messages.push_back(std::move(message));
    }
    return messages;
}

std::vector<std::string> OpenCodeSessionRuntime::queued_inbox_ids() const
{
    const State &state = *state_;
    const auto response = state.http->request("GET", "/api/session/" + state.session_id + "/inbox", {});
    if (response.status != 200)
        throw AgentHubError("OpenCode service did not list the inbox", response.status,
                            shorten(response.body));

    std::vector<std::string> ids;
    const auto parsed = parse_json(response.body, "OpenCode inbox");
    if (!parsed.contains("data") || !parsed["data"].is_array())
        return ids;
    for (const auto &item : parsed["data"])
        ids.push_back(string_field(item, "id"));
    return ids;
}

std::uint32_t OpenCodeSessionRuntime::process_id() const
{
    return state_->process ? state_->process->process_id() : 0;
}

std::uint32_t OpenCodeSessionRuntime::server_process_id() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->server_process_id;
}

std::string OpenCodeSessionRuntime::server_version() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->server_version;
}

std::string OpenCodeSessionRuntime::session_id() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->session_id;
}

std::string OpenCodeSessionRuntime::last_append_evidence() const
{
    const std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->last_append_evidence;
}
