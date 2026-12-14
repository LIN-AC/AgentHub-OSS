#ifndef TASK_HTTP_JSON_HPP
#define TASK_HTTP_JSON_HPP

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "task.hpp"
#include "task_batch.hpp"

// HTTP 任务字段解析和 JSON 字符串编码。
std::optional<Task> parse_task_json(std::string_view body);

/** @brief 单条 DAG 写请求的信封。参数和 ID 保留为指向请求正文的原始 JSON。 */
struct DagRpcEnvelope
{
    std::string_view id;
    std::string_view params;
    bool version_valid = false;
    bool duplicate_fields = false;
};

struct DagRpcParams
{
    std::vector<TaskBatchEntry> tasks;
    std::string_view raw_tasks;
    std::optional<std::string> idempotency_key;
    std::optional<std::string> idempotency_scope;
    bool probe_scope = false;
};

std::optional<DagRpcEnvelope> inspect_dag_rpc_envelope(std::string_view body);
std::optional<DagRpcParams> parse_dag_rpc_params(std::string_view params);

std::string quote_json_string(std::string_view text);
std::string_view task_status_name(TaskStatus status);
/** @brief 沿用任务 GET 的规则，逐字节替换无效 UTF-8，保留摘要内容的旧接口语义。 */
std::string replace_invalid_json_utf8(std::string_view text);

#endif
