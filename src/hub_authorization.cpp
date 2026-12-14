#include "hub_authorization.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>

#include <nlohmann/json.hpp>

#ifndef _WIN32
#include <openssl/crypto.h>
#endif

#include "agent_hub_error.hpp"
#include "sha256.hpp"

namespace
{
bool matches_digest(const HubTokenDigest &expected, const HubTokenDigest &candidate)
{
#ifdef _WIN32
    // 固定长度逐字节合并差异，防止编译器把比较变成遇到不同字节就退出。
    volatile unsigned int difference = 0;
    for (std::size_t index = 0; index < expected.size(); ++index)
        difference = difference | (expected[index] ^ candidate[index]);
    return difference == 0;
#else
    return CRYPTO_memcmp(expected.data(), candidate.data(), expected.size()) == 0;
#endif
}

HubTokenDigest decode_digest(std::string_view hex)
{
    HubTokenDigest digest{};
    if (hex.size() != digest.size() * 2)
        throw AgentHubError("Hub caller token_sha256 must contain 64 hexadecimal digits");
    for (std::size_t index = 0; index < digest.size(); ++index)
    {
        const auto *begin = hex.data() + index * 2;
        const auto *end = begin + 2;
        const auto result = std::from_chars(begin, end, digest[index], 16);
        if (result.ec != std::errc{} || result.ptr != end)
            throw AgentHubError("Hub caller token_sha256 must contain 64 hexadecimal digits");
    }
    return digest;
}

HubTokenDigest read_caller_digest(const std::filesystem::path &path)
{
    std::ifstream config(path, std::ios::binary);
    if (!config)
        throw AgentHubError("Cannot open Hub caller configuration");
    const std::string text{std::istreambuf_iterator<char>(config), {}};
    if (config.bad() || text.find('\0') != std::string::npos)
        throw AgentHubError("Invalid Hub caller configuration");

    const auto document = nlohmann::json::parse(text, nullptr, false);
    if (!document.is_object() || document.size() != 2)
        throw AgentHubError("Invalid Hub caller configuration");
    const auto digest = document.find("token_sha256");
    const auto permissions = document.find("permissions");
    if (digest == document.end() || !digest->is_string() || permissions == document.end() ||
        *permissions != nlohmann::json::array({"task.get"}))
        throw AgentHubError("Hub caller configuration requires token_sha256 and only task.get permission");
    return decode_digest(digest->get_ref<const std::string &>());
}

std::int64_t unix_seconds_now()
{
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}

bool is_current(const HubCredential &credential, std::int64_t now)
{
    return !credential.expires_at || *credential.expires_at > now;
}
}

HubAuthorization::HubAuthorization(std::string_view administrator_token,
                                   const std::optional<std::filesystem::path> &caller_config)
{
    const auto administrator_digest = sha256(administrator_token);
    credentials_.push_back({{std::nullopt, HubCaller::ADMINISTRATOR}, administrator_digest, std::nullopt});
    if (caller_config)
    {
        const auto reader_digest = read_caller_digest(*caller_config);
        if (matches_digest(administrator_digest, reader_digest))
            throw AgentHubError("Hub caller token must differ from the administrator token");
        credentials_.push_back({{std::nullopt, HubCaller::TASK_READER}, reader_digest, std::nullopt});
    }
}

HubAuthorization::HubAuthorization(std::vector<HubCredential> credentials)
    : credentials_(std::move(credentials))
{
    const auto now = unix_seconds_now();
    if (std::none_of(credentials_.begin(), credentials_.end(), [now](const HubCredential &credential) {
            return credential.principal.role == HubCaller::ADMINISTRATOR && is_current(credential, now);
        }))
        throw AgentHubError("SQLite Hub authentication requires an active administrator credential");
}

std::optional<HubPrincipal> HubAuthorization::authenticate(std::string_view authorization) const
{
    constexpr std::string_view prefix = "Bearer ";
    if (authorization.substr(0, prefix.size()) != prefix)
        return std::nullopt;
    const auto token = authorization.substr(prefix.size());
    if (token.empty() || token.find_first_of(" \t\r\n") != std::string_view::npos)
        return std::nullopt;

    const auto candidate = sha256(token);
    const auto now = unix_seconds_now();
    for (const auto &credential : credentials_)
    {
        if (is_current(credential, now) && matches_digest(credential.digest, candidate))
            return credential.principal;
    }
    return std::nullopt;
}
