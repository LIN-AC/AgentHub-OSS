#include "auth_repository.hpp"

#include <algorithm>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "agent_hub_error.hpp"
#include "sqlite.hpp"

namespace
{
struct PrincipalState
{
    HubCaller role;
    bool disabled;
};

std::unordered_map<std::int64_t, PrincipalState> read_principals(Sqlite &sqlite)
{
    std::unordered_map<std::int64_t, PrincipalState> principals;
    const auto statement = sqlite.prepare_statement("SELECT principal_id, role, disabled FROM auth_principals");
    auto *stmt = statement.get();
    while (sqlite.step_statement(stmt).code == SQLITE_ROW)
    {
        const auto id = sqlite.sqlite_column_optional_int64(stmt, 0);
        const auto disabled = sqlite.sqlite_column_optional_int64(stmt, 2);
        if (!id || *id <= 0 || !disabled || (*disabled != 0 && *disabled != 1) ||
            sqlite3_column_type(stmt, 1) != SQLITE_TEXT)
            throw AgentHubError("Invalid Hub auth principal");
        const auto role = sqlite.sqlite_column_text(stmt, 1);
        if (role != "admin" && role != "task_reader")
            throw AgentHubError("Invalid Hub auth principal role");
        const auto caller = role == "admin" ? HubCaller::ADMINISTRATOR : HubCaller::TASK_READER;
        if (!principals.emplace(*id, PrincipalState{caller, *disabled != 0}).second)
            throw AgentHubError("Duplicate Hub auth principal ID");
    }
    return principals;
}

std::vector<HubCredential> read_credentials(Sqlite &sqlite,
                                             const std::unordered_map<std::int64_t, PrincipalState> &principals)
{
    std::vector<HubCredential> credentials;
    std::unordered_set<std::int64_t> ids;
    std::set<HubTokenDigest> digests;
    const auto statement = sqlite.prepare_statement(
        "SELECT credential_id, principal_id, token_sha256, created_at, expires_at, revoked_at FROM auth_credentials");
    auto *stmt = statement.get();
    while (sqlite.step_statement(stmt).code == SQLITE_ROW)
    {
        const auto id = sqlite.sqlite_column_optional_int64(stmt, 0);
        const auto principal_id = sqlite.sqlite_column_optional_int64(stmt, 1);
        const auto created_at = sqlite.sqlite_column_optional_int64(stmt, 3);
        const auto expires_at = sqlite.sqlite_column_optional_int64(stmt, 4);
        const auto revoked_at = sqlite.sqlite_column_optional_int64(stmt, 5);
        if (!id || *id <= 0 || !principal_id || !created_at || *created_at < 0 ||
            (expires_at && *expires_at <= *created_at) || (revoked_at && *revoked_at < *created_at))
            throw AgentHubError("Invalid Hub auth credential");
        const auto principal = principals.find(*principal_id);
        if (principal == principals.end())
            throw AgentHubError("Hub auth credential has no principal");

        HubTokenDigest digest{};
        if (sqlite3_column_type(stmt, 2) != SQLITE_BLOB)
            throw AgentHubError("Invalid Hub auth credential digest");
        const auto *blob = static_cast<const unsigned char *>(sqlite3_column_blob(stmt, 2));
        if (!blob || sqlite3_column_bytes(stmt, 2) != static_cast<int>(digest.size()))
            throw AgentHubError("Invalid Hub auth credential digest");
        std::copy_n(blob, digest.size(), digest.begin());
        if (!ids.insert(*id).second || !digests.insert(digest).second)
            throw AgentHubError("Duplicate Hub auth credential ID or digest");

        if (!revoked_at && !principal->second.disabled)
            credentials.push_back({{*principal_id, principal->second.role}, digest, expires_at});
    }
    return credentials;
}
}

std::vector<HubCredential> AuthRepository::load_credentials(Sqlite &sqlite) const
{
    // 同一读事务内完成校验和加载。启动失败时短生命周期连接关闭并回滚。
    sqlite.step_statement(sqlite.prepare_statement("BEGIN").get());
    {
        const auto tables = sqlite.prepare_statement(
            "SELECT count(*) FROM sqlite_schema WHERE type = 'table' AND name IN ('auth_principals', 'auth_credentials')");
        if (sqlite.step_statement(tables.get()).code != SQLITE_ROW || sqlite3_column_int(tables.get(), 0) != 2)
            throw AgentHubError("SQLite Hub authentication requires auth_principals and auth_credentials tables");
    }
    const auto principals = read_principals(sqlite);
    auto credentials = read_credentials(sqlite, principals);
    sqlite.step_statement(sqlite.prepare_statement("COMMIT").get());
    return credentials;
}
