#include "agent_repository.hpp"
#include "agent_hub_error.hpp"

AgentRepository::AgentRepository(Sqlite &sqlite)
{
    agents_stmt_ = nullptr;
    agent_table_name_ = std::string(AGENT_TABLE_NAME);
    agents_initialized(sqlite);
}

AgentRepository::AgentRepository(Sqlite &sqlite, const std::string &agent_table_name)
{
    agents_stmt_ = nullptr;
    agent_table_name_ = agent_table_name;
    agents_initialized(sqlite);
}

AgentRepository::~AgentRepository()
{
    finalize();
}

bool AgentRepository::agents_initialized(Sqlite &sqlite)
{
    initialized_ = false;
    std::unordered_map<int, Agent> loaded_agents;
    try
    {
        std::string sql = "select agent_id,name,platform,invoke_type,endpoint,capabilities,enabled from " + agent_table_name_;
        sqlite.prepare_statement(agents_stmt_, sql);
        while (sqlite.step_statement(agents_stmt_).code == SQLITE_ROW)
        {
            const int agent_id = sqlite3_column_int(agents_stmt_, 0);
            const Agent agent(agent_id, sqlite.sqlite_column_text(agents_stmt_, 1),
                              sqlite.sqlite_column_text(agents_stmt_, 2), sqlite.sqlite_column_text(agents_stmt_, 3),
                              sqlite.sqlite_column_text(agents_stmt_, 4), sqlite.sqlite_column_text(agents_stmt_, 5),
                              sqlite3_column_int(agents_stmt_, 6) > 0);
            loaded_agents.emplace(agent_id, agent);
        }
    }
    catch (const AgentHubError &error)
    {
        finalize();
        std::cerr << "AgentRepository: " << error.what() << '\n';
        return false;
    }

    finalize();
    agents_.swap(loaded_agents);
    initialized_ = true;
    return true;
}

bool AgentRepository::is_initialized() const
{
    return initialized_;
}

const Agent &AgentRepository::get_agent_by_id(int agent_id) const
{
    auto it = agents_.find(agent_id);
    if (it != agents_.end())
        return it->second;
    else
        throw AgentHubError("Agent not found: " + std::to_string(agent_id));
}

const std::unordered_map<int, Agent> &AgentRepository::get_agents() const
{
    return agents_;
}

void AgentRepository::finalize()
{
    if (agents_stmt_ != nullptr)
    {
        sqlite3_finalize(agents_stmt_);
        agents_stmt_ = nullptr;
    }
}
