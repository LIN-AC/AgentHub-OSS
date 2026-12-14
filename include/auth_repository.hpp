#ifndef AUTH_REPOSITORY_HPP
#define AUTH_REPOSITORY_HPP

#include "hub_authorization.hpp"

class Sqlite;

/** @brief 在启动时从只读 SQLite 连接加载并校验一次认证快照。 */
class AuthRepository
{
public:
    std::vector<HubCredential> load_credentials(Sqlite &sqlite) const;
};

#endif
