#include "sqlite.hpp"
#include "agent_hub_tool.hpp"
#include "agent_hub_error.hpp"
#include <filesystem>
#include <limits>

Sqlite::Sqlite()
{
    db_ = nullptr;
    db_path_ = std::string(DB_PATH);
    db_name_ = std::string(DB_NAME);
    open_db();
}

/**
 * @brief Construct a new Sqlite:: Sqlite object
 *
 * @param db_path 数据库地址
 * @param db_name 数据库名称
 */
Sqlite::Sqlite(const std::string &db_path, const std::string &db_name)
{
    db_ = nullptr;
    db_path_ = db_path;
    db_name_ = db_name;
    open_db();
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
        throw AgentHubError("Cannot enable SQLite foreign keys", code, error_detail(code));
}

void Sqlite::open_db()
{
    const auto db_path = agent_hub_tool::path_to_utf8(std::filesystem::path(db_path_) / db_name_);
    int rc = sqlite3_open(db_path.c_str(), &db_);

    if (rc != SQLITE_OK)
    {
        const AgentHubError error("Can't open database", rc, error_detail(rc));
        close_db();
        throw error;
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

const char *Sqlite::error_detail(int code) const
{
    return db_ != nullptr ? sqlite3_errmsg(db_) : sqlite3_errstr(code);
}

void Sqlite::prepare_statement(sqlite3_stmt *&stmt, std::string &sql)
{
    int res = sqlite3_prepare_v2(db_, sql.c_str(), -1, &stmt, nullptr);
    if (res != SQLITE_OK)
    {
        throw AgentHubError("Failed to prepare statement", res, error_detail(res));
    }
}

void Sqlite::bind_statement(sqlite3_stmt *&stmt, int count, const int value)
{
    int res = sqlite3_bind_int(stmt, count, value);
    if (res != SQLITE_OK)
    {
        throw AgentHubError("Failed to bind integer parameter", res, error_detail(res));
    }
}

void Sqlite::bind_statement(sqlite3_stmt *&stmt, int count, const std::int64_t value)
{
    int res = sqlite3_bind_int64(stmt, count, value);
    if (res != SQLITE_OK)
    {
        throw AgentHubError("Failed to bind 64-bit integer parameter", res, error_detail(res));
    }
}

void Sqlite::bind_statement(sqlite3_stmt *&stmt, int count, const std::string &value)
{
    int res = sqlite3_bind_text(stmt, count, value.c_str(), static_cast<int>(value.size()),
                                SQLITE_TRANSIENT);
    if (res != SQLITE_OK)
    {
        throw AgentHubError("Failed to bind text parameter", res, error_detail(res));
    }
}

void Sqlite::bind_statement(sqlite3_stmt *&stmt, int count, std::chrono::system_clock::time_point value)
{
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(value.time_since_epoch()).count();
    bind_statement(stmt, count, static_cast<std::int64_t>(seconds));
}

void Sqlite::bind_statement(sqlite3_stmt *&stmt, int count, std::nullopt_t)
{
    const int res = sqlite3_bind_null(stmt, count);
    if (res != SQLITE_OK)
        throw AgentHubError("Failed to bind NULL parameter", res, error_detail(res));
}

std::string Sqlite::sqlite_column_text(sqlite3_stmt *&stmt, int index)
{
    const auto *text = sqlite3_column_text(stmt, index);

    if (text == nullptr)
        return {};

    return std::string(reinterpret_cast<const char *>(text), sqlite3_column_bytes(stmt, index));
}

std::optional<int> Sqlite::sqlite_column_optional_int(sqlite3_stmt *&stmt, int index)
{
    const auto value = sqlite_column_optional_int64(stmt, index);
    if (!value)
        return std::nullopt;
    if (*value < std::numeric_limits<int>::min() || *value > std::numeric_limits<int>::max())
        throw AgentHubError("SQLite integer is out of range");
    return static_cast<int>(*value);
}

std::optional<std::int64_t> Sqlite::sqlite_column_optional_int64(sqlite3_stmt *&stmt, int index)
{
    const int type = sqlite3_column_type(stmt, index);
    if (type == SQLITE_NULL)
        return std::nullopt;
    if (type != SQLITE_INTEGER)
        throw AgentHubError("Expected SQLite INTEGER column");
    return sqlite3_column_int64(stmt, index);
}

std::optional<std::string> Sqlite::sqlite_column_optional_text(sqlite3_stmt *&stmt, int index)
{
    if (sqlite3_column_type(stmt, index) == SQLITE_NULL)
        return std::nullopt;
    return sqlite_column_text(stmt, index);
}

std::optional<std::chrono::system_clock::time_point> Sqlite::sqlite_column_optional_time(sqlite3_stmt *&stmt, int index)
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

void Sqlite::prepare_statement(sqlite3_stmt *&stmt, std::string &sql, int value)
{
    prepare_statement(stmt, sql);
    bind_statement(stmt, 1, value);
}

SqliteResult Sqlite::step_statement(sqlite3_stmt *&stmt)
{
    if (stmt == nullptr)
        throw AgentHubError("Cannot execute a null SQLite statement");

    const int rc = sqlite3_step(stmt);

    if (rc == SQLITE_ROW)
    {
        return {SQLITE_ROW, 0};
    }

    if (rc != SQLITE_DONE)
    {
        const int extended_code = sqlite3_extended_errcode(db_);
        const int error_code = extended_code != SQLITE_OK ? extended_code : rc;
        throw AgentHubError("Failed to execute statement", error_code, error_detail(error_code));
    }

    int changes = 0;
    if (!sqlite3_stmt_readonly(stmt))
    {
        changes = sqlite3_changes(db_);
    }

    return {SQLITE_DONE, changes};
}

void Sqlite::query(sqlite3_stmt *&stmt)
{
    step_statement(stmt);
}
