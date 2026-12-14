#ifndef _WIN32
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif

#include "http_server.hpp"

#ifdef _WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <iostream>
#include <memory>
#include <string_view>
#include <thread>
#include <utility>

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "thread_queue.hpp"

namespace
{
using Clock = std::chrono::steady_clock;

#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle invalid_socket = INVALID_SOCKET;
constexpr int socket_failure = SOCKET_ERROR;
#else
using SocketHandle = int;
constexpr SocketHandle invalid_socket = -1;
constexpr int socket_failure = -1;
#endif

int last_socket_error()
{
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

void close_socket(SocketHandle socket)
{
#ifdef _WIN32
    closesocket(socket);
#else
    close(socket);
#endif
}

class Winsock
{
public:
#ifdef _WIN32
    Winsock()
    {
        WSADATA data{};
        const int code = WSAStartup(MAKEWORD(2, 2), &data);
        if (code != 0)
            throw AgentHubError("Cannot initialize Winsock", code);
    }

    ~Winsock()
    {
        WSACleanup();
    }
#else
    Winsock() = default;
    ~Winsock() = default;
#endif

    Winsock(const Winsock &) = delete;
    Winsock &operator=(const Winsock &) = delete;
};

class Socket
{
public:
    explicit Socket(SocketHandle value) : value_(value) {}

    ~Socket()
    {
        if (value_ != invalid_socket)
            close_socket(value_);
    }

    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;
    Socket(Socket &&other) noexcept : value_(std::exchange(other.value_, invalid_socket)) {}

    SocketHandle get() const { return value_; }

private:
    SocketHandle value_;
};

bool set_socket_timeout(SocketHandle socket, int option, std::chrono::milliseconds timeout)
{
#ifdef _WIN32
    const DWORD value = static_cast<DWORD>(timeout.count());
#else
    timeval value{};
    value.tv_sec = static_cast<time_t>(timeout.count() / 1000);
    value.tv_usec = static_cast<suseconds_t>((timeout.count() % 1000) * 1000);
#endif
    return setsockopt(socket, SOL_SOCKET, option, reinterpret_cast<const char *>(&value), sizeof(value)) != socket_failure;
}

struct RequestError
{
    int status;
    const char *message;
};

bool token_character(unsigned char character)
{
    return (character >= 'A' && character <= 'Z') ||
           (character >= 'a' && character <= 'z') ||
           (character >= '0' && character <= '9') ||
           std::string_view("!#$%&'*+-.^`_|~").find(character) != std::string_view::npos;
}

void read_bytes(SocketHandle client, std::string &buffer, std::size_t remaining, Clock::time_point deadline)
{
    for (;;)
    {
        // 使用整条请求的截止时间，避免慢速客户端一直占用监听线程。
        const auto timeout = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
        if (timeout.count() <= 0)
            throw RequestError{408, "Request timed out"};
        if (!set_socket_timeout(client, SO_RCVTIMEO, timeout))
            throw AgentHubError("Cannot set HTTP receive timeout", last_socket_error());

        char bytes[4096];
        const int capacity = static_cast<int>(std::min(remaining, sizeof(bytes)));
        const int count = static_cast<int>(recv(client, bytes, capacity, 0));
        if (count > 0)
        {
            buffer.append(bytes, count);
            return;
        }
        if (count == 0)
            throw RequestError{400, "Incomplete request"};

        const int error = last_socket_error();
#ifdef _WIN32
        if (error == WSAEINTR)
            continue;
        if (error == WSAETIMEDOUT)
            throw RequestError{408, "Request timed out"};
#else
        if (error == EINTR)
            continue;
        if (error == EAGAIN || error == EWOULDBLOCK)
            throw RequestError{408, "Request timed out"};
#endif
        throw RequestError{400, "Incomplete request"};
    }
}

bool send_all(SocketHandle client, std::string_view data);

HttpRequest read_request(SocketHandle client)
{
    constexpr std::size_t max_header_size = 16 * 1024;
    constexpr std::size_t max_body_size = 64 * 1024;
    const auto deadline = Clock::now() + std::chrono::seconds{5};
    std::string buffer;
    auto header_end = std::string::npos;
    while ((header_end = buffer.find("\r\n\r\n")) == std::string::npos)
    {
        if (buffer.size() == max_header_size)
            throw RequestError{431, "Request headers are too large"};
        read_bytes(client, buffer, max_header_size - buffer.size(), deadline);
    }

    const std::string_view header{buffer.data(), header_end};
    const auto line_end = header.find("\r\n");
    const auto line = header.substr(0, line_end);
    const auto method_end = line.find(' ');
    if (method_end == std::string_view::npos)
        throw RequestError{400, "Invalid request line"};
    const auto target_end = line.find(' ', method_end + 1);
    if (target_end == std::string_view::npos)
        throw RequestError{400, "Invalid request line"};

    const auto method = line.substr(0, method_end);
    const auto target = line.substr(method_end + 1, target_end - method_end - 1);
    const auto version = line.substr(target_end + 1);
    if (method.empty() || !std::all_of(method.begin(), method.end(), token_character) ||
        target.empty() || std::any_of(target.begin(), target.end(), [](unsigned char value) { return value <= ' ' || value >= 127; }) ||
        (version != "HTTP/1.0" && version != "HTTP/1.1"))
        throw RequestError{400, "Invalid request line"};

    HttpRequest request;
    request.method = method;
    request.target = target;
    std::size_t body_length = 0;
    bool has_content_length = false;
    bool has_content_type = false;
    bool has_authorization = false;
    bool expect_continue = false;
    for (auto previous = line_end; previous != std::string_view::npos;)
    {
        const auto start = previous + 2;
        previous = header.find("\r\n", start);
        const auto field = header.substr(start, previous - start);
        const auto separator = field.find(':');
        const auto name = field.substr(0, separator);
        if (separator == std::string_view::npos || name.empty() || !std::all_of(name.begin(), name.end(), token_character))
            throw RequestError{400, "Invalid request header"};

        const auto raw_value = field.substr(separator + 1);
        if (std::any_of(raw_value.begin(), raw_value.end(), [](unsigned char value)
                        { return (value < ' ' && value != '\t') || value == 127; }))
            throw RequestError{400, "Invalid request header"};
        const auto value = agent_hub_tool::trim(raw_value, " \t");
        if (agent_hub_tool::ascii_iequals(name, "transfer-encoding"))
            throw RequestError{400, "Transfer-Encoding is not supported"};
        if (agent_hub_tool::ascii_iequals(name, "expect"))
        {
            if (expect_continue || version != "HTTP/1.1" || !agent_hub_tool::ascii_iequals(value, "100-continue"))
                throw RequestError{417, "Unsupported expectation"};
            expect_continue = true;
        }
        if (agent_hub_tool::ascii_iequals(name, "content-length"))
        {
            if (has_content_length || value.empty())
                throw RequestError{400, "Invalid Content-Length"};
            has_content_length = true;
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, body_length);
            if (parsed.ptr != end || parsed.ec == std::errc::invalid_argument)
                throw RequestError{400, "Invalid Content-Length"};
            if (parsed.ec == std::errc::result_out_of_range || body_length > max_body_size)
                throw RequestError{413, "Request body is too large"};
        }
        if (agent_hub_tool::ascii_iequals(name, "content-type"))
        {
            if (has_content_type)
                throw RequestError{400, "Duplicate Content-Type"};
            has_content_type = true;
            request.content_type = value;
        }
        if (agent_hub_tool::ascii_iequals(name, "authorization"))
        {
            if (has_authorization)
                throw RequestError{400, "Duplicate Authorization"};
            has_authorization = true;
            request.authorization = value;
        }
    }

    const auto body_start = header_end + 4;
    if (buffer.size() - body_start > body_length)
        throw RequestError{400, "Unexpected bytes after request body"};
    request.body = buffer.substr(body_start);
    if (expect_continue && request.body.size() < body_length && !send_all(client, "HTTP/1.1 100 Continue\r\n\r\n"))
        throw RequestError{400, "Client disconnected"};
    while (request.body.size() < body_length)
        read_bytes(client, request.body, body_length - request.body.size(), deadline);
    return request;
}

const char *reason_phrase(int status)
{
    switch (status)
    {
    case 200: return "OK";
    case 201: return "Created";
    case 202: return "Accepted";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 408: return "Request Timeout";
    case 411: return "Length Required";
    case 413: return "Content Too Large";
    case 415: return "Unsupported Media Type";
    case 417: return "Expectation Failed";
    case 422: return "Unprocessable Content";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 502: return "Bad Gateway";
    case 503: return "Service Unavailable";
    default: return "";
    }
}

bool send_all(SocketHandle client, std::string_view data)
{
    while (!data.empty())
    {
        const int available = static_cast<int>(std::min<std::size_t>(data.size(), 16 * 1024));
#ifdef _WIN32
        constexpr int flags = 0;
#else
        constexpr int flags = MSG_NOSIGNAL;
#endif
        const int count = static_cast<int>(send(client, data.data(), available, flags));
        if (count > 0)
        {
            data.remove_prefix(count);
            continue;
        }
        if (count == 0)
            return false;

        const int error = last_socket_error();
#ifdef _WIN32
        if (error != WSAEINTR)
            return false;
#else
        if (error != EINTR)
            return false;
#endif
    }
    return true;
}

void write_response(SocketHandle client, const HttpResponse &response, bool head_request)
{
    std::string header = "HTTP/1.1 " + std::to_string(response.status) + " " + reason_phrase(response.status) +
                         "\r\nContent-Type: application/json; charset=utf-8\r\nConnection: close\r\n";
    if (response.status != 204)
        header += "Content-Length: " + std::to_string(response.body.size()) + "\r\n";
    header += "\r\n";
    if (send_all(client, header) && !head_request && response.status != 204)
        send_all(client, response.body);
}

class DeferredResponses
{
public:
    ~DeferredResponses()
    {
        pending_.close();
        if (responder_.joinable())
            responder_.join();
    }

    // 只有 HTTP 接入线程投递。单个响应线程保留追加请求的先后顺序。
    bool enqueue(const std::shared_ptr<Socket> &client, HttpResponse response, bool head_request)
    {
        constexpr std::size_t max_outstanding = 32;
        if (outstanding_ >= max_outstanding)
            return false;

        try
        {
            if (!responder_.joinable())
                responder_ = std::thread(&DeferredResponses::run, this);
        }
        catch (...)
        {
            return false;
        }

        ++outstanding_;
        try
        {
            if (pending_.push({client, std::move(response), head_request}))
                return true;
        }
        catch (...)
        {
            // 未进入队列，尚未调用生成原生回执的操作。
        }
        --outstanding_;
        return false;
    }

private:
    struct PendingResponse
    {
        std::shared_ptr<Socket> client;
        HttpResponse response;
        bool head_request;
    };

    void run()
    {
        while (auto pending = pending_.pop())
        {
            auto &response = pending->response;
            try
            {
                try
                {
                    response.body = response.deferred_body();
                }
                catch (...)
                {
                    response = {500, R"({"error":"Internal server error"})"};
                }
                write_response(pending->client->get(), response, pending->head_request);
            }
            catch (...)
            {
                std::cerr << "Cannot send deferred HTTP response\n";
            }
            pending.reset();
            --outstanding_;
        }
    }

    ThreadQueue<PendingResponse> pending_;
    std::atomic<std::size_t> outstanding_{0};
    std::thread responder_;
};

void serve_connection(Socket &connection, const std::function<HttpResponse(const HttpRequest &)> &handler,
                      DeferredResponses &deferred)
{
    const auto client = connection.get();
    constexpr auto send_timeout = std::chrono::milliseconds{5000};
    if (!set_socket_timeout(client, SO_SNDTIMEO, send_timeout))
        return;

    HttpResponse response{};
    bool head_request = false;
    try
    {
        const auto request = read_request(client);
        head_request = request.method == "HEAD";
        response = handler(request);
    }
    catch (const RequestError &error)
    {
        response = {error.status, std::string("{\"error\":\"") + error.message + "\"}"};
    }
    catch (const std::exception &error)
    {
        std::cerr << "HTTP task request failed: " << error.what() << '\n';
        response = {500, "{\"error\":\"Internal server error\"}"};
    }
    catch (...)
    {
        response = {500, "{\"error\":\"Internal server error\"}"};
    }
    if (response.deferred_body)
    {
        std::shared_ptr<Socket> owner;
        try
        {
            owner = std::make_shared<Socket>(std::move(connection));
            if (deferred.enqueue(owner, std::move(response), head_request))
                return;
        }
        catch (...)
        {
            // 未移交连接时，接入线程仍能返回明确的未执行错误。
        }
        write_response(owner ? owner->get() : client, {503, R"({"error":"Deferred response unavailable"})"},
                       head_request);
        return;
    }
    write_response(client, response, head_request);
}
}

void serve_http(std::uint16_t port, const std::function<HttpResponse(const HttpRequest &)> &handler)
{
    const Winsock winsock;
    (void)winsock;
#ifdef _WIN32
    const Socket listener(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
#else
    const Socket listener(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP));
#endif
    if (listener.get() == invalid_socket)
        throw AgentHubError("Cannot create HTTP listener", last_socket_error());

#ifdef _WIN32
    const BOOL exclusive = TRUE;
    if (setsockopt(listener.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char *>(&exclusive), sizeof(exclusive)) == socket_failure)
        throw AgentHubError("Cannot configure HTTP listener", last_socket_error());
#else
    const int reuse = 1;
    if (setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) == socket_failure)
        throw AgentHubError("Cannot configure HTTP listener", last_socket_error());
#endif

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(listener.get(), reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == socket_failure)
        throw AgentHubError("Cannot bind HTTP listener to loopback", last_socket_error());
    if (listen(listener.get(), SOMAXCONN) == socket_failure)
        throw AgentHubError("Cannot listen for HTTP requests", last_socket_error());
    // 退出时先收尾延后回执，再销毁监听与 Winsock。调用方的 Coordinator 仍然存活。
    DeferredResponses deferred;
    std::cout << "HTTP listening on http://127.0.0.1:" << port << '\n' << std::flush;

    for (;;)
    {
#ifdef _WIN32
        Socket client(accept(listener.get(), nullptr, nullptr));
#else
        Socket client(accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC));
#endif
        if (client.get() == invalid_socket)
        {
            const int error = last_socket_error();
#ifdef _WIN32
            if (error == WSAECONNRESET || error == WSAECONNABORTED || error == WSAEINTR)
                continue;
#else
            if (error == ECONNRESET || error == ECONNABORTED || error == EINTR)
                continue;
#endif
            throw AgentHubError("Cannot accept HTTP connection", error);
        }
        serve_connection(client, handler, deferred);
    }
}
