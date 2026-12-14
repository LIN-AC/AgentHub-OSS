#ifndef SQLITE_HPP
#define SQLITE_HPP

#include <sqlite3.h>
#include <filesystem>
#include <string>
#include <iostream>
#include <cstdint>
#include <chrono>
#include <optional>
#include <memory>

/**
 * @brief sqlite3库的封装
 *
 * @author 幼稚园杀手
 *
 * @attention 该类仅用于sqlite3的简单封装，未实现事务处理。
 *
 * @important 该类初始化时候自动连接数据库，然后在使用完毕后db会自动释放，无需额外处理。
 *            打开数据库失败时抛出 AgentHubError，由程序入口终止运行。
 *            SQL 语句错误同样抛出 AgentHubError，由 Repository 捕获并处理。
 *            SQL 语句由调用处的局部 RAII 对象持有，离开作用域时自动释放。
 */

#ifdef _WIN32
inline constexpr const char *DB_PATH = "D:\\agent_hub";
#else
inline constexpr const char *DB_PATH = ".";
#endif
inline constexpr const char *DB_NAME = "agent_hub.sqlite3";

class AgentHubError;

/**
 * @brief 该错误是否属于可退避重试的暂时性故障。
 *        只有锁争用会自行消失；约束、只读、损坏等错误重试也不会改变结果。
 */
bool is_retryable_sqlite_error(const AgentHubError &error);

struct SqliteResult
{
    int code;
    int changes;
};
class Sqlite
{
public:
    using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

    enum class OpenMode
    {
        READ_WRITE_CREATE,
        READ_ONLY
    };

    // 默认配置，不设置数据库地址和名字
    Sqlite();
    /** @brief 接收完整的本机路径，只在打开 SQLite 连接时转换为 UTF-8。 */
    explicit Sqlite(const std::filesystem::path &database, OpenMode mode = OpenMode::READ_WRITE_CREATE);
    Sqlite(const Sqlite &other) = delete;
    Sqlite &operator=(const Sqlite &other) = delete;
    Sqlite(Sqlite &&) = delete;
    Sqlite &operator=(Sqlite &&) = delete;
    ~Sqlite();

    /** @brief 为当前连接启用外键约束。 */
    void enable_foreign_keys();

    /** @brief 结束当前未提交的事务，避免随后独立写入的记录跟着失败的事务一起卷回。 */
    void end_failed_transaction();

    /** @brief 准备 SQL 语句并返回其唯一所有者。 */
    Statement prepare_statement(const std::string &sql);

    /**
     * @brief 绑定参数
     *
     * @param stmt
     * @param value
     */

    void bind_statement(sqlite3_stmt *stmt, int count, const int value);

    void bind_statement(sqlite3_stmt *stmt, int count, const std::int64_t value);

    void bind_statement(sqlite3_stmt *stmt, int count, const std::string &value);

    void bind_statement(sqlite3_stmt *stmt, int count, std::chrono::system_clock::time_point value);
    void bind_statement(sqlite3_stmt *stmt, int count, std::nullopt_t);

    // 保留 NULL 与合法的 0、空字符串或 Unix 纪元之间的区别。
    template <typename T>
    void bind_statement(sqlite3_stmt *stmt, int count, const std::optional<T> &value)
    {
        if (value)
            bind_statement(stmt, count, *value);
        else
            bind_statement(stmt, count, std::nullopt);
    }

    std::string sqlite_column_text(sqlite3_stmt *stmt, int index);
    std::optional<int> sqlite_column_optional_int(sqlite3_stmt *stmt, int index);
    std::optional<std::int64_t> sqlite_column_optional_int64(sqlite3_stmt *stmt, int index);
    std::optional<std::string> sqlite_column_optional_text(sqlite3_stmt *stmt, int index);
    std::optional<std::chrono::system_clock::time_point> sqlite_column_optional_time(sqlite3_stmt *stmt, int index);

    /**
     * @brief 执行sql语句
     *
     */
    SqliteResult step_statement(sqlite3_stmt *stmt);
    /**
     * @brief 查询数据
     *
     */

    void query(sqlite3_stmt *stmt);

protected:
    void open_db(const std::filesystem::path &database, OpenMode mode);
    bool close_db();

private:
    AgentHubError sqlite_error(const char *operation, int result) const;

    sqlite3 *db_ = nullptr;
};

#endif // SQLITE_HPP
