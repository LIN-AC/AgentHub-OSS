#include "agent_session_repository.hpp"
#include "agent_hub_error.hpp"

#include <limits>
#include <utility>

AgentSessionRepository::AgentSessionRepository(Sqlite &sqlite, SessionCache session_cache)
    : AgentSessionRepository(sqlite, "agent_sessions", session_cache)
{
}

AgentSessionRepository::AgentSessionRepository(Sqlite &sqlite, const std::string &agent_session_table_name,
                                               SessionCache session_cache)
    : agent_session_table_name_(agent_session_table_name)
{
    try
    {
        initialize_sessions(sqlite, session_cache);
    }
    catch (const AgentHubError &error)
    {
        throw AgentHubError("Cannot initialize AgentSessionRepository (" + agent_session_table_name_ + ")", error);
    }
}

void AgentSessionRepository::initialize_sessions(Sqlite &sqlite, SessionCache session_cache)
{
    const bool load_cache = session_cache == SessionCache::LOAD;
    std::string sql = "SELECT session_id, agent_id, external_session_id, workspace, parent_session_id,"
                      " created_at, updated_at, last_used_at FROM " +
                      agent_session_table_name_;
    if (!load_cache)
        sql += " LIMIT 0";

    const auto statement = sqlite.prepare_statement(sql);
    auto *stmt = statement.get();
    if (!load_cache)
    {
        // 仅编译并执行零行查询，确保列存在，不为常驻模式构建会话缓存。
        sqlite.step_statement(stmt);
        return;
    }

    std::unordered_map<std::int64_t, AgentSession> loaded_agent_sessions;
    while (sqlite.step_statement(stmt).code == SQLITE_ROW)
    {
        AgentSession agent_session;
        agent_session.set_session_id(sqlite3_column_int64(stmt, 0));
        const auto agent_id = sqlite.sqlite_column_optional_int(stmt, 1);
        if (!agent_id || *agent_id <= 0)
            throw AgentHubError("Session Agent ID must be a positive integer");
        agent_session.set_agent_id(*agent_id);
        agent_session.set_external_id(sqlite.sqlite_column_text(stmt, 2));
        agent_session.set_workspace(sqlite.sqlite_column_optional_text(stmt, 3));
        agent_session.set_parent_session_id(sqlite.sqlite_column_optional_int64(stmt, 4));
        agent_session.set_created_at(sqlite.sqlite_column_optional_time(stmt, 5));
        agent_session.set_updated_at(sqlite.sqlite_column_optional_time(stmt, 6));
        agent_session.set_last_used_at(sqlite.sqlite_column_optional_time(stmt, 7));
        const auto session_id = agent_session.get_session_id();
        loaded_agent_sessions.emplace(session_id, std::move(agent_session));
    }
    agent_sessions_.swap(loaded_agent_sessions);
    cache_loaded_ = true;
}

bool AgentSessionRepository::add_agent_session(Sqlite &sqlite, AgentSession &agent_session)
{
    if (!cache_loaded_)
        return false;

    AgentSession saved_session = agent_session;
    try
    {
        std::string sql = "INSERT INTO " + agent_session_table_name_ +
                          " (session_id, agent_id, external_session_id, workspace, parent_session_id, created_at, updated_at, last_used_at)"
                          " VALUES (NULLIF(?, 0), ?, ?, ?, ?, ?, ?, ?)"
                          " RETURNING session_id, created_at, updated_at, last_used_at";
        const auto statement = sqlite.prepare_statement(sql);
        auto *stmt = statement.get();
        sqlite.bind_statement(stmt, 1, agent_session.get_session_id());
        sqlite.bind_statement(stmt, 2, agent_session.get_agent_id());
        sqlite.bind_statement(stmt, 3, agent_session.get_external_id());
        sqlite.bind_statement(stmt, 4, agent_session.get_workspace());
        sqlite.bind_statement(stmt, 5, agent_session.get_parent_session_id());
        sqlite.bind_statement(stmt, 6, agent_session.created_at());
        sqlite.bind_statement(stmt, 7, agent_session.updated_at());
        sqlite.bind_statement(stmt, 8, agent_session.last_used_at());

        if (sqlite.step_statement(stmt).code != SQLITE_ROW)
            throw AgentHubError("Failed to add agent session");

        saved_session.set_session_id(sqlite3_column_int64(stmt, 0));
        saved_session.set_created_at(sqlite.sqlite_column_optional_time(stmt, 1));
        saved_session.set_updated_at(sqlite.sqlite_column_optional_time(stmt, 2));
        saved_session.set_last_used_at(sqlite.sqlite_column_optional_time(stmt, 3));
        if (sqlite.step_statement(stmt).code != SQLITE_DONE)
            throw AgentHubError("Failed to add agent session");
    }
    catch (const AgentHubError &error)
    {
        std::cerr << "AgentSessionRepository: cannot add agent session " << agent_session.get_session_id() << ": " << error.what() << '\n';
        return false;
    }

    const auto session_id = saved_session.get_session_id();
    agent_session.set_session_id(session_id);
    agent_session.set_created_at(saved_session.created_at());
    agent_session.set_updated_at(saved_session.updated_at());
    agent_session.set_last_used_at(saved_session.last_used_at());
    agent_sessions_.insert_or_assign(session_id, std::move(saved_session));
    return true;
}

bool AgentSessionRepository::remove_agent_session(Sqlite &sqlite, std::int64_t session_id)
{
    if (!cache_loaded_)
        return false;

    try
    {
        std::string sql = "DELETE FROM " + agent_session_table_name_ + " WHERE session_id=?";
        const auto statement = sqlite.prepare_statement(sql);
        auto *stmt = statement.get();
        sqlite.bind_statement(stmt, 1, session_id);

        if (sqlite.step_statement(stmt).changes == 0)
            throw AgentHubError("Agent session not found");
    }
    catch (const AgentHubError &error)
    {
        std::cerr << "AgentSessionRepository: cannot remove agent session " << session_id << ": " << error.what() << '\n';
        return false;
    }

    agent_sessions_.erase(session_id);
    return true;
}

bool AgentSessionRepository::update_agent_session(Sqlite &sqlite, std::int64_t session_id, const AgentSession &agent_session)
{
    if (!cache_loaded_)
        return false;

    AgentSession saved_session = agent_session;
    saved_session.set_session_id(session_id);
    try
    {
        std::string sql = "UPDATE " + agent_session_table_name_ +
                          " SET agent_id=?, external_session_id=?, workspace=?, parent_session_id=?, updated_at=?, last_used_at=?"
                          " WHERE session_id=? RETURNING created_at, updated_at, last_used_at";
        const auto statement = sqlite.prepare_statement(sql);
        auto *stmt = statement.get();
        sqlite.bind_statement(stmt, 1, agent_session.get_agent_id());
        sqlite.bind_statement(stmt, 2, agent_session.get_external_id());
        sqlite.bind_statement(stmt, 3, agent_session.get_workspace());
        sqlite.bind_statement(stmt, 4, agent_session.get_parent_session_id());
        sqlite.bind_statement(stmt, 5, agent_session.updated_at());
        sqlite.bind_statement(stmt, 6, agent_session.last_used_at());
        sqlite.bind_statement(stmt, 7, session_id);

        if (sqlite.step_statement(stmt).code != SQLITE_ROW)
            throw AgentHubError("Agent session not found");

        saved_session.set_created_at(sqlite.sqlite_column_optional_time(stmt, 0));
        saved_session.set_updated_at(sqlite.sqlite_column_optional_time(stmt, 1));
        saved_session.set_last_used_at(sqlite.sqlite_column_optional_time(stmt, 2));
        if (sqlite.step_statement(stmt).code != SQLITE_DONE)
            throw AgentHubError("Failed to update agent session");
    }
    catch (const AgentHubError &error)
    {
        std::cerr << "AgentSessionRepository: cannot update agent session " << session_id << ": " << error.what() << '\n';
        return false;
    }

    agent_sessions_.insert_or_assign(session_id, std::move(saved_session));
    return true;
}

const std::unordered_map<std::int64_t, AgentSession> &AgentSessionRepository::get_agent_sessions() const
{
    return agent_sessions_;
}

std::optional<AgentSession> AgentSessionRepository::find_agent_session_binding(Sqlite &sqlite, std::int64_t session_id) const
{
    const auto statement = sqlite.prepare_statement("SELECT agent_id, external_session_id, workspace FROM " +
                                                    agent_session_table_name_ + " WHERE session_id = ?");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, session_id);
    if (sqlite.step_statement(stmt).code != SQLITE_ROW)
        return std::nullopt;

    if (sqlite3_column_type(stmt, 0) != SQLITE_INTEGER)
        return std::nullopt;
    const auto agent_id = sqlite3_column_int64(stmt, 0);
    if (agent_id <= 0 || agent_id > std::numeric_limits<int>::max())
        return std::nullopt;

    AgentSession session;
    session.set_session_id(session_id);
    session.set_agent_id(static_cast<int>(agent_id));
    session.set_external_id(sqlite.sqlite_column_text(stmt, 1));
    session.set_workspace(sqlite.sqlite_column_optional_text(stmt, 2));
    return session;
}
// 绑定已变更时允许更新 0 行；SQL 异常交由调用方处理。
void AgentSessionRepository::touch_agent_session_binding(Sqlite &sqlite, const AgentSession &session,
                                                         std::chrono::system_clock::time_point finished_at) const
{
    // 完成事件只更新时间。会话绑定已修改时保留新记录。
    const auto statement = sqlite.prepare_statement("UPDATE " + agent_session_table_name_ + " SET"
                                                                                            " updated_at = CASE WHEN updated_at IS NULL OR updated_at < ?1 THEN ?1 ELSE updated_at END,"
                                                                                            " last_used_at = CASE WHEN last_used_at IS NULL OR last_used_at < ?1 THEN ?1 ELSE last_used_at END"
                                                                                            " WHERE session_id = ?2 AND agent_id = ?3 AND external_session_id = ?4 AND workspace IS ?5");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, finished_at);
    sqlite.bind_statement(stmt, 2, session.get_session_id());
    sqlite.bind_statement(stmt, 3, session.get_agent_id());
    sqlite.bind_statement(stmt, 4, session.get_external_id());
    sqlite.bind_statement(stmt, 5, session.get_workspace());
    sqlite.step_statement(stmt);
}
