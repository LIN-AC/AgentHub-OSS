#ifndef AGENT_SESSION_HPP
#define AGENT_SESSION_HPP

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>

/**
 * @brief 保存 Agent 对应的 CLI 原生会话信息，数据库操作由 AgentSessionRepository 负责。
 * session_id 为 0 时由数据库分配。可空字段用 std::nullopt 表示。
 */
class AgentSession
{
public:
    AgentSession();

    std::int64_t get_session_id() const;
    int get_agent_id() const;
    const std::string &get_external_id() const;
    const std::optional<std::string> &get_workspace() const;
    std::optional<std::int64_t> get_parent_session_id() const;
    std::optional<std::chrono::system_clock::time_point> created_at() const;
    std::optional<std::chrono::system_clock::time_point> updated_at() const;
    std::optional<std::chrono::system_clock::time_point> last_used_at() const;

    void set_session_id(std::int64_t session_id);
    void set_agent_id(int agent_id);
    void set_external_id(const std::string &external_id);
    void set_workspace(const std::optional<std::string> &workspace);
    void set_parent_session_id(std::optional<std::int64_t> parent_session_id);
    void set_created_at(std::optional<std::chrono::system_clock::time_point> created_at);
    void set_updated_at(std::optional<std::chrono::system_clock::time_point> updated_at);
    void set_last_used_at(std::optional<std::chrono::system_clock::time_point> last_used_at);

private:
    std::int64_t session_id_ = 0;
    int agent_id_ = 0;
    std::string external_id_;
    std::optional<std::string> workspace_;
    std::optional<std::int64_t> parent_session_id_;

    std::optional<std::chrono::system_clock::time_point> created_at_;
    std::optional<std::chrono::system_clock::time_point> updated_at_;
    std::optional<std::chrono::system_clock::time_point> last_used_at_;
};

#endif
