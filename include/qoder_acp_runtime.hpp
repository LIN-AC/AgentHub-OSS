#ifndef QODER_ACP_RUNTIME_HPP
#define QODER_ACP_RUNTIME_HPP

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

#include "cli_runtime.hpp"

/**
 * @brief Qoder CLI CN 的 ACP 运行时：握手、绑定原生 Session 并启动轮次。
 *
 * 约束：
 * 1. append_message 恒为 Unsupported，且不发送任何字节。实测（CLI 1.1.104、protocolVersion 1）表明：
 *    在一轮执行中再发 session/prompt 会中断当前轮并另起一轮，既不是「补充当前轮」，
 *    也不是不干扰当前轮的「排入下一轮」；ACP 方法表里没有别的入队方法。两种意图都保持关闭。
 * 2. 不批准任何权限请求：session/request_permission 一律回 cancelled，其余服务端请求回错误。
 * 3. 只服务本次 Runtime；析构时先停分发线程，再关闭管道并结束进程。
 */
class QoderAcpRuntime : public CliRuntime
{
public:
    struct Options
    {
        std::filesystem::path executable;
        std::filesystem::path workspace;
        std::string model;
        std::chrono::milliseconds timeout{30000};
    };

    explicit QoderAcpRuntime(Options options);
    ~QoderAcpRuntime() override;

    AppendOutcome append_message(const std::string &body, MessageIntent intent) override;

    /** @brief 发送 session/prompt 并等待首个输出块，返回绑定的 session id。 */
    std::string start_turn(const std::string &prompt);

    bool wait_for_agent_output(std::chrono::milliseconds timeout) const;

    /** @brief 取走首轮结果并返回 stopReason；结果尚未返回时返回空串。 */
    std::string take_turn_result();

    std::uint32_t process_id() const;
    std::string agent_version() const;
    std::string session_id() const;
    std::string agent_text() const;
    bool declared_prompt_queueing() const;
    std::string last_append_evidence() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

#endif
