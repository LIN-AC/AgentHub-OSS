#include "task_http_server.hpp"

#include <iostream>
#include <string_view>
#include <utility>

#include "agent_hub_tool.hpp"
#include "http_server.hpp"
#include "task_http_json.hpp"
#include "task_reactor.hpp"

namespace
{
bool is_json(std::string_view value)
{
    const auto media_type = value.substr(0, value.find(';'));
    return agent_hub_tool::ascii_iequals(agent_hub_tool::trim(media_type, " \t"), "application/json");
}

HttpResponse submit_task(TaskReactor &reactor, std::string_view body)
{
    auto task = parse_task_json(body);
    if (!task)
        return {400, R"({"error":"Invalid task JSON or fields"})"};

    const auto result = reactor.submit(std::move(*task));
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
    case TaskSubmitStatus::UNAVAILABLE:
        return {500, R"({"error":"Task could not be saved"})"};
    }
    return {500, R"({"error":"Task could not be saved"})"};
}

std::string_view status_name(TaskStatus status)
{
    switch (status)
    {
    case TaskStatus::PENDING: return "PENDING";
    case TaskStatus::RUNNING: return "RUNNING";
    case TaskStatus::FINISHED: return "FINISHED";
    case TaskStatus::FAILED: return "FAILED";
    }
    return "UNKNOWN";
}

std::string summary_json(const std::optional<std::string> &summary)
{
    return summary ? quote_json_string(*summary) : "null";
}

HttpResponse query_task(TaskReactor &reactor, int task_id)
{
    try
    {
        const auto task = reactor.query(task_id);
        if (!task)
            return {404, R"({"error":"Task not found"})"};

        return {200, "{\"task_id\":" + std::to_string(task->task_id) +
                     ",\"status\":" + quote_json_string(status_name(task->status)) +
                     ",\"result_summary\":" + summary_json(task->result_summary) +
                     ",\"error_summary\":" + summary_json(task->error_summary) + "}"};
    }
    catch (const std::exception &error)
    {
        std::cerr << "Cannot query HTTP task: " << error.what() << '\n';
        return {500, R"({"error":"Task could not be read"})"};
    }
}
}

void run_task_http_server(const std::filesystem::path &database, std::uint16_t port,
                          const std::string &token, std::size_t worker_count)
{
    TaskReactor reactor(database, worker_count);
    const std::string authorization = "Bearer " + token;
    serve_http(port, [&](const HttpRequest &request) -> HttpResponse {
        constexpr std::string_view task_prefix = "/tasks/";
        const std::string_view target = request.target;
        if (target != "/tasks" && target.substr(0, task_prefix.size()) != task_prefix)
            return {404, R"({"error":"Unknown endpoint"})"};
        if (request.authorization != authorization)
            return {401, R"({"error":"Invalid bearer token"})"};

        if (target == "/tasks")
        {
            if (request.method != "POST")
                return {405, R"({"error":"Use POST /tasks"})"};
            if (!is_json(request.content_type))
                return {415, R"({"error":"Use application/json"})"};
            return submit_task(reactor, request.body);
        }

        const auto id = target.substr(task_prefix.size());
        const auto task_id = agent_hub_tool::parse_integer<int>(id);
        if (!task_id || *task_id <= 0)
            return {404, R"({"error":"Unknown task"})"};
        if (request.method != "GET")
            return {405, R"({"error":"Use GET /tasks/{task_id}"})"};
        return query_task(reactor, *task_id);
    });
}

