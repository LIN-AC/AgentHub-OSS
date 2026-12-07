#ifndef SQLITE_HPP
#define SQLITE_HPP

#include <sqlite3.h>
#include <string>
#include <iostream>
#include <cstdint>
#include <chrono>
#include <optional>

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
 *            stmt的生命周期处理由repository类负责，repository类在析构函数中会调用sqlite3_finalize释放stmt资源。
 */

#ifdef _WIN32
inline const char *DB_PATH = "D:\\agent_hub";
#else
inline const char *DB_PATH = ".";
#endif
inline const char *DB_NAME = "agent_hub.sqlite3";

struct SqliteResult
{
    int code;
    int changes;
};
class Sqlite
{
public:
    // 默认配置，不设置数据库地址和名字
    Sqlite();
    // 自行配置数据库地址和名字
    Sqlite(const std::string &db_path, const std::string &db_name);
    Sqlite(const Sqlite &other) = delete;
    Sqlite &operator=(const Sqlite &other) = default;
    ~Sqlite();

    /** @brief 为当前连接启用外键约束。 */
    void enable_foreign_keys();

    /**
     * @brief 修改数据库地址和数据库名字,直接调用有参构造函数修改数据库地址和数据库名字
     *
     * @param db_path
     * @param db_name
     */
    // void set_db_path_name(const std::string &db_path, const std::string &db_name);

    /**
     * @brief 处理sql语句
     *
     */
    void prepare_statement(sqlite3_stmt *&stmt, std::string &sql);

    /**
     * @brief 绑定参数
     *
     * @param stmt
     * @param value
     */

    void bind_statement(sqlite3_stmt *&stmt, int count, const int value);

    void bind_statement(sqlite3_stmt *&stmt, int count, const std::int64_t value);

    void bind_statement(sqlite3_stmt *&stmt, int count, const std::string &value);

    void bind_statement(sqlite3_stmt *&stmt, int count, std::chrono::system_clock::time_point value);
    void bind_statement(sqlite3_stmt *&stmt, int count, std::nullopt_t);

    // 保留 NULL 与合法的 0、空字符串或 Unix 纪元之间的区别。
    template <typename T>
    void bind_statement(sqlite3_stmt *&stmt, int count, const std::optional<T> &value)
    {
        if (value)
            bind_statement(stmt, count, *value);
        else
            bind_statement(stmt, count, std::nullopt);
    }

    std::string sqlite_column_text(sqlite3_stmt *&stmt, int index);
    std::optional<int> sqlite_column_optional_int(sqlite3_stmt *&stmt, int index);
    std::optional<std::int64_t> sqlite_column_optional_int64(sqlite3_stmt *&stmt, int index);
    std::optional<std::string> sqlite_column_optional_text(sqlite3_stmt *&stmt, int index);
    std::optional<std::chrono::system_clock::time_point> sqlite_column_optional_time(sqlite3_stmt *&stmt, int index);

    void prepare_statement(sqlite3_stmt *&stmt, std::string &sql, int value);
    /**
     * @brief 执行sql语句
     *
     */
    SqliteResult step_statement(sqlite3_stmt *&stmt);
    /**
     * @brief 查询数据
     *
     */

    void query(sqlite3_stmt *&stmt);

protected:
    void open_db();
    bool close_db();

private:
    const char *error_detail(int code) const;

    sqlite3 *db_;
    std::string db_path_;
    std::string db_name_;
};

#endif // SQLITE_HPP
