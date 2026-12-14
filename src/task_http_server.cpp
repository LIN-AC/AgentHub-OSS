#include "task_http_server.hpp"

#include <iostream>
#include <string_view>
#include <utility>

#include "agent_hub_tool.hpp"
#include "http_server.hpp"
#include "hub_authorization.hpp"
#include "task_http_json.hpp"
#include "task_coordinator.hpp"
#include "task_rpc.hpp"

namespace
{
bool is_json(std::string_view value)
{
    const auto media_type = value.substr(0, value.find(';'));
    return agent_hub_tool::ascii_iequals(agent_hub_tool::trim(media_type, " \t"), "application/json");
}

HttpResponse submit_task(TaskCoordinator &coordinator, std::string_view body)
{
    auto task = parse_task_json(body);
    if (!task)
        return {400, R"({"error":"Invalid task JSON or fields"})"};

    const auto result = coordinator.submit(std::move(*task));
    switch (result.status)
    {
    case TaskSubmitStatus::ACCEPTED:
        return {202, "{\"task_id\":" + std::to_string(result.task_id) + ",\"status\":\"PENDING\"}"};
    case TaskSubmitStatus::INVALID_TASK:
        return {400, R"({"error":"Invalid task JSON or fields"})"};
    case TaskSubmitStatus::AGENT_UNAVAILABLE:
        return {422, R"({"error":"Assigned Agent is unavailable"})"};
    case TaskSubmitStatus::PARENT_NOT_FOUND:
        return {422, R"({"error":"Parent task does not exist"})"};
    case TaskSubmitStatus::SESSION_MISMATCH:
        return {422, R"({"error":"Session does not belong to the assigned Agent"})"};
    case TaskSubmitStatus::SESSION_UNSUPPORTED:
        return {422, R"({"error":"CLI Runtime tasks require a new session"})"};
    case TaskSubmitStatus::UNAVAILABLE:
        return {500, R"({"error":"Task could not be saved"})"};
    }
    return {500, R"({"error":"Task could not be saved"})"};
}

std::string summary_json(const std::optional<std::string> &summary)
{
    return summary ? quote_json_string(*summary) : "null";
}

HttpResponse query_task(TaskCoordinator &coordinator, int task_id)
{
    try
    {
        const auto task = coordinator.query(task_id);
        if (!task)
            return {404, R"({"error":"Task not found"})"};

        return {200, "{\"task_id\":" + std::to_string(task->task_id) +
                     ",\"status\":" + quote_json_string(task_status_name(task->status)) +
                     ",\"result_summary\":" + summary_json(task->result_summary) +
                     ",\"error_summary\":" + summary_json(task->error_summary) +
                     ",\"settlement_error\":" + summary_json(task->settlement_error) + "}"};
    }
    catch (const std::exception &error)
    {
        std::cerr << "Cannot query HTTP task: " << error.what() << '\n';
        return {500, R"({"error":"Task could not be read"})"};
    }
}
}

void run_task_http_server(const std::filesystem::path &database, std::uint16_t port,
                          const HubAuthorization &authorization, std::size_t worker_count, bool dag_submission_enabled)
{
    TaskCoordinator coordinator(database, worker_count);
    serve_http(port, [&](const HttpRequest &request) -> HttpResponse {
        constexpr std::string_view task_prefix = "/tasks/";
        const std::string_view target = request.target;
        if (target != "/rpc" && target != "/tasks" && target.substr(0, task_prefix.size()) != task_prefix)
            return {404, R"({"error":"Unknown endpoint"})"};
        const auto principal = authorization.authenticate(request.authorization);
        if (!principal)
            return {401, R"({"error":"Invalid bearer token"})"};

        if (target == "/rpc")
        {
            if (request.method != "POST")
                return {405, R"({"error":"Use POST /rpc"})"};
            auto response = dispatch_task_rpc(coordinator, *principal, request.body, dag_submission_enabled);
            if (response.deferred_body)
                return {200, {}, std::move(response.deferred_body)};
            if (!response.body)
                return {204, {}};
            return {200, std::move(*response.body)};
        }

        if (principal->role != HubCaller::ADMINISTRATOR)
            return {403, R"({"error":"Administrator token required"})"};

        if (target == "/tasks")
        {
            if (request.method != "POST")
                return {405, R"({"error":"Use POST /tasks"})"};
            if (!is_json(request.content_type))
                return {415, R"({"error":"Use application/json"})"};
            return submit_task(coordinator, request.body);
        }

        const auto id = target.substr(task_prefix.size());
        const auto task_id = agent_hub_tool::parse_integer<int>(id);
        if (!task_id || *task_id <= 0)
            return {404, R"({"error":"Unknown task"})"};
        if (request.method != "GET")
            return {405, R"({"error":"Use GET /tasks/{task_id}"})"};
        return query_task(coordinator, *task_id);
    });
}

