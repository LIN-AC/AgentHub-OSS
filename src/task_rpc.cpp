#include "task_rpc.hpp"

#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <limits>
#include <utility>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include "cli_runtime.hpp"
#endif
#include "hub_authorization.hpp"
#include "sha256.hpp"
#include "task_coordinator.hpp"
#include "task_http_json.hpp"

namespace
{
using nlohmann::json;

json rpc_error(const json &id, int code, const char *message)
{
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

std::optional<int> parse_task_id(const json &params, std::size_t field_count = 1)
{
    if (!params.is_object() || params.size() != field_count)
        return std::nullopt;
    const auto number = params.find("task_id");
    if (number == params.end() || !number->is_number_integer())
        return std::nullopt;

    constexpr auto max_task_id = std::numeric_limits<int>::max();
    if (number->is_number_unsigned())
    {
        const auto value = number->get<std::uint64_t>();
        if (value == 0 || value > static_cast<std::uint64_t>(max_task_id))
            return std::nullopt;
        return static_cast<int>(value);
    }

    const auto value = number->get<std::int64_t>();
    if (value <= 0 || value > max_task_id)
        return std::nullopt;
    return static_cast<int>(value);
}

json summary_value(const std::optional<std::string> &summary)
{
    return summary ? json(replace_invalid_json_utf8(*summary)) : json(nullptr);
}

std::string_view settlement_name(TaskExecutionSettlement settlement)
{
    switch (settlement)
    {
    case TaskExecutionSettlement::SETTLED: return "settled";
    case TaskExecutionSettlement::UNSETTLED: return "unsettled";
    case TaskExecutionSettlement::UNKNOWN: return "unknown";
    case TaskExecutionSettlement::NO_EVIDENCE: return "no_evidence";
    }
    return "no_evidence";
}

json query_task(TaskCoordinator &coordinator, const json *params, const json &id)
{
    if (!params || !params->is_object())
        return rpc_error(id, -32602, "Invalid params");
    const auto option = params->find("include_execution");
    const bool has_option = option != params->end();
    if (has_option && !option->is_boolean())
        return rpc_error(id, -32602, "Invalid params");
    const auto task_id = parse_task_id(*params, has_option ? 2 : 1);
    if (!task_id)
        return rpc_error(id, -32602, "Invalid params");

    std::optional<TaskSummary> task;
    try
    {
        task = coordinator.query(*task_id, has_option && option->get<bool>());
    }
    catch (const std::exception &error)
    {
        std::cerr << "Cannot query RPC task: " << error.what() << '\n';
        return rpc_error(id, -32603, "Internal error");
    }
    catch (...)
    {
        return rpc_error(id, -32603, "Internal error");
    }

    if (!task)
        return rpc_error(id, -32004, "Task not found");

    json result = {
        {"task_id", task->task_id},
        {"status", std::string(task_status_name(task->status))},
        {"result_summary", summary_value(task->result_summary)},
        {"error_summary", summary_value(task->error_summary)},
        {"settlement_error", summary_value(task->settlement_error)}
    };
    if (task->execution)
    {
        const auto &execution = *task->execution;
        result["execution"] = {
            {"execution_id", task->execution_id && *task->execution_id > 0 ? json(*task->execution_id) : json(nullptr)},
            {"settlement", settlement_name(execution.settlement)},
            {"adapter_outcome", execution.adapter_succeeded ? json(*execution.adapter_succeeded ? "succeeded" : "failed")
                                                             : json(nullptr)},
            {"exit_code", nullptr}
        };
    }
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

std::string fingerprint_tasks(std::string_view raw_tasks)
{
    constexpr char hex[] = "0123456789abcdef";
    const auto digest = sha256(raw_tasks);
    std::string fingerprint;
    fingerprint.reserve(digest.size() * 2);
    for (const auto byte : digest)
    {
        fingerprint.push_back(hex[byte >> 4]);
        fingerprint.push_back(hex[byte & 0x0f]);
    }
    return fingerprint;
}

json submit_dag(TaskCoordinator &coordinator, std::int64_t principal_id, std::string_view params, const json &id)
{
    try
    {
        auto request = parse_dag_rpc_params(params);
        if (!request)
            return rpc_error(id, -32602, "Invalid params");

        if (request->probe_scope || request->idempotency_scope)
        {
            auto scope = coordinator.dag_idempotency_scope(principal_id);
            if (request->probe_scope)
                return {{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"idempotency_scope", std::move(scope)}}}};
            if (request->idempotency_scope != scope)
                return rpc_error(id, -32007, "DAG idempotency scope mismatch");
        }

        auto accepted = json::array();
        for (const auto &entry : request->tasks)
            accepted.push_back({{"key", entry.key}});

        std::optional<TaskBatchIdempotency> idempotency;
        if (request->idempotency_key)
            idempotency = TaskBatchIdempotency{principal_id, std::move(*request->idempotency_key),
                                               fingerprint_tasks(request->raw_tasks)};
        const auto result = coordinator.submit_batch(std::move(request->tasks), std::move(idempotency));
        if (result.status == TaskSubmitStatus::IDEMPOTENCY_CONFLICT)
            return rpc_error(id, -32006, "DAG idempotency key already used for a different tasks payload");
        if (result.status == TaskSubmitStatus::UNAVAILABLE)
            return rpc_error(id, -32603, "Internal error");
        if (result.status != TaskSubmitStatus::ACCEPTED)
            return rpc_error(id, -32602, "Invalid params");
        if (result.task_ids.size() != accepted.size())
            return rpc_error(id, -32603, "Internal error");

        for (std::size_t index = 0; index < accepted.size(); ++index)
            accepted[index]["task_id"] = result.task_ids[index];
        json receipt = {{"tasks", std::move(accepted)}};
        if (request->idempotency_key)
            receipt["replayed"] = result.replayed;
        return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(receipt)}};
    }
    catch (const std::exception &error)
    {
        std::cerr << "Cannot submit RPC task DAG: " << error.what() << '\n';
        return rpc_error(id, -32603, "Internal error");
    }
    catch (...)
    {
        return rpc_error(id, -32603, "Internal error");
    }
}

std::optional<json> dispatch_dag(TaskCoordinator &coordinator, const HubPrincipal &principal, const json *id,
                                 bool dag_submission_enabled, bool in_batch, std::string_view params)
{
    if (!id)
        return std::nullopt;
    if (principal.role != HubCaller::ADMINISTRATOR || !principal.principal_id)
        return rpc_error(*id, -32003, "SQLite administrator required");
    if (in_batch)
        return rpc_error(*id, -32600, "DAG submission requires a single request");
    if (!dag_submission_enabled)
        return rpc_error(*id, -32005, "DAG submission is disabled");
    if (params.empty())
        return rpc_error(*id, -32602, "Invalid params");
    return submit_dag(coordinator, *principal.principal_id, params, *id);
}

std::optional<json> dispatch_dag_envelope(TaskCoordinator &coordinator, const HubPrincipal &principal,
                                          const DagRpcEnvelope &envelope, bool dag_submission_enabled)
{
    const bool has_id = !envelope.id.empty();
    const auto id = has_id ? json::parse(envelope.id.begin(), envelope.id.end(), nullptr, false) : json(nullptr);
    if (id.is_discarded())
        return rpc_error(nullptr, -32700, "Parse error");
    const bool id_valid = id.is_string() || id.is_number() || id.is_null();
    if (!id_valid || !envelope.version_valid || envelope.duplicate_fields)
        return rpc_error(id_valid ? id : json(nullptr), -32600, "Invalid Request");
    return dispatch_dag(coordinator, principal, has_id ? &id : nullptr, dag_submission_enabled, false,
                        envelope.params);
}

#ifdef _WIN32
// DOM 会合并同名字段。只对通过权限检查的单条追加请求计数，查询和 DAG 的解析规则照旧。
int append_field_error(std::string_view body)
{
    std::size_t request_members = 0;
    std::size_t params_members = 0;
    bool in_params = false;
    const auto count_members = [&](int depth, json::parse_event_t event, const json &value) {
        if (event == json::parse_event_t::key)
        {
            if (depth == 1)
            {
                ++request_members;
                in_params = value == "params";
            }
            else if (depth == 2 && in_params)
                ++params_members;
        }
        return true;
    };
    const auto request = json::parse(body.begin(), body.end(), count_members, false);
    if (!request.is_object() || request_members != request.size())
        return -32600;
    const auto params = request.find("params");
    if (params != request.end() && params->is_object() && params_members != params->size())
        return -32602;
    return 0;
}

json append_reply(const BoundAppend &append, int task_id, const json &id)
{
    try
    {
        const auto outcome = append();
        if (!outcome)
            return rpc_error(id, -32004, "No active task");
        return {{"jsonrpc", "2.0"}, {"id", id}, {"result", {{"outcome", append_outcome_name(*outcome)}}}};
    }
    catch (...)
    {
        std::cerr << "Cannot append RPC task message for task " << task_id << '\n';
        return rpc_error(id, -32603, "Internal error");
    }
}

std::optional<json> dispatch_append(TaskCoordinator &coordinator, const HubPrincipal &principal, const json &request,
                                    const json &id, std::string_view body, std::function<std::string()> *deferred)
{
    if (principal.role != HubCaller::ADMINISTRATOR)
        return rpc_error(id, -32003, "Administrator required");
    if (!deferred)
        return rpc_error(id, -32600, "Message append requires a single request");
    const int field_error = append_field_error(body);
    if (field_error == -32600)
        return rpc_error(id, field_error, "Invalid Request");
    if (field_error == -32602)
        return rpc_error(id, field_error, "Invalid params");

    const auto params = request.find("params");
    const auto task_id = params == request.end() ? std::nullopt : parse_task_id(*params, 3);
    if (!task_id)
        return rpc_error(id, -32602, "Invalid params");
    const auto intent_value = params->find("intent");
    const auto message_value = params->find("message");
    if (intent_value == params->end() || !intent_value->is_string() || message_value == params->end() ||
        !message_value->is_string())
        return rpc_error(id, -32602, "Invalid params");
    const auto &message = message_value->get_ref<const std::string &>();
    if (message.find_first_not_of(" \t\r\n\f\v") == std::string::npos || message.find('\0') != std::string::npos)
        return rpc_error(id, -32602, "Invalid params");

    MessageIntent intent;
    if (*intent_value == "append_current_turn")
        intent = MessageIntent::AppendToCurrentTurn;
    else if (*intent_value == "queue_for_next_turn")
        intent = MessageIntent::QueueForNextTurn;
    else
        return rpc_error(id, -32602, "Invalid params");

    auto append = coordinator.bind_append_message(*task_id, message, intent);
    if (!append)
        return rpc_error(id, -32004, "No active task");

    // 延后的回执只持有已绑定的执行，task_id 只用于错误日志。
    *deferred = [append = std::move(append), task_id = *task_id, id = json(id)] {
        return append_reply(append, task_id, id).dump();
    };
    return std::nullopt;
}
#endif

std::optional<json> dispatch_request(TaskCoordinator &coordinator, const HubPrincipal &principal, const json &request,
                                     bool dag_submission_enabled, bool in_batch,
                                     [[maybe_unused]] std::string_view single_request_body = {},
                                     [[maybe_unused]] std::function<std::string()> *deferred = nullptr)
{
    if (!request.is_object())
        return rpc_error(nullptr, -32600, "Invalid Request");

    const auto end = request.end();
    const auto id = request.find("id");
    const bool has_id = id != end;
    const bool id_valid = has_id && (id->is_string() || id->is_number() || id->is_null());
    const json response_id = id_valid ? *id : json(nullptr);
    const auto version = request.find("jsonrpc");
    const auto method = request.find("method");
    if (version == end || *version != "2.0" || method == end || !method->is_string() ||
        (has_id && !id_valid))
        return rpc_error(response_id, -32600, "Invalid Request");

    if (*method == "task.submitDag")
        return dispatch_dag(coordinator, principal, has_id ? &response_id : nullptr, dag_submission_enabled,
                            in_batch, {});

    if (*method == "task.appendMessage")
    {
        if (!has_id)
            return std::nullopt;
#ifdef _WIN32
        return dispatch_append(coordinator, principal, request, response_id, single_request_body, deferred);
#else
        return rpc_error(response_id, -32601, "Method not found");
#endif
    }

    const auto params = request.find("params");
    if (params != end && !params->is_object() && !params->is_array())
        return rpc_error(response_id, -32600, "Invalid Request");

    // 完整信封通过校验后，无 id 才是通知。通知同样执行，只省略回执。
    json response;
    if (*method != "task.get" || (principal.role != HubCaller::ADMINISTRATOR && principal.role != HubCaller::TASK_READER))
        response = rpc_error(response_id, -32601, "Method not found");
    else
        response = query_task(coordinator, params == end ? nullptr : &*params, response_id);
    if (!has_id)
        return std::nullopt;
    return response;
}
}

TaskRpcResponse dispatch_task_rpc(TaskCoordinator &coordinator, const HubPrincipal &principal,
                                  std::string_view body, bool dag_submission_enabled)
{
    // 原始 NUL 不是 JSON 字符。解析器会把它当成输入结束，先拒绝截断的请求。
    if (body.find('\0') != std::string_view::npos)
        return {rpc_error(nullptr, -32700, "Parse error").dump()};

    // DAG 参数携带原始数值和重复性信息，只有原文路径能够提交。
    if (const auto envelope = inspect_dag_rpc_envelope(body))
    {
        const auto response = dispatch_dag_envelope(coordinator, principal, *envelope, dag_submission_enabled);
        if (!response)
            return {};
        return {response->dump()};
    }

    const auto request = json::parse(body.begin(), body.end(), nullptr, false);
    if (request.is_discarded())
        return {rpc_error(nullptr, -32700, "Parse error").dump()};
    if (!request.is_array())
    {
        TaskRpcResponse result;
        const auto response = dispatch_request(coordinator, principal, request, dag_submission_enabled, false, body,
                                               &result.deferred_body);
        if (response)
            result.body = response->dump();
        return result;
    }

    if (request.empty())
        return {rpc_error(nullptr, -32600, "Invalid Request").dump()};
    auto responses = json::array();
    for (const auto &entry : request)
    {
        auto response = dispatch_request(coordinator, principal, entry, dag_submission_enabled, true);
        if (response)
            responses.push_back(std::move(*response));
    }
    if (responses.empty())
        return {};
    return {responses.dump()};
}
