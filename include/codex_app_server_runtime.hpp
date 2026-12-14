#ifndef CODEX_APP_SERVER_RUNTIME_HPP
#define CODEX_APP_SERVER_RUNTIME_HPP

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

#include "cli_runtime.hpp"

/**
 * @brief Codex app-server 运行时：绑定一个原生 Thread，append_message 走 turn/steer。
 *
 * 约束：
 * 1. 只实现「补充当前轮」（turn/steer）；app-server 上没有已验证的入队方法，「排入下一轮」保持关闭。
 * 2. expectedTurnId 由本对象跟踪，是否受理由 CLI 判定；轮次不匹配或没有活动轮是 CLI 的明确拒绝。
 * 3. 不批准任何审批请求：命令与文件改动一律 decline，其余服务端请求回错误。
 * 4. 只服务本次 Runtime；析构时先停分发线程，再关闭管道并结束进程。
 */
class CodexAppServerRuntime : public CliRuntime
{
public:
    struct Options
    {
        std::filesystem::path executable;
        std::filesystem::path workspace;
        std::string model;
        std::string sandbox{"read-only"};
        std::string approval_policy{"never"};
        std::chrono::milliseconds timeout{30000};
    };

    explicit CodexAppServerRuntime(Options options);
    ~CodexAppServerRuntime() override;

    AppendOutcome append_message(const std::string &body, MessageIntent intent) override;

    /** @brief 启动一轮并返回 CLI 受理的 turn id；回执缺失或被拒绝时抛出 AgentHubError。 */
    std::string start_turn(const std::string &prompt);

    /** @brief 等待当前轮出现可见输出，用于确认追加发生在轮次执行中。 */
    bool wait_for_agent_output(std::chrono::milliseconds timeout) const;

    /** @brief 等待当前轮结束，用于取证追加后的实际执行。 */
    bool wait_for_turn_completion(std::chrono::milliseconds timeout) const;
    /** @brief 最近一次 start_turn 的原生终态为 completed 且无错误。 */
    bool turn_succeeded() const;

    std::uint32_t process_id() const;
    std::string server_version() const;
    std::string thread_id() const;
    std::string active_turn_id() const;
    std::string agent_text() const;
    std::size_t turn_started_count() const;
    std::size_t turn_completed_count() const;
    std::string last_append_evidence() const;

    /** @brief 最近一次结束轮次的错误原文，没有错误时为空。 */
    std::string last_turn_error() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

#endif
