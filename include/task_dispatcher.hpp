#ifndef TASK_DISPATCHER_HPP
#define TASK_DISPATCHER_HPP

#include <optional>

#include "agent_repository.hpp"
#include "agent_session_repository.hpp"
#include "task_repository.hpp"

/**
 * @brief 单线程分发 TaskRepository 提供的队列。从只读仓库加载 Agent，调用失败记录由分发层的 Agent 对象维护。
 *        每轮处理开始时已有的任务，失败任务移到队尾。平台进程成功退出后写 FINISHED。
 *        绑定会话的任务，同样等待本次调用和写回结束后才处理下一项。
 */
class TaskDispatcher
{
public:
    TaskDispatcher(Sqlite &sqlite, const AgentRepository &agents, TaskRepository &tasks);

    /** @brief 队列中的任务全部完成时返回 true，存在未完成任务或写回错误时返回 false。 */
    bool dispatch_pending();

private:
    /** @brief 同步处理已落库的任务一次，保持分发队列原样。返回任务状态是否已写回。 */
    bool dispatch_task(Task &task);
    bool fail_task(Task &task, const std::string &reason);

    Sqlite &sqlite_;
    TaskRepository &task_repository_;
    std::unordered_map<int, Agent> agents_;
    std::optional<AgentSessionRepository> session_repository_;
};

#endif
