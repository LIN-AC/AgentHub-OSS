#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string_view>

#include "agent_hub_tool.hpp"
#include "task_dispatcher.hpp"
#include "task_http_server.hpp"

int main(int argc, char *argv[])
{
    try
    {
        if (argc >= 2 && std::string_view(argv[1]) == "serve")
        {
            if (argc > 5)
            {
                std::cerr << "Usage: agent_hub serve [database-file [port [workers]]]\n";
                return EXIT_FAILURE;
            }

            unsigned int port = 8765;
            if (argc >= 4)
            {
                const auto parsed = agent_hub_tool::parse_integer<unsigned int>(argv[3]);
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
                const auto parsed = agent_hub_tool::parse_integer<unsigned int>(argv[4]);
                if (!parsed || *parsed == 0 || *parsed > 32)
                {
                    std::cerr << "workers must be between 1 and 32\n";
                    return EXIT_FAILURE;
                }
                worker_count = *parsed;
            }

            const char *token = std::getenv("AGENT_HUB_TOKEN");
            if (!token || !*token || std::string_view(token).find_first_of(" \t\r\n") != std::string_view::npos)
            {
                std::cerr << "Set AGENT_HUB_TOKEN to a nonempty bearer token without whitespace\n";
                return EXIT_FAILURE;
            }

            const auto database = argc >= 3 ? std::filesystem::path(argv[2])
                                            : std::filesystem::path(DB_PATH) / DB_NAME;
            run_task_http_server(database, static_cast<std::uint16_t>(port), token, worker_count);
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
            const auto parsed = agent_hub_tool::parse_integer<int>(argv[2]);
            if (!parsed || *parsed <= 0)
            {
                std::cerr << "task-id must be a positive integer\n";
                return EXIT_FAILURE;
            }
            task_id = *parsed;
        }

        const auto database = argc >= 2 ? std::filesystem::path(argv[1])
                                        : std::filesystem::path(DB_PATH) / DB_NAME;
        const auto directory = database.has_parent_path() ? database.parent_path() : ".";
        Sqlite sqlite(directory.string(), database.filename().string());

        // 两个仓库都成功加载后才开始分发，空队列本身是有效的启动结果。
        const AgentRepository agents(sqlite);
        if (!agents.is_initialized())
            return EXIT_FAILURE;

        TaskRepository tasks(sqlite);
        if (!tasks.is_initialized())
            return EXIT_FAILURE;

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

        TaskDispatcher dispatcher(sqlite, agents, tasks);
        return dispatcher.dispatch_pending() ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
