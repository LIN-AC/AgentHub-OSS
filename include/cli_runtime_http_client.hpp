#ifndef CLI_RUNTIME_HTTP_CLIENT_HPP
#define CLI_RUNTIME_HTTP_CLIENT_HPP

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

/**
 * @brief 面向本机回环服务的最小 HTTP/1.1 客户端：单次请求、连接即关、不重试。
 *
 * 约束：
 * 1. 只用于本次 Runtime 启动的本机服务；不缓存连接，不自动重试，不跟随重定向。
 * 2. 每次持证连接之前都重新确认该回环端口的监听进程仍是 expected_process_id；
 *    连接建立之后、发出凭证之前，再确认这条连接的对端进程仍是 expected_process_id。
 *    任一不符都在发出凭证之前失败。
 * 3. 传输失败或响应不完整抛出 AgentHubError，由调用方按送达未知处理。
 * 4. 平台套接字只存在于实现文件；析构时关闭套接字并释放 Winsock 引用。
 */
class CliRuntimeHttpClient
{
public:
    struct Response
    {
        int status = 0;
        std::string body;
    };

    CliRuntimeHttpClient(std::string host, std::uint16_t port, std::string basic_credentials,
                         std::uint32_t expected_process_id, std::chrono::milliseconds timeout);
    ~CliRuntimeHttpClient();

    CliRuntimeHttpClient(const CliRuntimeHttpClient &) = delete;
    CliRuntimeHttpClient &operator=(const CliRuntimeHttpClient &) = delete;

    /** @brief 发送一次请求并读取完整响应；body 为空时不带请求体。 */
    Response request(const std::string &method, const std::string &path, const std::string &body);

private:
    struct State;
    std::unique_ptr<State> state_;
};

/**
 * @brief 确认指定回环端口的监听进程就是本次启动的子进程。
 *        用于在发送凭证之前确认对端是预期的本机服务，而不是别的进程或别的主机。
 */
bool loopback_listener_belongs_to(std::uint16_t port, std::uint32_t process_id);

#endif
