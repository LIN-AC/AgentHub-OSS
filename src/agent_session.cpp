#include "agent_session.hpp"

AgentSession::AgentSession()
    : created_at_(std::chrono::system_clock::now()), updated_at_(created_at_)
{
}

std::int64_t AgentSession::get_session_id() const
{
    return session_id_;
}

int AgentSession::get_agent_id() const
{
    return agent_id_;
}

const std::string &AgentSession::get_external_id() const
{
    return external_id_;
}

const std::optional<std::string> &AgentSession::get_workspace() const
{
    return workspace_;
}

std::optional<std::int64_t> AgentSession::get_parent_session_id() const
{
    return parent_session_id_;
}

std::optional<std::chrono::system_clock::time_point> AgentSession::created_at() const
{
    return created_at_;
}

std::optional<std::chrono::system_clock::time_point> AgentSession::updated_at() const
{
    return updated_at_;
}

std::optional<std::chrono::system_clock::time_point> AgentSession::last_used_at() const
{
    return last_used_at_;
}

void AgentSession::set_session_id(std::int64_t session_id)
{
    session_id_ = session_id;
}

void AgentSession::set_agent_id(int agent_id)
{
    agent_id_ = agent_id;
}

void AgentSession::set_external_id(const std::string &external_id)
{
    external_id_ = external_id;
}

void AgentSession::set_workspace(const std::optional<std::string> &workspace)
{
    workspace_ = workspace;
}

void AgentSession::set_parent_session_id(std::optional<std::int64_t> parent_session_id)
{
    parent_session_id_ = parent_session_id;
}

void AgentSession::set_created_at(std::optional<std::chrono::system_clock::time_point> created_at)
{
    created_at_ = created_at;
}

void AgentSession::set_last_used_at(std::optional<std::chrono::system_clock::time_point> last_used_at)
{
    last_used_at_ = last_used_at;
}

void AgentSession::set_updated_at(std::optional<std::chrono::system_clock::time_point> updated_at)
{
    updated_at_ = updated_at;
}
