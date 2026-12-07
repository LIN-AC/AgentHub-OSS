#include "agent.hpp"

Agent::Agent() {}

Agent::Agent(const int agent_id, const std::string &name, const std::string &platform, const std::string &invoke_type,
             const std::string &endpoint, const std::string &capabilities, bool enabled)
    : agent_id_(agent_id), name_(name), platform_(platform), invoke_type_(invoke_type),
      endpoint_(endpoint), capabilities_(capabilities), enabled_(enabled) {}

Agent::Agent(const Agent &other) : agent_id_(other.agent_id_), failed_count_(other.failed_count_),
                                   name_(other.name_), platform_(other.platform_), invoke_type_(other.invoke_type_),
                                   endpoint_(other.endpoint_), capabilities_(other.capabilities_),
                                   enabled_(other.enabled_), status_(other.status_), last_failed_time_(other.last_failed_time_) {}

Agent &Agent::operator=(const Agent &other)
{
    if (this == &other)
        return *this;
    this->agent_id_ = other.agent_id_;
    this->failed_count_ = other.failed_count_;
    this->name_ = other.name_;
    this->platform_ = other.platform_;
    this->invoke_type_ = other.invoke_type_;
    this->endpoint_ = other.endpoint_;
    this->capabilities_ = other.capabilities_;
    this->enabled_ = other.enabled_;
    this->status_ = other.status_;
    this->last_failed_time_ = other.last_failed_time_;
    return *this;
}

Agent::~Agent() {};

int Agent::get_agent_id() const { return agent_id_; }
int Agent::get_failed_count() const { return failed_count_; }

const std::string &Agent::get_name() const { return name_; }
const std::string &Agent::get_platform() const { return platform_; }
const std::string &Agent::get_invoke_type() const { return invoke_type_; }
const std::string &Agent::get_endpoint() const { return endpoint_; }
const std::string &Agent::get_capabilities() const { return capabilities_; }

std::chrono::steady_clock::time_point Agent::get_last_failed_time() const { return last_failed_time_; }

bool Agent::get_enabled() const { return enabled_; }
bool Agent::get_status() const { return status_; }

void Agent::set_agent_id(const int agent_id) { agent_id_ = agent_id; }
void Agent::set_name(const std::string &name) { name_ = name; }
void Agent::set_platform(const std::string &platform) { platform_ = platform; }
void Agent::set_invoke_type(const std::string &invoke_type) { invoke_type_ = invoke_type; }
void Agent::set_endpoint(const std::string &endpoint) { endpoint_ = endpoint; }
void Agent::set_capabilities(const std::string &capabilities) { capabilities_ = capabilities; }
void Agent::set_enabled(bool enabled) { enabled_ = enabled; }

/***
 * 更新Agent状态，最大失败次数为十次
 * @param status
 */
void Agent::update_status(bool status)
{
    status_ = status;
    if (!status)
    {
        record_failure();
        return;
    }
    reset_failures();
}

void Agent::record_failure()
{
    if (failed_count_ < MAX_FAILED_COUNT)
        ++failed_count_;
    last_failed_time_ = std::chrono::steady_clock::now();
}

void Agent::reset_failures()
{
    failed_count_ = 0;
    last_failed_time_ = {};
}
