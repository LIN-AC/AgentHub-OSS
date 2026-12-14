#ifndef HUB_AUTHORIZATION_HPP
#define HUB_AUTHORIZATION_HPP

#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

enum class HubCaller
{
    ADMINISTRATOR,
    TASK_READER
};

using HubTokenDigest = std::array<unsigned char, 32>;

struct HubPrincipal
{
    // Legacy 配置没有持久化身份 ID。
    std::optional<std::int64_t> principal_id;
    HubCaller role;
};

struct HubCredential
{
    HubPrincipal principal;
    HubTokenDigest digest;
    std::optional<std::int64_t> expires_at; // Unix 秒
};

/** @brief 保存启动时加载的凭证摘要和权限，每次认证检查到期时间。 */
class HubAuthorization
{
public:
    HubAuthorization(std::string_view administrator_token,
                     const std::optional<std::filesystem::path> &caller_config);
    explicit HubAuthorization(std::vector<HubCredential> credentials);

    std::optional<HubPrincipal> authenticate(std::string_view authorization) const;

private:
    std::vector<HubCredential> credentials_;
};

#endif
