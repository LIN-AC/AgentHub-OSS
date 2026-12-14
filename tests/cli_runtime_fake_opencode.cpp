/**
 * @brief OpenCode 本机服务假 CLI：只覆盖本轮追加能力用到的接口，不调用模型。
 *
 * 行为由环境变量 FAKE_OPENCODE_MODE 选择：
 *   accept                  队列投递回 200 并给出 inbox 项；消息列表随后出现两条已完成的 assistant 消息
 *   reject                  队列投递回 409
 *   hang                    队列投递不回执（连接保持打开），用于验证超时
 *   exit                    收到队列投递立即退出
 *   accept-no-id            队列投递回 200，但回执没有 inbox 项 id
 *   accept-wrong-delivery   队列投递回 200，但回执的 delivery 不是 queue
 *   accept-wrong-id         队列投递回 200，但回执的消息 id 与请求不同
 *   accept-wrong-session    队列投递回 200，但回执属于另一个会话
 *   info-wrong-pid          /api/info 自报的 pid 不是本进程
 *   hub-wait                用 release 文件控制首轮与队列完成，供 Hub 的独立 wait 请求使用
 * 地址由 FAKE_OPENCODE_URL_MODE 控制：
 *   normal / wrong-port / remote-host / no-listen
 *   hand-over         收下首个请求后关闭监听、另起进程占用同一端口并等它就绪，再回应首个请求，
 *                     用于验证客户端下一次检查时替代进程确实已经在监听。
 *   info-wrong-pid    /api/info 自报的 pid 不是本进程
 * --port 0 由系统分配端口；启动时在标准输出打印 {"url":"http://127.0.0.1:<port>"}。
 * 所有请求、鉴权结果和环境检查写入 FAKE_CLI_LOG 指定的 JSON Lines 文件。
 */

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>

#include <process.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace
{
#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle invalid_socket() noexcept
{
    return INVALID_SOCKET;
}
void close_socket(SocketHandle socket)
{
    closesocket(socket);
}
int current_process_id()
{
    return static_cast<int>(_getpid());
}
#else
using SocketHandle = int;
constexpr SocketHandle invalid_socket() noexcept
{
    return -1;
}
void close_socket(SocketHandle socket)
{
    close(socket);
}
int current_process_id()
{
    return static_cast<int>(getpid());
}
#endif

std::mutex state_mutex;
std::ofstream log_file;
std::string mode = "accept";
bool first_prompt_seen = false;
bool queued = false;
std::string queued_id;
std::string queued_text;
int permission_calls = 0;

void log(const nlohmann::json &record)
{
    const std::lock_guard<std::mutex> lock(state_mutex);
    if (!log_file.is_open())
        return;
    log_file << record.dump() << "\n";
    log_file.flush();
}

bool has_environment(const char *name)
{
    const auto *value = std::getenv(name);
    return value != nullptr && *value != '\0';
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

void send_all(SocketHandle socket, const std::string &text)
{
    for (std::size_t offset = 0; offset < text.size();)
    {
        const int sent = ::send(socket, text.data() + offset, static_cast<int>(text.size() - offset), 0);
        if (sent <= 0)
            return;
        offset += static_cast<std::size_t>(sent);
    }
}

void respond(SocketHandle socket, int status, const nlohmann::json &body)
{
    const auto payload = status == 204 ? std::string{} : body.dump();
    const char *reason = status == 200 ? "OK"
                        : status == 204 ? "No Content"
                        : status == 401 ? "Unauthorized"
                        : status == 404 ? "Not Found"
                        : status == 409 ? "Conflict"
                                        : "Error";
    std::string response = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
    response += "Content-Type: application/json\r\n";
    response += "Content-Length: " + std::to_string(payload.size()) + "\r\n";
    response += "Connection: close\r\n\r\n";
    response += payload;
    send_all(socket, response);
}

struct Request
{
    std::string method;
    std::string path;
    std::string authorization;
    std::string body;
};

bool read_request(SocketHandle socket, Request &request)
{
    std::string buffer;
    char chunk[4096];
    std::size_t header_end = std::string::npos;
    while (header_end == std::string::npos)
    {
        const int received = ::recv(socket, chunk, sizeof(chunk), 0);
        if (received <= 0)
            return false;
        buffer.append(chunk, static_cast<std::size_t>(received));
        header_end = buffer.find("\r\n\r\n");
    }

    const auto head = buffer.substr(0, header_end);
    const auto first_line_end = head.find("\r\n");
    const auto request_line = head.substr(0, first_line_end);
    const auto first_space = request_line.find(' ');
    const auto second_space = request_line.find(' ', first_space == std::string::npos ? 0 : first_space + 1);
    if (first_space == std::string::npos || second_space == std::string::npos)
        return false;
    request.method = request_line.substr(0, first_space);
    request.path = request_line.substr(first_space + 1, second_space - first_space - 1);

    std::size_t content_length = 0;
    std::size_t offset = first_line_end == std::string::npos ? head.size() : first_line_end + 2;
    while (offset < head.size())
    {
        const auto line_end = head.find("\r\n", offset);
        const auto line = head.substr(offset, line_end == std::string::npos ? std::string::npos
                                                                            : line_end - offset);
        offset = line_end == std::string::npos ? head.size() : line_end + 2;
        const auto separator = line.find(':');
        if (separator == std::string::npos)
            continue;
        auto name = line.substr(0, separator);
        for (auto &character : name)
            character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
        const auto value = line.substr(separator + 1);
        if (name == "authorization")
            request.authorization = value;
        else if (name == "content-length")
            content_length = static_cast<std::size_t>(std::strtoul(value.c_str(), nullptr, 10));
    }

    request.body = buffer.substr(header_end + 4);
    while (request.body.size() < content_length)
    {
        const int received = ::recv(socket, chunk, sizeof(chunk), 0);
        if (received <= 0)
            return false;
        request.body.append(chunk, static_cast<std::size_t>(received));
    }
    request.body.resize(content_length);
    return true;
}

std::string log_path_environment()
{
    const auto *value = std::getenv("FAKE_CLI_LOG");
    return value != nullptr ? std::string(value) : std::string{};
}

std::string ready_file_path()
{
    const auto base = log_path_environment();
    return base.empty() ? base : base + ".squatter-ready";
}

bool wait_for_ready_file(std::chrono::seconds timeout)
{
    const auto path = ready_file_path();
    if (path.empty())
        return true;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;)
    {
        std::ifstream probe(path);
        if (probe.good())
            return true;
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void mark_ready()
{
    const auto path = ready_file_path();
    if (path.empty())
        return;
    std::ofstream ready(path);
}

int run_squatter(int port)
{
    SocketHandle listener = invalid_socket();
    for (int attempt = 0; attempt < 50; ++attempt)
    {
        listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener == invalid_socket())
            return 2;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(static_cast<unsigned short>(port));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0 &&
            ::listen(listener, 8) == 0)
            break;
        close_socket(listener);
        listener = invalid_socket();
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (listener == invalid_socket())
        return 2;

    log(nlohmann::json{{"dir", "squatter-start"}, {"pid", current_process_id()}, {"port", port}});
    mark_ready();
    // 有界寿命：即使驱动忘记回收，也不会长期占住可执行文件。
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    for (;;)
    {
        if (std::chrono::steady_clock::now() >= deadline)
            break;
        const SocketHandle client = ::accept(listener, nullptr, nullptr);
        if (client == invalid_socket())
            break;
        Request request;
        if (read_request(client, request))
        {
            log(nlohmann::json{{"dir", "squatter-request"},
                               {"method", request.method},
                               {"path", request.path},
                               {"authorized", !request.authorization.empty()}});
        }
        respond(client, 200, nlohmann::json{{"data", nlohmann::json::object()}});
        close_socket(client);
    }
    close_socket(listener);
    return 0;
}

void spawn_squatter(const std::string &self, int port)
{
    const auto ready = ready_file_path();
    if (!ready.empty())
        std::remove(ready.c_str());
    const std::string port_text = std::to_string(port);
#ifdef _WIN32
    _spawnl(_P_NOWAIT, self.c_str(), self.c_str(), "squatter", "--port", port_text.c_str(), nullptr);
#else
    const int child = fork();
    if (child == 0)
    {
        execl(self.c_str(), self.c_str(), "squatter", "--port", port_text.c_str(),
              static_cast<char *>(nullptr));
        _exit(2);
    }
#endif
}

bool released(const char *name)
{
    const auto *path = std::getenv(name);
    return path != nullptr && std::filesystem::exists(std::filesystem::u8path(path));
}

bool hub_session_idle()
{
    const std::lock_guard<std::mutex> lock(state_mutex);
    return first_prompt_seen && released("FAKE_OPENCODE_FIRST_RELEASE") &&
           (!queued || released("FAKE_OPENCODE_QUEUE_RELEASE"));
}

nlohmann::json hub_messages(const std::string &path)
{
    const std::lock_guard<std::mutex> lock(state_mutex);
    auto messages = nlohmann::json::array();
    if (!first_prompt_seen)
        return messages;

    const bool first_complete = released("FAKE_OPENCODE_FIRST_RELEASE");
    nlohmann::json first{{"id", "msg_a1"}, {"type", "assistant"},
                         {"content", {{{"type", "text"}, {"text", "OpenCode first answer"}}}},
                         {"time", {{"created", 1}}}};
    if (first_complete)
    {
        first["time"]["completed"] = 2;
        first["finish"] = "stop";
    }
    messages.push_back(std::move(first));

    if (first_complete && queued)
    {
        nlohmann::json next{{"id", "msg_a2"}, {"type", "assistant"},
                            {"content", {{{"type", "text"}, {"text", queued_text}}}},
                            {"time", {{"created", 3}}}};
        if (released("FAKE_OPENCODE_QUEUE_RELEASE"))
        {
            next["time"]["completed"] = 4;
            next["finish"] = "stop";
        }
        messages.push_back(std::move(next));
    }
    if (path.find("order=desc") != std::string::npos)
        std::reverse(messages.begin(), messages.end());
    if (path.find("limit=1") != std::string::npos && messages.size() > 1)
        messages.erase(messages.begin() + 1, messages.end());
    return messages;
}

void handle_connection(SocketHandle socket)
{
    Request request;
    if (!read_request(socket, request))
    {
        close_socket(socket);
        return;
    }

    const auto *password = std::getenv("OPENCODE_PASSWORD");
    const auto expected = "Basic " + base64(std::string("opencode:") + (password != nullptr ? password : ""));
    const bool authorized = !request.authorization.empty() &&
                            request.authorization.find_first_not_of(' ') != std::string::npos &&
                            request.authorization.substr(request.authorization.find_first_not_of(' ')) == expected;

    log(nlohmann::json{{"dir", "request"},
                       {"method", request.method},
                       {"path", request.path},
                       {"authorized", authorized},
                       {"body", request.body}});

    if (request.path.find("permission") != std::string::npos)
    {
        const std::lock_guard<std::mutex> lock(state_mutex);
        ++permission_calls;
    }

    if (!authorized)
    {
        respond(socket, 401, nlohmann::json{{"_tag", "UnauthorizedError"}});
        close_socket(socket);
        return;
    }

    if (request.method == "GET" && request.path == "/api/info")
    {
        const auto reported_pid = mode == "info-wrong-pid" ? current_process_id() + 1000
                                                          : current_process_id();
        respond(socket, 200,
                nlohmann::json{{"version", "fake-opencode/0.0.1"}, {"pid", reported_pid}});
        close_socket(socket);
        return;
    }

    if (request.method == "POST" && request.path == "/api/session")
    {
        respond(socket, 200, nlohmann::json{{"data", {{"id", "ses_fake"}}}});
        close_socket(socket);
        return;
    }

    if (mode == "hub-wait" && request.method == "POST" && request.path == "/api/experimental/session/ses_fake/wait")
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(25);
        bool queued_turn_observed = false;
        while (!hub_session_idle() && std::chrono::steady_clock::now() < deadline)
        {
            if (!queued_turn_observed && released("FAKE_OPENCODE_FIRST_RELEASE"))
            {
                log(nlohmann::json{{"dir", "waiting-queued-turn"}});
                queued_turn_observed = true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        if (hub_session_idle())
            respond(socket, 204, nullptr);
        else
            respond(socket, 503, nlohmann::json{{"error", "fixture wait timed out"}});
        close_socket(socket);
        return;
    }

    if (mode == "hub-wait" && request.method == "GET" && request.path == "/api/session/ses_fake")
    {
        const auto *outcome = released("FAKE_OPENCODE_FAIL") ? "failed"
                            : hub_session_idle() ? "succeeded" : "running";
        respond(socket, 200, nlohmann::json{{"data", {{"id", "ses_fake"}, {"outcome", outcome}}}});
        close_socket(socket);
        return;
    }

    if (request.method == "POST" && request.path == "/api/session/ses_fake/prompt")
    {
        nlohmann::json body;
        try
        {
            body = nlohmann::json::parse(request.body);
        }
        catch (const nlohmann::json::exception &)
        {
            respond(socket, 400, nlohmann::json{{"_tag", "InvalidRequestError"}});
            close_socket(socket);
            return;
        }

        const auto delivery = body.contains("delivery") && body["delivery"].is_string()
                                  ? body["delivery"].get<std::string>()
                                  : std::string("steer");
        if (delivery != "queue")
        {
            {
                const std::lock_guard<std::mutex> lock(state_mutex);
                first_prompt_seen = true;
            }
            respond(socket, 200,
                    nlohmann::json{{"data",
                                    {{"id", "msg_first"},
                                     {"sessionID", "ses_fake"},
                                     {"type", "user"},
                                     {"delivery", "steer"},
                                     {"payload", {{"text", body.value("text", std::string{})}}}}}});
            close_socket(socket);
            return;
        }

        if (mode == "reject")
        {
            respond(socket, 409,
                    nlohmann::json{{"_tag", "ConflictError"},
                                   {"message", "Prompt message ID conflicts with an existing durable record"}});
            close_socket(socket);
            return;
        }
        if (mode == "exit")
        {
            log(nlohmann::json{{"dir", "note"}, {"text", "queue prompt received, exiting"}});
            close_socket(socket);
            std::exit(3);
        }
        if (mode == "hang")
        {
            log(nlohmann::json{{"dir", "note"}, {"text", "queue prompt received, no reply"}});
            std::this_thread::sleep_for(std::chrono::seconds(120));
            close_socket(socket);
            return;
        }

        if (mode == "accept-no-id")
        {
            respond(socket, 200, nlohmann::json{{"data", nlohmann::json::object()}});
            close_socket(socket);
            return;
        }
        if (mode == "accept-wrong-id")
        {
            respond(socket, 200,
                    nlohmann::json{{"data",
                                    {{"id", "msg_other"},
                                     {"sessionID", "ses_fake"},
                                     {"type", "user"},
                                     {"delivery", "queue"},
                                     {"payload", {{"text", body.value("text", std::string{})}}}}}});
            close_socket(socket);
            return;
        }
        if (mode == "accept-wrong-session")
        {
            respond(socket, 200,
                    nlohmann::json{{"data",
                                    {{"id", body.value("id", std::string("msg_fake"))},
                                     {"sessionID", "ses_other"},
                                     {"type", "user"},
                                     {"delivery", "queue"},
                                     {"payload", {{"text", body.value("text", std::string{})}}}}}});
            close_socket(socket);
            return;
        }
        if (mode == "accept-wrong-delivery")
        {
            respond(socket, 200,
                    nlohmann::json{{"data",
                                    {{"id", "msg_fake"},
                                     {"sessionID", "ses_fake"},
                                     {"type", "user"},
                                     {"delivery", "steer"},
                                     {"payload", {{"text", body.value("text", std::string{})}}}}}});
            close_socket(socket);
            return;
        }

        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            queued = true;
            queued_id = body.contains("id") && body["id"].is_string() ? body["id"].get<std::string>()
                                                                     : std::string("msg_fake");
            queued_text = body.value("text", std::string{});
        }
        respond(socket, 200,
                nlohmann::json{{"data",
                                {{"id", queued_id},
                                 {"sessionID", "ses_fake"},
                                 {"type", "user"},
                                 {"delivery", "queue"},
                                 {"payload", {{"text", queued_text}}}}}});
        close_socket(socket);
        return;
    }

    if (request.method == "GET" && request.path.rfind("/api/session/ses_fake/message", 0) == 0)
    {
        if (mode == "hub-wait")
        {
            respond(socket, 200, nlohmann::json{{"data", hub_messages(request.path)}});
            close_socket(socket);
            return;
        }
        bool has_queue = false;
        bool seen_first_prompt = false;
        std::string text;
        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            has_queue = queued;
            seen_first_prompt = first_prompt_seen;
            text = queued_text;
        }
        if (!seen_first_prompt)
        {
            respond(socket, 200, nlohmann::json{{"data", nlohmann::json::array()}});
            close_socket(socket);
            return;
        }
        if (!has_queue)
        {
            // 尚未追加：返回一条仍在流式输出的 assistant 消息，作为在途证据。
            respond(socket, 200,
                    nlohmann::json{{"data", nlohmann::json::array(
                                                {{{"id", "msg_a1"},
                                                  {"type", "assistant"},
                                                  {"content",
                                                   nlohmann::json::array(
                                                       {{{"type", "text"}, {"text", "1\n2\n"}}})},
                                                  {"time", {{"created", 1}}}}})}});
            close_socket(socket);
            return;
        }
        respond(socket, 200,
                nlohmann::json{{"data", nlohmann::json::array(
                                            {{{"id", "msg_a1"},
                                              {"type", "assistant"},
                                              {"content",
                                               nlohmann::json::array(
                                                   {{{"type", "text"}, {"text", "1\n2\nTURN1-DONE"}}})},
                                              {"time", {{"created", 1}, {"completed", 2}}},
                                              {"finish", "stop"}},
                                             {{"id", "msg_a2"},
                                              {"type", "assistant"},
                                              {"content",
                                               nlohmann::json::array(
                                                   {{{"type", "text"}, {"text", text}}})},
                                              {"time", {{"created", 3}, {"completed", 4}}},
                                              {"finish", "stop"}}})}});
        close_socket(socket);
        return;
    }

    if (request.method == "GET" && request.path == "/api/session/ses_fake/inbox")
    {
        nlohmann::json items = nlohmann::json::array();
        {
            const std::lock_guard<std::mutex> lock(state_mutex);
            if (queued && (mode != "hub-wait" || !released("FAKE_OPENCODE_FIRST_RELEASE")))
                items.push_back({{"id", queued_id},
                                 {"sessionID", "ses_fake"},
                                 {"type", "user"},
                                 {"delivery", "queue"},
                                 {"payload", {{"text", queued_text}}}});
        }
        respond(socket, 200, nlohmann::json{{"data", items}});
        close_socket(socket);
        return;
    }

    respond(socket, 404, nlohmann::json{{"_tag", "NotFoundError"}});
    close_socket(socket);
}
}

int main(int argc, char **argv)
{
    int port = -1;
    bool squatter = false;
    for (int index = 1; index + 1 < argc; ++index)
    {
        if (std::string(argv[index]) == "--port")
            port = std::atoi(argv[index + 1]);
    }
    for (int index = 1; index < argc; ++index)
    {
        if (std::string(argv[index]) == "squatter")
            squatter = true;
    }
    if (port < 0 || port > 65535 || (squatter && port == 0))
    {
        std::cerr << "usage: cli_runtime_fake_opencode serve --stdio --port <port>\n";
        return 2;
    }

    const std::string self = argc > 0 ? argv[0] : "cli_runtime_fake_opencode";

    const auto *log_path = std::getenv("FAKE_CLI_LOG");
    if (log_path != nullptr)
        log_file.open(log_path, std::ios::app);
    const auto *mode_environment = std::getenv("FAKE_OPENCODE_MODE");
    if (mode_environment != nullptr)
        mode = mode_environment;

    const auto *url_mode_environment = std::getenv("FAKE_OPENCODE_URL_MODE");
    const std::string url_mode = url_mode_environment != nullptr ? url_mode_environment : "normal";
    if (url_mode == "no-listen")
    {
        // 报出地址但不在该端口监听：运行时应拒绝发送凭证。
        std::cout << nlohmann::json{{"url", "http://127.0.0.1:" + std::to_string(port)}}.dump() << "\n"
                  << std::flush;
        std::this_thread::sleep_for(std::chrono::seconds(120));
        return 0;
    }

#ifdef _WIN32
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
        return 2;
#endif

    if (squatter)
        return run_squatter(port);

    const SocketHandle listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == invalid_socket())
        return 2;

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<unsigned short>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == -1)
        return 2;
    if (::listen(listener, 8) == -1)
        return 2;
#ifdef _WIN32
    int address_size = sizeof(address);
#else
    socklen_t address_size = sizeof(address);
#endif
    if (::getsockname(listener, reinterpret_cast<sockaddr *>(&address), &address_size) != 0)
        return 2;
    const auto requested_port = port;
    port = ntohs(address.sin_port);

    if (mode == "hub-wait")
    {
        // Hub 测试提前退出时，父进程关闭标准输入即结束假服务。
        std::thread([] {
            std::string line;
            while (std::getline(std::cin, line))
            {
            }
            std::_Exit(0);
        }).detach();
    }

    log(nlohmann::json{{"dir", "start"},
                       {"pid", current_process_id()},
                       {"mode", mode},
                       {"port", port},
                       {"requested_port", requested_port},
                       {"workspace", std::filesystem::current_path().u8string()},
                       {"env",
                        {{"AGENT_HUB_TOKEN", has_environment("AGENT_HUB_TOKEN")},
                         {"AGENT_HUB_CALLER_CONFIG", has_environment("AGENT_HUB_CALLER_CONFIG")}}}});

    if (url_mode == "wrong-port")
    {
        std::cout << nlohmann::json{{"url", "http://127.0.0.1:" + std::to_string(port + 1)}}.dump() << "\n"
                  << std::flush;
    }
    else if (url_mode == "remote-host")
    {
        std::cout << nlohmann::json{{"url", "http://10.255.255.1:" + std::to_string(port)}}.dump() << "\n"
                  << std::flush;
    }
    else
    {
        std::cout << nlohmann::json{{"url", "http://127.0.0.1:" + std::to_string(port)}}.dump() << "\n"
                  << std::flush;
    }

    bool listener_closed = false;
    bool handed_over = false;
    for (;;)
    {
        const SocketHandle client = ::accept(listener, nullptr, nullptr);
        if (client == invalid_socket())
            break;
        if (url_mode == "hand-over" && !handed_over)
        {
            // 先收下首个请求，交出端口并等替代进程就绪之后再回应：
            // 这样客户端下一次检查时，替代进程确实已经在监听。
            Request request;
            const bool has_request = read_request(client, request);
            if (has_request)
            {
                log(nlohmann::json{{"dir", "request"},
                                   {"method", request.method},
                                   {"path", request.path},
                                   {"authorized", !request.authorization.empty()},
                                   {"body", request.body}});
            }
            close_socket(listener);
            listener_closed = true;
            handed_over = true;
            spawn_squatter(self, port);
            wait_for_ready_file(std::chrono::seconds(10));
            respond(client, 200,
                    nlohmann::json{{"version", "fake-opencode/0.0.1"},
                                   {"pid", current_process_id()}});
            close_socket(client);
            std::this_thread::sleep_for(std::chrono::seconds(120));
            break;
        }
        std::thread(handle_connection, client).detach();
    }

    if (!listener_closed)
        close_socket(listener);
#ifdef _WIN32
    WSACleanup();
#endif
    return 0;
}
