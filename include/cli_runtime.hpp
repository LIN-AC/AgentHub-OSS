#ifndef CLI_RUNTIME_HPP
#define CLI_RUNTIME_HPP

#include <functional>
#include <optional>
#include <string>

/**
 * @brief 独立的 CLI Runtime 消息追加接口。
 *
 * 调用方只提供消息正文和意图；进程 PID、原生 Session / Thread / Turn ID、通信和响应解析由各平台 Adapter 管理。
 *
 * 约束：
 * 1. 受理不等于已执行，Accepted 只表示 CLI 已受理这条消息。
 * 2. 超时、连接中断或回执无法解析一律是 DeliveryUnknown，调用方不得据此自动重发。
 * 3. 未验证的能力保持关闭，不得把「补充当前轮」降级成「排入下一轮」。
 * 4. 每次调用只发送一次，不缓存、不排队、不常驻。
 */
enum class MessageIntent
{
    AppendToCurrentTurn,
    QueueForNextTurn,
};

enum class AppendOutcome
{
    Accepted,
    Unsupported,
    Rejected,
    DeliveryUnknown,
};

/** @brief 已绑定到本次执行的追加操作。入口撤下后调用返回空值，不重投到其他执行。 */
using BoundAppend = std::function<std::optional<AppendOutcome>()>;

class CliRuntime
{
public:
    virtual ~CliRuntime() = default;

    /** @brief 向已绑定的活跃 Runtime 追加一条消息，只发送一次。 */
    virtual AppendOutcome append_message(const std::string &body, MessageIntent intent) = 0;
};

/** @brief 意图的稳定名称，供验收记录使用。 */
const char *message_intent_name(MessageIntent intent);

/** @brief 结果的稳定名称，供验收记录使用。 */
const char *append_outcome_name(AppendOutcome outcome);

#endif
