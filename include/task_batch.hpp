#ifndef TASK_BATCH_HPP
#define TASK_BATCH_HPP

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "task.hpp"

/** @brief 单项任务和调用方声明的批内依赖。key 仅在本批内唯一。 */
struct TaskBatchEntry
{
    std::string key;
    Task task;
    std::vector<std::string> depends_on;
};

/** @brief 幂等键的作用域为当前任务库内的认证身份。摘要由提交协议生成。 */
struct TaskBatchIdempotency
{
    std::int64_t principal_id;
    std::string key;
    std::string fingerprint;
};

struct TaskBatchReceipt
{
    std::string fingerprint;
    std::vector<int> task_ids;
};

struct TaskBatchSubmitResult
{
    TaskSubmitStatus status;
    std::vector<int> task_ids{}; // 与批次输入的顺序一致。
    bool replayed = false;
};

using TaskBatchDependencies = std::vector<std::vector<std::size_t>>;

/** @brief 校验批内依赖，按输入顺序返回每项前置任务的位置，重复引用保留首次出现。 */
std::optional<TaskBatchDependencies> resolve_batch_dependencies(const std::vector<TaskBatchEntry> &entries);

#endif
