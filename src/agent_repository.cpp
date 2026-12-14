#include "agent_repository.hpp"
#include "agent_hub_error.hpp"

std::unordered_map<int, Agent> AgentRepository::load_agents(Sqlite &sqlite) const
{
    std::unordered_map<int, Agent> agents;
    try
    {
        const auto statement = sqlite.prepare_statement(
            "SELECT agent_id,name,platform,invoke_type,endpoint,capabilities,enabled FROM agents");
        auto *stmt = statement.get();
        while (sqlite.step_statement(stmt).code == SQLITE_ROW)
        {
            const auto agent_id = sqlite.sqlite_column_optional_int(stmt, 0);
            if (!agent_id || *agent_id <= 0)
                throw AgentHubError("Agent ID must be a positive integer");
            agents.emplace(*agent_id, Agent(*agent_id, sqlite.sqlite_column_text(stmt, 1),
                                            sqlite.sqlite_column_text(stmt, 2), sqlite.sqlite_column_text(stmt, 3),
                                            sqlite.sqlite_column_text(stmt, 4), sqlite.sqlite_column_text(stmt, 5),
                                            sqlite3_column_int(stmt, 6) > 0));
        }
    }
    catch (const AgentHubError &error)
    {
        throw AgentHubError("Cannot initialize AgentRepository (agents)", error);
    }
    return agents;
}
