#ifndef AGENT_REPOSITORY_HPP
#define AGENT_REPOSITORY_HPP

/**
 * @brief 负责从数据库中查询Agent信息的类
 *
 * @author 幼稚园杀手
 *
 * @details 该类负责从数据库中查询Agent信息，并将查询结果封装为Agent对象返回。它使用Sqlite类来处理数据库操作。
 *
 * @important 该类不提供修改agent数据库的接口与功能，只负责查询，保证数据库的完整性。同时管理stmt_的生命周期，确保在查询完成后正确释放资源，避免内存泄漏。
 *
 */
#include <unordered_map>

#include "sqlite.hpp"
#include "agent.hpp"

inline const char *AGENT_TABLE_NAME = "agents";

class AgentRepository
{
public:
    AgentRepository(Sqlite &sqlite);
    AgentRepository(Sqlite &sqlite, const std::string &agent_table_name);

    AgentRepository(const AgentRepository &other) = delete;
    AgentRepository &operator=(const AgentRepository &other) = delete;
    ~AgentRepository();

    /** @brief 同步读取 Agent 配置。数据库查询失败时记录错误并返回 false。 */
    bool agents_initialized(Sqlite &sqlite);
    bool is_initialized() const;
    const Agent &get_agent_by_id(int agent_id) const;
    const std::unordered_map<int, Agent> &get_agents() const;
    void finalize();

private:
    sqlite3_stmt *agents_stmt_;
    std::unordered_map<int, Agent> agents_;
    std::string agent_table_name_;
    bool initialized_ = false;
};
#endif // AGENT_REPOSITORY_HPP
