#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "agent_hub_tool.hpp"
#include "agent_hub_error.hpp"
#include "agent_repository.hpp"
#include "auth_repository.hpp"
#include "hub_authorization.hpp"
#include "sqlite.hpp"
#include "task_dispatcher.hpp"
#include "task_http_server.hpp"
#include "task_repository.hpp"

namespace
{
// 仅命令名和数字选项使用 ASCII；数据库路径直接使用原生参数。
std::string ascii_option(std::basic_string_view<std::filesystem::path::value_type> argument)
{
    for (const auto ch : argument)
    {
        if (static_cast<unsigned int>(ch) > 0x7f)
            return {};
    }
    return {argument.begin(), argument.end()};
}

struct ServerConfiguration
{
    HubAuthorization authorization;
    bool dag_submission_enabled = false;
};

ServerConfiguration load_server_configuration(const std::filesystem::path &database)
{
    if (const auto *mode = std::getenv("AGENT_HUB_AUTH_MODE"))
    {
        const std::string_view auth_mode(mode);
        if (auth_mode == "sqlite")
        {
            std::vector<HubCredential> credentials;
            bool dag_submission_enabled;
            {
                Sqlite sqlite(database, Sqlite::OpenMode::READ_ONLY);
                credentials = AuthRepository{}.load_credentials(sqlite);
                TaskRepository tasks(sqlite, TaskRepository::PendingTasks::SKIP);
                dag_submission_enabled = tasks.dag_submission_enabled(sqlite);
            }
            return {HubAuthorization(std::move(credentials)), dag_submission_enabled};
        }
        if (auth_mode != "legacy")
            throw AgentHubError("AGENT_HUB_AUTH_MODE must be legacy or sqlite");
    }

    const char *token = std::getenv("AGENT_HUB_TOKEN");
    if (!token || !*token || std::string_view(token).find_first_of(" \t\r\n") != std::string_view::npos)
        throw AgentHubError("Set AGENT_HUB_TOKEN to a nonempty bearer token without whitespace");

#ifdef _WIN32
    const auto *caller_config = _wgetenv(L"AGENT_HUB_CALLER_CONFIG");
#else
    const auto *caller_config = std::getenv("AGENT_HUB_CALLER_CONFIG");
#endif
    const auto config_path = caller_config ? std::optional<std::filesystem::path>(caller_config) : std::nullopt;
    return {HubAuthorization(token, config_path)};
}
}

#ifdef _WIN32
int wmain(int argc, wchar_t *argv[])
#else
int main(int argc, char *argv[])
#endif
{
    try
    {
        if (argc >= 2 && ascii_option(argv[1]) == "serve")
        {
            if (argc > 5)
            {
                std::cerr << "Usage: agent_hub serve [database-file [port [workers]]]\n";
                return EXIT_FAILURE;
            }

            unsigned int port = 8765;
            if (argc >= 4)
            {
                const auto parsed = agent_hub_tool::parse_integer<unsigned int>(ascii_option(argv[3]));
                if (!parsed || *parsed == 0 || *parsed > 65535)
                {
                    std::cerr << "port must be between 1 and 65535\n";
                    return EXIT_FAILURE;
                }
                port = *parsed;
            }

            unsigned int worker_count = 2;
            if (argc == 5)
            {
                const auto parsed = agent_hub_tool::parse_integer<unsigned int>(ascii_option(argv[4]));
                if (!parsed || *parsed == 0 || *parsed > 32)
                {
                    std::cerr << "workers must be between 1 and 32\n";
                    return EXIT_FAILURE;
                }
                worker_count = *parsed;
            }

            const auto database = argc >= 3 ? std::filesystem::path(argv[2])
                                            : std::filesystem::path(DB_PATH) / DB_NAME;
            const auto configuration = load_server_configuration(database);
            run_task_http_server(database, static_cast<std::uint16_t>(port), configuration.authorization,
                                 worker_count, configuration.dag_submission_enabled);
            return EXIT_SUCCESS;
        }

        if (argc > 3)
        {
            std::cerr << "Usage: agent_hub [database-file [task-id]]\n"
                      << "       agent_hub serve [database-file [port [workers]]]\n";
            return EXIT_FAILURE;
        }

        int task_id = 0;
        if (argc == 3)
        {
            const auto parsed = agent_hub_tool::parse_integer<int>(ascii_option(argv[2]));
            if (!parsed || *parsed <= 0)
            {
                std::cerr << "task-id must be a positive integer\n";
                return EXIT_FAILURE;
            }
            task_id = *parsed;
        }

        const auto database = argc >= 2 ? std::filesystem::path(argv[1])
                                        : std::filesystem::path(DB_PATH) / DB_NAME;
        Sqlite sqlite(database);

        // 一次性分发模式持有自己的只读配置，不启动常驻模式的调度器或数据库线程。
        auto agents = AgentRepository{}.load_agents(sqlite);
        TaskRepository tasks(sqlite);

        if (task_id != 0)
        {
            // 只缩小本次运行的内存队列，其余任务仍由数据库保留。
            auto &pending = tasks.get_tasks();
            while (!pending.empty() && pending.front().get_task_id() != task_id)
                pending.pop();
            if (pending.empty())
            {
                std::cerr << "Task " << task_id << " is not in the pending queue\n";
                return EXIT_FAILURE;
            }
            std::queue<Task> selected;
            selected.push(pending.front());
            pending.swap(selected);
        }

        TaskDispatcher dispatcher(sqlite, std::move(agents), tasks);
        return dispatcher.dispatch_pending() ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
