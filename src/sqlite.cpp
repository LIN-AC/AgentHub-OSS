#include "sqlite.hpp"
#include "agent_hub_tool.hpp"
#include "agent_hub_error.hpp"
#include <filesystem>
#include <limits>

Sqlite::Sqlite()
    : Sqlite(std::filesystem::path(DB_PATH) / DB_NAME)
{
}

Sqlite::Sqlite(const std::filesystem::path &database, OpenMode mode)
{
    open_db(database, mode);
}

Sqlite::~Sqlite()
{
    if (close_db())
    {
        std::cout << "sqlite object is destroyed" << std::endl;
    }
}

void Sqlite::enable_foreign_keys()
{
    const int code = sqlite3_db_config(db_, SQLITE_DBCONFIG_ENABLE_FKEY, 1, nullptr);
    if (code != SQLITE_OK)
        throw sqlite_error("Cannot enable SQLite foreign keys", code);
}

void Sqlite::open_db(const std::filesystem::path &database, OpenMode mode)
{
    // 保留裸文件名原有的 ./ 前缀，避免被 SQLite 当成特殊名称。
    const auto db_path = agent_hub_tool::path_to_utf8(
        database.has_parent_path() ? database : std::filesystem::path(".") / database);
    const int rc = mode == OpenMode::READ_ONLY
        ? sqlite3_open_v2(db_path.c_str(), &db_, SQLITE_OPEN_READONLY, nullptr)
        : sqlite3_open(db_path.c_str(), &db_);

    if (rc != SQLITE_OK)
    {
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close)> failed_connection(db_, sqlite3_close);
        throw sqlite_error("Can't open database", rc);
    }
}

bool Sqlite::close_db()
{
    if (db_ == nullptr)
        return true;
    int res = sqlite3_close(db_);
    if (res != SQLITE_OK)
    {
        std::cerr << "Failed to close database: "
                  << sqlite3_errmsg(db_) << std::endl;
        return false;
    }
    db_ = nullptr;
    return true;
}

AgentHubError Sqlite::sqlite_error(const char *operation, int result) const
{
    // 各 SQLite API 不一定都更新连接错误。只采用同一主错误码的诊断。
    constexpr int primary_code_mask = 0xff;
    const int extended = db_ != nullptr ? sqlite3_extended_errcode(db_) : SQLITE_OK;
    const bool same_primary = extended != SQLITE_OK &&
        (extended & primary_code_mask) == (result & primary_code_mask);
    const int code = same_primary && (result & ~primary_code_mask) == 0 ? extended : result;
    std::string detail = same_primary ? sqlite3_errmsg(db_) : sqlite3_errstr(result);
    if (code != result)
        detail += " (SQLite returned " + std::to_string(result) + ")";
    return AgentHubError(operation, code, detail);
}

bool is_retryable_sqlite_error(const AgentHubError &error)
{
    // 只按主错误码判断。约束、只读、损坏、磁盘满等属于永久错误，重试只会持续占用调度资源。
    const auto code = error.code();
    if (!code)
        return false;
    switch (*code & 0xff)
    {
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
        return true;
    default:
        return false;
    }
}

void Sqlite::end_failed_transaction()
{
    if (db_ == nullptr || sqlite3_get_autocommit(db_) != 0)
        return;
    const int rc = sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
    if (rc != SQLITE_OK)
        throw sqlite_error("Cannot end failed transaction", rc);
}

Sqlite::Statement Sqlite::prepare_statement(const std::string &sql)
{
    sqlite3_stmt *stmt = nullptr;
    const int res = sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr);
    Statement statement(stmt, sqlite3_finalize);
    if (res != SQLITE_OK)
    {
        throw sqlite_error("Failed to prepare statement", res);
    }
    return statement;
}

void Sqlite::bind_statement(sqlite3_stmt *stmt, int count, const int value)
{
    int res = sqlite3_bind_int(stmt, count, value);
    if (res != SQLITE_OK)
    {
        throw sqlite_error("Failed to bind integer parameter", res);
    }
}

void Sqlite::bind_statement(sqlite3_stmt *stmt, int count, const std::int64_t value)
{
    int res = sqlite3_bind_int64(stmt, count, value);
    if (res != SQLITE_OK)
    {
        throw sqlite_error("Failed to bind 64-bit integer parameter", res);
    }
}

void Sqlite::bind_statement(sqlite3_stmt *stmt, int count, const std::string &value)
{
    int res = sqlite3_bind_text(stmt, count, value.c_str(), static_cast<int>(value.size()),
                                SQLITE_TRANSIENT);
    if (res != SQLITE_OK)
    {
        throw sqlite_error("Failed to bind text parameter", res);
    }
}

void Sqlite::bind_statement(sqlite3_stmt *stmt, int count, std::chrono::system_clock::time_point value)
{
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(value.time_since_epoch()).count();
    bind_statement(stmt, count, static_cast<std::int64_t>(seconds));
}

void Sqlite::bind_statement(sqlite3_stmt *stmt, int count, std::nullopt_t)
{
    const int res = sqlite3_bind_null(stmt, count);
    if (res != SQLITE_OK)
        throw sqlite_error("Failed to bind NULL parameter", res);
}

std::string Sqlite::sqlite_column_text(sqlite3_stmt *stmt, int index)
{
    const auto *text = sqlite3_column_text(stmt, index);

    if (text == nullptr)
        return {};

    return std::string(reinterpret_cast<const char *>(text), sqlite3_column_bytes(stmt, index));
}

std::optional<int> Sqlite::sqlite_column_optional_int(sqlite3_stmt *stmt, int index)
{
    const auto value = sqlite_column_optional_int64(stmt, index);
    if (!value)
        return std::nullopt;
    if (*value < std::numeric_limits<int>::min() || *value > std::numeric_limits<int>::max())
        throw AgentHubError("SQLite integer is out of range");
    return static_cast<int>(*value);
}

std::optional<std::int64_t> Sqlite::sqlite_column_optional_int64(sqlite3_stmt *stmt, int index)
{
    const int type = sqlite3_column_type(stmt, index);
    if (type == SQLITE_NULL)
        return std::nullopt;
    if (type != SQLITE_INTEGER)
        throw AgentHubError("Expected SQLite INTEGER column");
    return sqlite3_column_int64(stmt, index);
}

std::optional<std::string> Sqlite::sqlite_column_optional_text(sqlite3_stmt *stmt, int index)
{
    if (sqlite3_column_type(stmt, index) == SQLITE_NULL)
        return std::nullopt;
    return sqlite_column_text(stmt, index);
}

std::optional<std::chrono::system_clock::time_point> Sqlite::sqlite_column_optional_time(sqlite3_stmt *stmt, int index)
{
    const auto timestamp = sqlite_column_optional_int64(stmt, index);
    if (!timestamp)
        return std::nullopt;

    const std::chrono::seconds seconds{*timestamp};
    using Clock = std::chrono::system_clock;
    if (seconds < std::chrono::ceil<std::chrono::seconds>(Clock::duration::min()) ||
        seconds > std::chrono::floor<std::chrono::seconds>(Clock::duration::max()))
        throw AgentHubError("Unix timestamp is out of range");
    return Clock::time_point{seconds};
}

SqliteResult Sqlite::step_statement(sqlite3_stmt *stmt)
{
    if (stmt == nullptr)
        throw AgentHubError("Cannot execute a null SQLite statement");

    const int rc = sqlite3_step(stmt);

    if (rc == SQLITE_ROW)
    {
        return {SQLITE_ROW, 0};
    }

    if (rc != SQLITE_DONE)
        throw sqlite_error("Failed to execute statement", rc);

    int changes = 0;
    if (!sqlite3_stmt_readonly(stmt))
    {
        changes = sqlite3_changes(db_);
    }

    return {SQLITE_DONE, changes};
}

void Sqlite::query(sqlite3_stmt *stmt)
{
    step_statement(stmt);
}
