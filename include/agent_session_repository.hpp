#ifndef AGENT_SESSION_REPOSITORY_HPP
#define AGENT_SESSION_REPOSITORY_HPP

#include <cstdint>
#include <optional>
#include <unordered_map>
#include "agent_session.hpp"
#include "sqlite.hpp"

/**
 * @brief 管理 Agent 会话的数据库操作和内存索引。
 * LOAD 构造时加载会话并维护内存索引；SKIP 仅校验会话表，不预读数据。
 * 时间字段使用 Unix 秒存储，空值保存为 SQL NULL。
 */
class AgentSessionRepository
{

public:
    enum class SessionCache
    {
        LOAD,
        SKIP
    };

    AgentSessionRepository(Sqlite &sqlite, SessionCache session_cache = SessionCache::LOAD);
    AgentSessionRepository(Sqlite &sqlite, const std::string &agent_session_table_name,
                           SessionCache session_cache = SessionCache::LOAD);

    AgentSessionRepository(const AgentSessionRepository &other) = delete;
    AgentSessionRepository(AgentSessionRepository &&other) = delete;

    AgentSessionRepository &operator=(const AgentSessionRepository &other) = delete;
    AgentSessionRepository &operator=(AgentSessionRepository &&other) = delete;

    /** @brief 插入成功后回填 session_id 和落库后的时间。 */
    bool add_agent_session(Sqlite &sqlite, AgentSession &agent_session);
    bool remove_agent_session(Sqlite &sqlite, std::int64_t session_id);
    bool update_agent_session(Sqlite &sqlite, std::int64_t session_id, const AgentSession &agent_session);
    const std::unordered_map<std::int64_t, AgentSession> &get_agent_sessions() const;

    /** @brief 直接按本地会话 ID 读取持久化绑定，不读取内存索引。 */
    std::optional<AgentSession> find_agent_session_binding(Sqlite &sqlite, std::int64_t session_id) const;
    /** @brief 绑定仍相同时按实际结束时间推进持久化的会话时间。 */
    void touch_agent_session_binding(Sqlite &sqlite, const AgentSession &session,
                                     std::chrono::system_clock::time_point finished_at) const;

private:
    void initialize_sessions(Sqlite &sqlite, SessionCache session_cache);

    std::unordered_map<std::int64_t, AgentSession> agent_sessions_;
    std::string agent_session_table_name_;
    bool cache_loaded_ = false;
};

#endif
