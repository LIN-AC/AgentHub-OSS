#ifndef AGENT_REPOSITORY_HPP
#define AGENT_REPOSITORY_HPP

/**
 * @brief 负责从数据库中查询Agent信息的类
 *
 * @author 幼稚园杀手
 *
 * @details 该类负责从数据库中查询Agent信息，并将查询结果封装为Agent对象返回。它使用Sqlite类来处理数据库操作。
 *
 * @important 读取并返回 Agent 配置，不保存副本；数据库错误保留原诊断并抛出。
 *            只查询、不修改 agents 表，语句由局部 RAII 对象管理。
 *
 */
#include <unordered_map>

#include "sqlite.hpp"
#include "agent.hpp"

class AgentRepository
{
public:
    std::unordered_map<int, Agent> load_agents(Sqlite &sqlite) const;
};
#endif // AGENT_REPOSITORY_HPP
