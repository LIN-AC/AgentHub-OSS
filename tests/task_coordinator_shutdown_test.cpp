#include "task_coordinator.hpp"

#include <sqlite3.h>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace
{
using namespace std::chrono_literals;
namespace fs = std::filesystem;

void require(bool condition, const std::string &message)
{
    if (!condition)
        throw std::runtime_error(message);
}

using Connection = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;

Connection connect(const fs::path &database)
{
    sqlite3 *raw = nullptr;
    const auto code = sqlite3_open(database.u8string().c_str(), &raw);
    Connection connection(raw, sqlite3_close);
    require(code == SQLITE_OK, "cannot open fixture database");
    return connection;
}

void execute(sqlite3 *connection, const std::string &sql)
{
    const auto code = sqlite3_exec(connection, sql.c_str(), nullptr, nullptr, nullptr);
    require(code == SQLITE_OK, sqlite3_errmsg(connection));
}

void seed(const fs::path &database, const fs::path &schema)
{
    std::ifstream schema_file(schema, std::ios::binary);
    require(schema_file.is_open(), "cannot read fixture schema");
    const std::string sql(std::istreambuf_iterator<char>(schema_file), {});
    const auto connection = connect(database);
    execute(connection.get(), sql);
    execute(connection.get(), "INSERT INTO agents (agent_id, name, platform, invoke_type, enabled)"
                              " VALUES (1, 'Fixture Qoder', 'qoder', 'cli', 1)");
}

TaskSummary stored_task(sqlite3 *connection, int task_id)
{
    sqlite3_stmt *raw = nullptr;
    const auto code = sqlite3_prepare_v2(connection,
        "SELECT task_status, result_summary, execution_id FROM tasks WHERE task_id = ?", -1, &raw, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
    require(code == SQLITE_OK, sqlite3_errmsg(connection));
    require(sqlite3_bind_int(raw, 1, task_id) == SQLITE_OK, "cannot bind fixture task ID");
    require(sqlite3_step(raw) == SQLITE_ROW, "missing fixture task " + std::to_string(task_id));

    TaskSummary row{};
    row.task_id = task_id;
    row.status = static_cast<TaskStatus>(sqlite3_column_int(raw, 0));
    if (const auto *result = sqlite3_column_text(raw, 1))
        row.result_summary = reinterpret_cast<const char *>(result);
    if (sqlite3_column_type(raw, 2) != SQLITE_NULL)
        row.execution_id = sqlite3_column_int64(raw, 2);
    return row;
}

int submit(TaskCoordinator &coordinator, const std::string &title)
{
    Task task;
    task.set_assigned_to(1);
    task.set_title(title);
    task.set_instruction("Synthetic coordinator shutdown fixture");
    task.set_input_json("{}");
    const auto result = coordinator.submit(std::move(task));
    require(result.status == TaskSubmitStatus::ACCEPTED && result.task_id > 0, "submit failed: " + title);
    return result.task_id;
}

void require_pending(const TaskSummary &task)
{
    require(task.status == TaskStatus::PENDING && !task.execution_id && !task.result_summary,
            "task should remain unclaimed and PENDING: " + std::to_string(task.task_id));
}

void wait_for_pending(TaskCoordinator &coordinator, int task_id)
{
    // The query response goes through the same coordinator event queue after the failed database claim.
    const auto task = coordinator.query(task_id);
    require(task.has_value(), "pending task disappeared");
    require_pending(*task);
}

std::size_t stub_calls(const fs::path &control, const std::string &title)
{
    std::size_t count = 0;
    for (const auto &entry : fs::directory_iterator(control))
    {
        const auto name = entry.path().filename().string();
        if (entry.path().extension() == ".started" && name.compare(0, title.size() + 1, title + ".") == 0)
            ++count;
    }
    return count;
}

void wait_for_stub(const fs::path &control, const std::string &title)
{
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    while (stub_calls(control, title) == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(10ms);
    require(stub_calls(control, title) == 1, "expected one running stub for " + title);
}

class StubRelease
{
public:
    StubRelease(const fs::path &control, const std::string &title) : marker_(control / (title + ".release")) {}

    ~StubRelease() { std::ofstream{marker_}; }

    void release() const
    {
        const std::ofstream marker(marker_);
        require(marker.good(), "cannot release stub");
    }

private:
    fs::path marker_;
};

void stop_while_cli_running(std::unique_ptr<TaskCoordinator> coordinator, const StubRelease &stub)
{
    std::promise<void> beginning;
    auto started = beginning.get_future();
    auto stopped = std::async(std::launch::async,
        [coordinator = std::move(coordinator), beginning = std::move(beginning)]() mutable {
            beginning.set_value();
            coordinator.reset();
        });
    started.get();
    const bool waited = stopped.wait_for(200ms) == std::future_status::timeout;
    stub.release();
    stopped.get();
    require(waited, "coordinator destruction returned before the running CLI completed");
}

void require_finished(sqlite3 *connection, int task_id, const fs::path &control, const std::string &title)
{
    const auto task = stored_task(connection, task_id);
    require(task.status == TaskStatus::FINISHED && task.execution_id &&
            task.result_summary == "Synthetic reply for " + title,
            "running CLI result was not settled before destruction returned");
    require(stub_calls(control, title) == 1, "expected exactly one CLI run for " + title);
}

class ClaimTrace
{
public:
    ClaimTrace()
    {
        require(sqlite3_auto_extension(reinterpret_cast<void (*)()>(install)) == SQLITE_OK,
                "cannot install test SQLite trace");
        active_ = this;
    }

    ~ClaimTrace()
    {
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(install));
        active_ = nullptr;
    }

    void wait_for(unsigned expected)
    {
        std::unique_lock lock(mutex_);
        require(changed_.wait_for(lock, 4s, [&] { return attempts_ >= expected; }), "expected a SQLite claim attempt");
    }

    unsigned attempts()
    {
        std::lock_guard lock(mutex_);
        return attempts_;
    }

    void open_first_claim()
    {
        std::lock_guard lock(mutex_);
        open_ = true;
        changed_.notify_all();
    }

private:
    static int install(sqlite3 *db, char **, const sqlite3_api_routines *)
    {
        return sqlite3_trace_v2(db, SQLITE_TRACE_STMT, trace, active_);
    }

    static int trace(unsigned, void *context, void *statement, void *)
    {
        const auto *sql = sqlite3_sql(static_cast<sqlite3_stmt *>(statement));
        if (!sql || std::string_view(sql) != "BEGIN IMMEDIATE")
            return 0;

        auto &gate = *static_cast<ClaimTrace *>(context);
        std::unique_lock lock(gate.mutex_);
        ++gate.attempts_;
        gate.changed_.notify_all();
        if (gate.attempts_ == 1)
            gate.changed_.wait_for(lock, 4s, [&] { return gate.open_; });
        return 0;
    }

    inline static ClaimTrace *active_ = nullptr;
    std::mutex mutex_;
    std::condition_variable changed_;
    unsigned attempts_ = 0;
    bool open_ = false;
};

void block_first_claim(sqlite3 *writer, ClaimTrace &trace, TaskCoordinator &coordinator, int task_id)
{
    trace.wait_for(1);
    execute(writer, "BEGIN IMMEDIATE");
    trace.open_first_claim();
    wait_for_pending(coordinator, task_id);
}

void running_and_pending(const fs::path &database, const fs::path &control)
{
    const auto observer = connect(database);
    auto coordinator = std::make_unique<TaskCoordinator>(database, 1);
    const StubRelease stub(control, "inflight");
    const auto running = submit(*coordinator, "inflight");
    wait_for_stub(control, "inflight");
    const auto pending = submit(*coordinator, "ordinary-pending");
    wait_for_pending(*coordinator, pending);

    stop_while_cli_running(std::move(coordinator), stub);

    require_finished(observer.get(), running, control, "inflight");
    require_pending(stored_task(observer.get(), pending));
    require(stub_calls(control, "ordinary-pending") == 0, "shutdown invoked an ordinary pending task");
}

void delayed_claim_only(const fs::path &database, const fs::path &control)
{
    const auto writer = connect(database);
    ClaimTrace trace;
    auto coordinator = std::make_unique<TaskCoordinator>(database, 1);
    const auto pending = submit(*coordinator, "claim-delayed");
    block_first_claim(writer.get(), trace, *coordinator, pending);
    trace.wait_for(2);
    wait_for_pending(*coordinator, pending);

    coordinator.reset();

    require(trace.attempts() == 2, "destruction attempted an additional database claim");
    execute(writer.get(), "ROLLBACK");
    require_pending(stored_task(writer.get(), pending));
    require(stub_calls(control, "claim-delayed") == 0, "shutdown invoked a delayed claim retry");
}

void ready_claim(const fs::path &database, const fs::path &control)
{
    const auto writer = connect(database);
    ClaimTrace trace;
    auto coordinator = std::make_unique<TaskCoordinator>(database, 1);
    const auto pending = submit(*coordinator, "claim-ready");
    block_first_claim(writer.get(), trace, *coordinator, pending);
    execute(writer.get(), "ROLLBACK");

    const StubRelease stub(control, "retry-blocker");
    const auto running = submit(*coordinator, "retry-blocker");
    wait_for_stub(control, "retry-blocker");
    std::this_thread::sleep_for(1200ms); // First retry delay is 1 s, while the only worker stays occupied.
    wait_for_pending(*coordinator, pending);
    require(trace.attempts() == 2, "expected one failed claim and one successful blocker claim");

    stop_while_cli_running(std::move(coordinator), stub);

    require(trace.attempts() == 2, "destruction attempted to claim a ready retry");
    require_finished(writer.get(), running, control, "retry-blocker");
    require_pending(stored_task(writer.get(), pending));
    require(stub_calls(control, "claim-ready") == 0, "shutdown invoked a ready claim retry");
}
} // namespace

int main(int argc, char **argv)
{
    try
    {
        require(argc == 5, "usage: task_coordinator_shutdown_test CASE DB SCHEMA CONTROL");
        const std::string scenario = argv[1];
        const fs::path database = argv[2];
        const fs::path control = argv[4];
        seed(database, argv[3]);
        if (scenario == "running-and-pending")
            running_and_pending(database, control);
        else if (scenario == "delayed-claim-only")
            delayed_claim_only(database, control);
        else if (scenario == "ready-claim")
            ready_claim(database, control);
        else
            throw std::runtime_error("unknown scenario " + scenario);
        std::cout << "PASS " << scenario << '\n';
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
