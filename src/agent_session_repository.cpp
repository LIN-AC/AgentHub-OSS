#include "agent_session_repository.hpp"
#include "agent_hub_error.hpp"

#include <limits>
#include <memory>
#include <utility>

namespace
{
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

Statement prepare(Sqlite &sqlite, std::string sql)
{
    sqlite3_stmt *statement = nullptr;
    sqlite.prepare_statement(statement, sql);
    return Statement(statement, sqlite3_finalize);
}
}

AgentSessionRepository::AgentSessionRepository(Sqlite &sqlite)
    : AgentSessionRepository(sqlite, AGENT_SESSION_TABLE_NAME)
{
}

AgentSessionRepository::AgentSessionRepository(Sqlite &sqlite, const std::string &agent_session_table_name)
    : agent_session_table_name_(agent_session_table_name)
{
    agent_sessions_init(sqlite);
}
AgentSessionRepository::~AgentSessionRepository()
{
    finalize();
}

bool AgentSessionRepository::agent_sessions_init(Sqlite &sqlite)
{
    if (initialized_)
    {
        std::cerr << "AgentSessionRepository: agent sessions already initialized\n";
        return false;
    }
    std::unordered_map<std::int64_t, AgentSession> loaded_agent_sessions;
    try
    {
        std::string sql = "SELECT session_id, agent_id, external_session_id, workspace, parent_session_id,"
                          " created_at, updated_at, last_used_at FROM " + agent_session_table_name_;
        sqlite.prepare_statement(agent_sessions_stmt_, sql);
        while (sqlite.step_statement(agent_sessions_stmt_).code == SQLITE_ROW)
        {
            AgentSession agent_session;
            agent_session.set_session_id(sqlite3_column_int64(agent_sessions_stmt_, 0));
            agent_session.set_agent_id(sqlite3_column_int(agent_sessions_stmt_, 1));
            agent_session.set_external_id(sqlite.sqlite_column_text(agent_sessions_stmt_, 2));
            agent_session.set_workspace(sqlite.sqlite_column_optional_text(agent_sessions_stmt_, 3));
            agent_session.set_parent_session_id(sqlite.sqlite_column_optional_int64(agent_sessions_stmt_, 4));
            agent_session.set_created_at(sqlite.sqlite_column_optional_time(agent_sessions_stmt_, 5));
            agent_session.set_updated_at(sqlite.sqlite_column_optional_time(agent_sessions_stmt_, 6));
            agent_session.set_last_used_at(sqlite.sqlite_column_optional_time(agent_sessions_stmt_, 7));
            const auto session_id = agent_session.get_session_id();
            loaded_agent_sessions.emplace(session_id, std::move(agent_session));
        }
    }
    catch (const AgentHubError &error)
    {
        finalize();
        std::cerr << "AgentSessionRepository: cannot initialize agent sessions: " << error.what() << '\n';
        return false;
    }
    finalize();
    agent_sessions_.swap(loaded_agent_sessions);
    initialized_ = true;
    return true;
}

bool AgentSessionRepository::is_initialized() const
{
    return initialized_;
}

bool AgentSessionRepository::add_agent_session(Sqlite &sqlite, AgentSession &agent_session)
{
    if (!initialized_)
        return false;

    AgentSession saved_session = agent_session;
    try
    {
        std::string sql = "INSERT INTO " + agent_session_table_name_ +
                          " (session_id, agent_id, external_session_id, workspace, parent_session_id, created_at, updated_at, last_used_at)"
                          " VALUES (NULLIF(?, 0), ?, ?, ?, ?, ?, ?, ?)"
                          " RETURNING session_id, created_at, updated_at, last_used_at";
        sqlite.prepare_statement(agent_sessions_stmt_, sql);
        sqlite.bind_statement(agent_sessions_stmt_, 1, agent_session.get_session_id());
        sqlite.bind_statement(agent_sessions_stmt_, 2, agent_session.get_agent_id());
        sqlite.bind_statement(agent_sessions_stmt_, 3, agent_session.get_external_id());
        sqlite.bind_statement(agent_sessions_stmt_, 4, agent_session.get_workspace());
        sqlite.bind_statement(agent_sessions_stmt_, 5, agent_session.get_parent_session_id());
        sqlite.bind_statement(agent_sessions_stmt_, 6, agent_session.created_at());
        sqlite.bind_statement(agent_sessions_stmt_, 7, agent_session.updated_at());
        sqlite.bind_statement(agent_sessions_stmt_, 8, agent_session.last_used_at());

        if (sqlite.step_statement(agent_sessions_stmt_).code != SQLITE_ROW)
            throw AgentHubError("Failed to add agent session");

        saved_session.set_session_id(sqlite3_column_int64(agent_sessions_stmt_, 0));
        saved_session.set_created_at(sqlite.sqlite_column_optional_time(agent_sessions_stmt_, 1));
        saved_session.set_updated_at(sqlite.sqlite_column_optional_time(agent_sessions_stmt_, 2));
        saved_session.set_last_used_at(sqlite.sqlite_column_optional_time(agent_sessions_stmt_, 3));
        if (sqlite.step_statement(agent_sessions_stmt_).code != SQLITE_DONE)
            throw AgentHubError("Failed to add agent session");
    }
    catch (const AgentHubError &error)
    {
        finalize();
        std::cerr << "AgentSessionRepository: cannot add agent session " << agent_session.get_session_id() << ": " << error.what() << '\n';
        return false;
    }

    finalize();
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
    if (!initialized_)
        return false;

    try
    {
        std::string sql = "DELETE FROM " + agent_session_table_name_ + " WHERE session_id=?";
        sqlite.prepare_statement(agent_sessions_stmt_, sql);
        sqlite.bind_statement(agent_sessions_stmt_, 1, session_id);

        if (sqlite.step_statement(agent_sessions_stmt_).changes == 0)
            throw AgentHubError("Agent session not found");
    }
    catch (const AgentHubError &error)
    {
        finalize();
        std::cerr << "AgentSessionRepository: cannot remove agent session " << session_id << ": " << error.what() << '\n';
        return false;
    }

    finalize();
    agent_sessions_.erase(session_id);
    return true;
}

bool AgentSessionRepository::update_agent_session(Sqlite &sqlite, std::int64_t session_id, const AgentSession &agent_session)
{
    if (!initialized_)
        return false;

    AgentSession saved_session = agent_session;
    saved_session.set_session_id(session_id);
    try
    {
        std::string sql = "UPDATE " + agent_session_table_name_ +
                          " SET agent_id=?, external_session_id=?, workspace=?, parent_session_id=?, updated_at=?, last_used_at=?"
                          " WHERE session_id=? RETURNING created_at, updated_at, last_used_at";
        sqlite.prepare_statement(agent_sessions_stmt_, sql);
        sqlite.bind_statement(agent_sessions_stmt_, 1, agent_session.get_agent_id());
        sqlite.bind_statement(agent_sessions_stmt_, 2, agent_session.get_external_id());
        sqlite.bind_statement(agent_sessions_stmt_, 3, agent_session.get_workspace());
        sqlite.bind_statement(agent_sessions_stmt_, 4, agent_session.get_parent_session_id());
        sqlite.bind_statement(agent_sessions_stmt_, 5, agent_session.updated_at());
        sqlite.bind_statement(agent_sessions_stmt_, 6, agent_session.last_used_at());
        sqlite.bind_statement(agent_sessions_stmt_, 7, session_id);

        if (sqlite.step_statement(agent_sessions_stmt_).code != SQLITE_ROW)
            throw AgentHubError("Agent session not found");

        saved_session.set_created_at(sqlite.sqlite_column_optional_time(agent_sessions_stmt_, 0));
        saved_session.set_updated_at(sqlite.sqlite_column_optional_time(agent_sessions_stmt_, 1));
        saved_session.set_last_used_at(sqlite.sqlite_column_optional_time(agent_sessions_stmt_, 2));
        if (sqlite.step_statement(agent_sessions_stmt_).code != SQLITE_DONE)
            throw AgentHubError("Failed to update agent session");
    }
    catch (const AgentHubError &error)
    {
        finalize();
        std::cerr << "AgentSessionRepository: cannot update agent session " << session_id << ": " << error.what() << '\n';
        return false;
    }

    finalize();
    agent_sessions_.insert_or_assign(session_id, std::move(saved_session));
    return true;
}

const std::unordered_map<std::int64_t, AgentSession> &AgentSessionRepository::get_agent_sessions() const
{
    return agent_sessions_;
}

std::optional<AgentSession> AgentSessionRepository::find_agent_session_binding(Sqlite &sqlite, std::int64_t session_id)
{
    const auto statement = prepare(sqlite, std::string("SELECT agent_id, external_session_id, workspace FROM ") +
                                           AGENT_SESSION_TABLE_NAME + " WHERE session_id = ?");
    auto *stmt = statement.get();
    sqlite.bind_statement(stmt, 1, session_id);
    if (sqlite.step_statement(stmt).code != SQLITE_ROW)
        return std::nullopt;

    if (sqlite3_column_type(stmt, 0) != SQLITE_INTEGER)
        return std::nullopt;
    const auto agent_id = sqlite3_column_int64(stmt, 0);
    if (agent_id < std::numeric_limits<int>::min() || agent_id > std::numeric_limits<int>::max())
        return std::nullopt;

    AgentSession session;
    session.set_session_id(session_id);
    session.set_agent_id(static_cast<int>(agent_id));
    session.set_external_id(sqlite.sqlite_column_text(stmt, 1));
    session.set_workspace(sqlite.sqlite_column_optional_text(stmt, 2));
    return session;
}

void AgentSessionRepository::touch_agent_session_binding(Sqlite &sqlite, const AgentSession &session,
                                                         std::chrono::system_clock::time_point finished_at)
{
    // 完成事件只更新时间。会话绑定已修改时保留新记录。
    const auto statement = prepare(sqlite, std::string("UPDATE ") + AGENT_SESSION_TABLE_NAME + " SET"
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

void AgentSessionRepository::finalize()
{
    if (agent_sessions_stmt_ != nullptr)
    {
        sqlite3_finalize(agent_sessions_stmt_);
        agent_sessions_stmt_ = nullptr;
    }
}
