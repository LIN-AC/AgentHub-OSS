#include "task_database_executor.hpp"

#include <exception>
#include <future>
#include <optional>
#include <utility>

#include "agent_hub_error.hpp"
#include "task_database.hpp"

TaskDatabaseExecutor::AgentSnapshot TaskDatabaseExecutor::start(const std::filesystem::path &database)
{
    std::promise<AgentSnapshot> startup;
    auto started = startup.get_future();
    thread_ = std::thread([this, database, startup = std::move(startup)]() mutable {
        std::optional<TaskDatabase> storage;
        try
        {
            storage.emplace(database);
            startup.set_value(storage->load_agents());
        }
        catch (...)
        {
            startup.set_exception(std::current_exception());
            return;
        }

        while (auto command = commands_.pop())
            (*command)(*storage);
    });

    try
    {
        return started.get();
    }
    catch (...)
    {
        close_and_join();
        throw;
    }
}

TaskDatabaseExecutor::~TaskDatabaseExecutor()
{
    close_and_join();
}

void TaskDatabaseExecutor::post(Command command)
{
    if (!command)
        throw AgentHubError("Task database command is empty");
    if (!commands_.push(std::move(command)))
        throw AgentHubError("Task database executor is closed");
}

void TaskDatabaseExecutor::close_and_join()
{
    commands_.close();
    if (thread_.joinable())
        thread_.join();
}
