#ifndef TASK_RPC_HPP
#define TASK_RPC_HPP

#include <functional>
#include <optional>
#include <string>
#include <string_view>

class TaskCoordinator;
struct HubPrincipal;

struct TaskRpcResponse
{
    std::optional<std::string> body;
    std::function<std::string()> deferred_body{};
};

/** @brief 处理已通过鉴权的 JSON-RPC 请求。仅追加的原生回执需要延后等待。 */
TaskRpcResponse dispatch_task_rpc(TaskCoordinator &coordinator, const HubPrincipal &principal,
                                  std::string_view body, bool dag_submission_enabled);

#endif
