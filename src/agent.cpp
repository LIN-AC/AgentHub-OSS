#include "agent.hpp"

Agent::Agent(const int agent_id, const std::string &name, const std::string &platform, const std::string &invoke_type,
             const std::string &endpoint, const std::string &capabilities, bool enabled)
    : agent_id_(agent_id), name_(name), platform_(platform), invoke_type_(invoke_type),
      endpoint_(endpoint), capabilities_(capabilities), enabled_(enabled) {}

int Agent::get_agent_id() const { return agent_id_; }

const std::string &Agent::get_name() const { return name_; }
const std::string &Agent::get_platform() const { return platform_; }
const std::string &Agent::get_invoke_type() const { return invoke_type_; }
const std::string &Agent::get_endpoint() const { return endpoint_; }
const std::string &Agent::get_capabilities() const { return capabilities_; }

bool Agent::get_enabled() const { return enabled_; }
