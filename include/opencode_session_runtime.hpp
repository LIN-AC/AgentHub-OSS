#ifndef OPENCODE_SESSION_RUNTIME_HPP
#define OPENCODE_SESSION_RUNTIME_HPP

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "cli_runtime.hpp"

/**
 * @brief OpenCode 原生会话运行时：启动本机服务、绑定一个原生 Session，append_message 走 inbox 队列。
 *
 * 约束：
 * 1. 只实现「排入下一轮」（prompt 的 delivery=queue）；原生 steer 投递不在本轮范围，「补充当前轮」保持关闭。
 * 2. prompt 入队即返回，回执里的 inbox 项 id 是受理证据；是否已执行由会话消息另行确认。
 * 3. 不批准任何权限请求：运行时不调用权限回复接口。
 * 4. 服务口令在本次启动时随机生成，只写入子进程环境和本对象的 HTTP 客户端，不落盘、不打印。
 * 5. 只服务本次 Runtime；析构时关闭连接并结束服务进程。
 */
class OpenCodeSessionRuntime : public CliRuntime
{
public:
    struct Options
    {
        std::filesystem::path executable;
        std::filesystem::path workspace;
        std::string model;
        std::string provider;
        std::uint16_t port{4096};
        std::chrono::milliseconds timeout{30000};
    };

    struct AssistantMessage
    {
        std::string id;
        std::string text;
        bool completed = false;
        std::string finish;
    };

    explicit OpenCodeSessionRuntime(Options options);
    ~OpenCodeSessionRuntime() override;

    AppendOutcome append_message(const std::string &body, MessageIntent intent) override;

    /** @brief 发送一条默认投递的消息启动一轮，返回 inbox 项 id。 */
    std::string start_turn(const std::string &prompt);

    /** @brief 等待当前会话空闲。空闲回执不代表模型成功，超时或异常响应抛出错误。 */
    void wait_for_idle(std::chrono::milliseconds timeout) const;

    /** @brief 空闲后确认 inbox 已清空，返回最近一次成功完成的助手文本。 */
    std::string result_summary() const;

    /** @brief 读取会话消息，用于确认在途状态和追加后的实际执行。 */
    std::vector<AssistantMessage> assistant_messages() const;

    /** @brief 读取尚未投递给 Agent 的 inbox 项 id。 */
    std::vector<std::string> queued_inbox_ids() const;

    std::uint32_t process_id() const;
    std::uint32_t server_process_id() const;
    std::string server_version() const;
    std::string session_id() const;
    std::string last_append_evidence() const;

private:
    struct State;
    std::unique_ptr<State> state_;
};

#endif
