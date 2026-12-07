#ifndef AGENT_SESSION_REPOSITORY_HPP
#define AGENT_SESSION_REPOSITORY_HPP

#include <cstdint>
#include <optional>
#include <unordered_map>
#include "agent_session.hpp"
#include "sqlite.hpp"

inline const char *AGENT_SESSION_TABLE_NAME = "agent_sessions";

/**
 * @brief 管理 Agent 会话的数据库操作和内存索引。
 * 初始化时加载会话，增删改成功后按 session_id 同步内存索引。
 * 时间字段使用 Unix 秒存储，空值保存为 SQL NULL。
 */
class AgentSessionRepository
{

public:
    AgentSessionRepository(Sqlite &sqlite);
    AgentSessionRepository(Sqlite &sqlite, const std::string &agent_session_table_name);

    AgentSessionRepository(const AgentSessionRepository &other) = delete;
    AgentSessionRepository(AgentSessionRepository &&other) = delete;

    AgentSessionRepository &operator=(const AgentSessionRepository &other) = delete;
    AgentSessionRepository &operator=(AgentSessionRepository &&other) = delete;

    ~AgentSessionRepository();

    bool agent_sessions_init(Sqlite &sqlite);
    bool is_initialized() const;
    /** @brief 插入成功后回填 session_id 和落库后的时间。 */
    bool add_agent_session(Sqlite &sqlite, AgentSession &agent_session);
    bool remove_agent_session(Sqlite &sqlite, std::int64_t session_id);
    bool update_agent_session(Sqlite &sqlite, std::int64_t session_id, const AgentSession &agent_session);
    const std::unordered_map<std::int64_t, AgentSession> &get_agent_sessions() const;

    /** @brief 按本地会话 ID 从默认会话表读取当前绑定。 */
    static std::optional<AgentSession> find_agent_session_binding(Sqlite &sqlite, std::int64_t session_id);
    /** @brief 绑定仍相同时按实际结束时间推进默认会话表的时间。 */
    static void touch_agent_session_binding(Sqlite &sqlite, const AgentSession &session,
                                            std::chrono::system_clock::time_point finished_at);

    void finalize();

private:
    sqlite3_stmt *agent_sessions_stmt_ = nullptr;
    std::unordered_map<std::int64_t, AgentSession> agent_sessions_;
    std::string agent_session_table_name_;
    bool initialized_ = false;
};

#endif
