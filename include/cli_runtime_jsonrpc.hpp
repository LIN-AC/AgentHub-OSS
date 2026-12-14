#ifndef CLI_RUNTIME_JSONRPC_HPP
#define CLI_RUNTIME_JSONRPC_HPP

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "cli_runtime_process.hpp"

/**
 * @brief 行分隔 JSON-RPC 客户端（stdio）：发请求、按 id 等回执、转发通知、回应服务端请求。
 *
 * 约束：
 * 1. 服务端请求一律交给调用方提供的 responder，本类不批准任何权限请求；
 *    responder 返回空值时回 -32601 错误。
 * 2. 回执超时返回 Timeout、连接断开返回 Disconnected，调用方不得据此自动重发。
 * 3. 缺少 result、result 为 null、或同时带 result 和 error 的回执一律是 Malformed，
 *    调用方必须按送达未知处理，不得当成受理。
 * 4. 只服务本次 Runtime；析构时停止分发线程，迟到的回执直接丢弃。
 */
class CliRuntimeJsonRpc
{
public:
    enum class ReplyKind
    {
        Result,
        Error,
        Timeout,
        Disconnected,
        Malformed,
    };

    struct Reply
    {
        ReplyKind kind = ReplyKind::Timeout;
        nlohmann::json payload;
    };

    using NotificationHandler = std::function<void(const nlohmann::json &)>;
    using ServerRequestResponder = std::function<std::optional<nlohmann::json>(
        const std::string &method, const nlohmann::json &params)>;

    CliRuntimeJsonRpc(CliRuntimeProcess &process, NotificationHandler on_notification,
                      ServerRequestResponder responder);
    ~CliRuntimeJsonRpc();

    CliRuntimeJsonRpc(const CliRuntimeJsonRpc &) = delete;
    CliRuntimeJsonRpc &operator=(const CliRuntimeJsonRpc &) = delete;

    /** @brief 发送一次请求并等待回执；写入失败按 Disconnected 返回。 */
    Reply request(const std::string &method, const nlohmann::json &params,
                  std::chrono::milliseconds timeout);

    /**
     * @brief 只发送请求并返回 id，不等待回执。写入失败抛出 AgentHubError。
     *        用于协议本身没有受理回执、结果在整轮结束才返回的调用。
     */
    std::int64_t send_request(const std::string &method, const nlohmann::json &params);

    /** @brief 取走已到达的回执；尚未到达返回空值，连接已断返回 Disconnected。 */
    std::optional<Reply> take_reply(std::int64_t id);

    /** @brief 发送一条通知，不等待回执。 */
    void notify(const std::string &method, const nlohmann::json &params);

    bool connected() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

#endif
