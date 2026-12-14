#ifndef AGENT_HPP
#define AGENT_HPP

#include <string>

/**
 * @brief 只读的 Agent 配置；由 AgentRepository 从数据库加载。
 *
 */
class Agent
{
public:
    Agent(const int agent_id, const std::string &name, const std::string &platform, const std::string &invoke_type,
          const std::string &endpoint, const std::string &capabilities, bool enabled);

    int get_agent_id() const;

    const std::string &get_name() const;
    const std::string &get_platform() const;
    const std::string &get_invoke_type() const;
    const std::string &get_endpoint() const;
    const std::string &get_capabilities() const;

    bool get_enabled() const;

private:
    int agent_id_;
    std::string name_;
    std::string platform_;
    std::string invoke_type_;
    std::string endpoint_;
    std::string capabilities_;

    bool enabled_;
};

#endif // AGENT_HPP
