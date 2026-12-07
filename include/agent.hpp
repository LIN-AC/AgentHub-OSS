#ifndef AGENT_HPP
#define AGENT_HPP

#include <string>
#include <chrono>

inline constexpr std::chrono::seconds RETRY_TIME{60};
inline constexpr int MAX_FAILED_COUNT = 10;

/**
 * @brief 该类只负责设计Agent对象的属性和状态，不负责数据库操作，数据库操作由AgentRepository类负责。
 *
 */
class Agent
{
public:
    Agent();

    Agent(const int agent_id, const std::string &name, const std::string &platform, const std::string &invoke_type,
          const std::string &endpoint, const std::string &capabilities, bool enabled);
    Agent(const Agent &other);
    Agent &operator=(const Agent &other);
    ~Agent();

    int get_agent_id() const;
    int get_failed_count() const;

    const std::string &get_name() const;
    const std::string &get_platform() const;
    const std::string &get_invoke_type() const;
    const std::string &get_endpoint() const;
    const std::string &get_capabilities() const;

    std::chrono::steady_clock::time_point get_last_failed_time() const;

    bool get_enabled() const;
    bool get_status() const;

    void set_agent_id(const int agent_id);
    void set_name(const std::string &name);
    void set_platform(const std::string &platform);
    void set_invoke_type(const std::string &invoke_type);
    void set_endpoint(const std::string &endpoint);
    void set_capabilities(const std::string &capabilities);
    void set_enabled(bool enabled);

    void update_status(bool status);
    /** @brief 更新调用失败记录，只影响失败次数和失败时间。 */
    void record_failure();
    void reset_failures();

private:
    int agent_id_;
    int failed_count_ = 0;
    std::string name_;
    std::string platform_;
    std::string invoke_type_;
    std::string endpoint_;
    std::string capabilities_;

    bool enabled_;
    bool status_ = true;

    std::chrono::steady_clock::time_point last_failed_time_{};
};

#endif // AGENT_HPP
