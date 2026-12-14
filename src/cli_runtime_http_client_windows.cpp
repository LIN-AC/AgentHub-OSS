#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>

#include <iphlpapi.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "agent_hub_error.hpp"
#include "agent_hub_tool.hpp"
#include "cli_runtime_http_client.hpp"

namespace
{
using SocketHandle = SOCKET;
constexpr SocketHandle invalid_socket = INVALID_SOCKET;

struct CloseSocketOnExit
{
    void operator()(SocketHandle socket) const
    {
        if (socket != invalid_socket)
            closesocket(socket);
    }
};

class OwnedSocket
{
public:
    explicit OwnedSocket(SocketHandle socket) : socket_(socket)
    {
    }

    ~OwnedSocket()
    {
        if (socket_ != invalid_socket)
            closesocket(socket_);
    }

    OwnedSocket(const OwnedSocket &) = delete;
    OwnedSocket &operator=(const OwnedSocket &) = delete;

    SocketHandle get() const
    {
        return socket_;
    }

private:
    SocketHandle socket_;
};

int last_socket_error()
{
    return WSAGetLastError();
}

std::string header_value(std::string_view head, std::string_view name)
{
    std::size_t offset = 0;
    while (offset < head.size())
    {
        const auto line_end = head.find("\r\n", offset);
        const auto line = head.substr(offset, line_end == std::string_view::npos ? std::string_view::npos
                                                                                : line_end - offset);
        offset = line_end == std::string_view::npos ? head.size() : line_end + 2;
        const auto separator = line.find(':');
        if (separator == std::string_view::npos)
            continue;
        const auto key = agent_hub_tool::trim(line.substr(0, separator));
        if (!agent_hub_tool::ascii_iequals(key, name))
            continue;
        return std::string(agent_hub_tool::trim(line.substr(separator + 1)));
    }
    return {};
}

bool parse_chunked(const std::string &buffer, std::size_t start, std::string &body)
{
    std::size_t offset = start;
    for (;;)
    {
        const auto line_end = buffer.find("\r\n", offset);
        if (line_end == std::string::npos)
            return false;
        const auto size = std::strtoul(buffer.c_str() + offset, nullptr, 16);
        offset = line_end + 2;
        if (size == 0)
            return true;
        if (buffer.size() < offset + size + 2)
            return false;
        body.append(buffer, offset, size);
        offset += size + 2;
    }
}

bool try_parse(const std::string &buffer, int &status, std::string &body)
{
    const auto header_end = buffer.find("\r\n\r\n");
    if (header_end == std::string::npos)
        return false;

    const std::string_view head(buffer.data(), header_end);
    const auto first_line_end = head.find("\r\n");
    const auto status_line = head.substr(0, first_line_end == std::string_view::npos ? head.size()
                                                                                     : first_line_end);
    const auto first_space = status_line.find(' ');
    if (first_space == std::string_view::npos)
        return false;
    const auto second_space = status_line.find(' ', first_space + 1);
    const auto code = status_line.substr(first_space + 1, second_space == std::string_view::npos
                                                                 ? std::string_view::npos
                                                                 : second_space - first_space - 1);
    status = std::atoi(std::string(code).c_str());

    const auto body_start = header_end + 4;
    const auto transfer = header_value(head, "transfer-encoding");
    if (agent_hub_tool::ascii_iequals(agent_hub_tool::trim(transfer), "chunked"))
    {
        std::string decoded;
        if (!parse_chunked(buffer, body_start, decoded))
            return false;
        body = std::move(decoded);
        return true;
    }

    const auto length_text = header_value(head, "content-length");
    if (length_text.empty())
    {
        // 没有长度也没有分块时，以连接关闭为报文边界。
        body = buffer.substr(body_start);
        return true;
    }

    const auto length = static_cast<std::size_t>(std::strtoull(length_text.c_str(), nullptr, 10));
    if (buffer.size() < body_start + length)
        return false;
    body = buffer.substr(body_start, length);
    return true;
}

void send_all(SocketHandle socket, const std::string &text)
{
    for (std::size_t offset = 0; offset < text.size();)
    {
        const int sent = ::send(socket, text.data() + offset,
                                static_cast<int>(text.size() - offset), 0);
        if (sent <= 0)
            throw AgentHubError("Cannot write runtime HTTP request", last_socket_error());
        offset += static_cast<std::size_t>(sent);
    }
}
}

struct CliRuntimeHttpClient::State
{
    State(std::string host_in, std::uint16_t port_in, std::string credentials_in,
          std::uint32_t expected_process_id_in, std::chrono::milliseconds timeout_in)
        : host(std::move(host_in)), port(port_in), credentials(std::move(credentials_in)),
          expected_process_id(expected_process_id_in), timeout(timeout_in)
    {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
            throw AgentHubError("Cannot start Winsock for runtime HTTP client");
        started = true;
    }

    ~State()
    {
        if (started)
            WSACleanup();
    }

    std::string host;
    std::uint16_t port;
    std::string credentials;
    std::uint32_t expected_process_id;
    std::chrono::milliseconds timeout;
    bool started = false;
};

CliRuntimeHttpClient::CliRuntimeHttpClient(std::string host, std::uint16_t port,
                                           std::string basic_credentials,
                                           std::uint32_t expected_process_id,
                                           std::chrono::milliseconds timeout)
    : state_(std::make_unique<State>(std::move(host), port, std::move(basic_credentials),
                                     expected_process_id, timeout))
{
}

CliRuntimeHttpClient::~CliRuntimeHttpClient() = default;

bool loopback_listener_belongs_to(std::uint16_t port, std::uint32_t process_id)
{
    DWORD size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    if (size == 0)
        return false;

    std::vector<unsigned char> buffer(size);
    auto *table = reinterpret_cast<MIB_TCPTABLE_OWNER_PID *>(buffer.data());
    DWORD actual = size;
    if (GetExtendedTcpTable(table, &actual, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) != NO_ERROR)
        return false;

    const auto loopback = htonl(INADDR_LOOPBACK);
    for (DWORD index = 0; index < table->dwNumEntries; ++index)
    {
        const auto &row = table->table[index];
        if (ntohs(static_cast<u_short>(row.dwLocalPort)) != static_cast<DWORD>(port))
            continue;
        if (row.dwLocalAddr != loopback)
            continue;
        if (row.dwOwningPid == process_id)
            return true;
    }
    return false;
}

bool established_peer_belongs_to(SocketHandle socket, std::uint16_t server_port,
                                 std::uint32_t process_id)
{
    sockaddr_in local{};
    int length = sizeof(local);
    if (getsockname(socket, reinterpret_cast<sockaddr *>(&local), &length) != 0)
        return false;
    const auto client_port = ntohs(local.sin_port);

    DWORD size = 0;
    GetExtendedTcpTable(nullptr, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0);
    if (size == 0)
        return false;

    std::vector<unsigned char> buffer(size);
    auto *table = reinterpret_cast<MIB_TCPTABLE_OWNER_PID *>(buffer.data());
    DWORD actual = size;
    if (GetExtendedTcpTable(table, &actual, FALSE, AF_INET, TCP_TABLE_OWNER_PID_CONNECTIONS, 0) != NO_ERROR)
        return false;

    const auto loopback = htonl(INADDR_LOOPBACK);
    for (DWORD index = 0; index < table->dwNumEntries; ++index)
    {
        const auto &row = table->table[index];
        if (row.dwLocalAddr != loopback || row.dwRemoteAddr != loopback)
            continue;
        if (ntohs(static_cast<u_short>(row.dwLocalPort)) != static_cast<DWORD>(server_port))
            continue;
        if (ntohs(static_cast<u_short>(row.dwRemotePort)) != static_cast<DWORD>(client_port))
            continue;
        return row.dwOwningPid == process_id;
    }
    return false;
}

CliRuntimeHttpClient::Response CliRuntimeHttpClient::request(const std::string &method,
                                                            const std::string &path,
                                                            const std::string &body)
{
    State &state = *state_;
    // 每次持证连接之前重新核验归属：端口被别的进程接管时，凭证不能发出去。
    if (!loopback_listener_belongs_to(state.port, state.expected_process_id))
        throw AgentHubError("Runtime HTTP service port is not owned by the started process");

    const OwnedSocket socket(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (socket.get() == invalid_socket)
        throw AgentHubError("Cannot create runtime HTTP socket", last_socket_error());

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(state.port);
    if (inet_pton(AF_INET, state.host.c_str(), &address.sin_addr) != 1)
        throw AgentHubError("Cannot parse runtime HTTP host");

    u_long non_blocking = 1;
    ioctlsocket(socket.get(), FIONBIO, &non_blocking);
    if (::connect(socket.get(), reinterpret_cast<sockaddr *>(&address), sizeof(address)) == SOCKET_ERROR)
    {
        const int error = last_socket_error();
        if (error != WSAEWOULDBLOCK)
            throw AgentHubError("Cannot connect to runtime HTTP service", error);

        fd_set writable;
        FD_ZERO(&writable);
        FD_SET(socket.get(), &writable);
        timeval wait{};
        wait.tv_sec = static_cast<long>(state.timeout.count() / 1000);
        wait.tv_usec = static_cast<long>((state.timeout.count() % 1000) * 1000);
        if (select(0, nullptr, &writable, nullptr, &wait) <= 0)
            throw AgentHubError("Connecting to runtime HTTP service timed out");

        int socket_error = 0;
        int length = sizeof(socket_error);
        getsockopt(socket.get(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&socket_error), &length);
        if (socket_error != 0)
            throw AgentHubError("Cannot connect to runtime HTTP service", socket_error);
    }

    // 连接已经建立：发出凭证之前还要确认这条连接的对端就是本次启动的进程。
    if (!established_peer_belongs_to(socket.get(), state.port, state.expected_process_id))
        throw AgentHubError("Runtime HTTP connection peer is not the started process");

    u_long blocking = 0;
    ioctlsocket(socket.get(), FIONBIO, &blocking);
    const DWORD timeout_ms = static_cast<DWORD>(state.timeout.count());
    setsockopt(socket.get(), SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&timeout_ms),
               sizeof(timeout_ms));
    setsockopt(socket.get(), SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&timeout_ms),
               sizeof(timeout_ms));

    std::string request = method + " " + path + " HTTP/1.1\r\n";
    request += "Host: " + state.host + ":" + std::to_string(state.port) + "\r\n";
    request += "Authorization: Basic " + state.credentials + "\r\n";
    request += "Accept: application/json\r\n";
    if (!body.empty())
    {
        request += "Content-Type: application/json\r\n";
        request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    }
    request += "Connection: close\r\n\r\n";
    request += body;
    send_all(socket.get(), request);

    std::string buffer;
    int status = 0;
    std::string response_body;
    char chunk[4096];
    for (;;)
    {
        if (try_parse(buffer, status, response_body))
            break;
        const int received = ::recv(socket.get(), chunk, sizeof(chunk), 0);
        if (received == 0)
            break;
        if (received < 0)
            throw AgentHubError("Cannot read runtime HTTP response", last_socket_error());
        buffer.append(chunk, static_cast<std::size_t>(received));
    }

    if (!try_parse(buffer, status, response_body))
        throw AgentHubError("Runtime HTTP response is incomplete");
    return Response{status, std::move(response_body)};
}
