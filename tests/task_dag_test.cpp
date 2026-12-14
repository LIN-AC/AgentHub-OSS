#include "task_coordinator.hpp"
#include "task_scheduler.hpp"

#include <sqlite3.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

// The real scheduler call runs through this test-only link wrapper.
extern "C" void __real__ZN13TaskScheduler7enqueueE13ScheduledTask(TaskScheduler *, ScheduledTask);
extern "C" void __wrap__ZN13TaskScheduler7enqueueE13ScheduledTask(TaskScheduler *scheduler, ScheduledTask work)
{
    const auto *control = _wgetenv(L"AGENT_HUB_HTTP_TEST_CONTROL");
    if (!control)
        throw std::runtime_error("enqueue probe has no control directory");
    {
        std::ofstream log(fs::path(control) / "scheduler-enqueue.log", std::ios::app);
        if (!(log << work.task.get_title() << '\n'))
            throw std::runtime_error("cannot record enqueue");
    }
    __real__ZN13TaskScheduler7enqueueE13ScheduledTask(scheduler, std::move(work));
}

namespace
{
using namespace std::chrono_literals;

void require(bool condition, const std::string &message)
{
    if (!condition)
        throw std::runtime_error(message);
}

template<class Predicate>
void wait_for(Predicate predicate, const std::string &description)
{
    const auto deadline = std::chrono::steady_clock::now() + 8s;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (predicate())
            return;
        std::this_thread::sleep_for(15ms);
    }
    throw std::runtime_error("timed out waiting for " + description);
}

using Connection = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;

Connection connect(const fs::path &database)
{
    sqlite3 *raw = nullptr;
    const auto code = sqlite3_open(database.u8string().c_str(), &raw);
    Connection connection(raw, sqlite3_close);
    require(code == SQLITE_OK, "cannot open fixture database");
    require(sqlite3_busy_timeout(raw, 2000) == SQLITE_OK, "cannot set fixture SQLite timeout");
    return connection;
}

void execute(sqlite3 *connection, const std::string &sql)
{
    const auto code = sqlite3_exec(connection, sql.c_str(), nullptr, nullptr, nullptr);
    require(code == SQLITE_OK, sqlite3_errmsg(connection));
}

int scalar(sqlite3 *connection, const std::string &sql)
{
    sqlite3_stmt *raw = nullptr;
    const auto code = sqlite3_prepare_v2(connection, sql.c_str(), -1, &raw, nullptr);
    const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
    require(code == SQLITE_OK, sqlite3_errmsg(connection));
    require(sqlite3_step(raw) == SQLITE_ROW, "missing fixture query result: " + sql);
    return sqlite3_column_int(raw, 0);
}

std::string file_text(const fs::path &path)
{
    std::ifstream stream(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(stream), {}};
}

std::string native_id(int session)
{
    return "00000000-0000-4000-8000-0000000000" + std::to_string(session);
}

class Fixture
{
public:
    Fixture(fs::path database, const fs::path &schema, fs::path control)
        : database(std::move(database)), control(std::move(control)), observer(connect(this->database))
    {
        const auto ddl = file_text(schema);
        require(!ddl.empty(), "fixture schema is empty");
        execute(observer.get(), ddl);
        execute(observer.get(), "INSERT INTO agents(agent_id,name,platform,invoke_type,enabled)"
                                " VALUES (1,'DAG fixture','qoder','cli',1)");
        // The distinct external IDs define separate sessions in the same fixture workspace.
        const auto statement = prepare_session_insert();
        for (int session = 11; session <= 14; ++session)
        {
            const auto native = native_id(session);
            const auto workspace = this->control.u8string();
            require(sqlite3_bind_int(statement.get(), 1, session) == SQLITE_OK, "cannot bind session ID");
            require(sqlite3_bind_text(statement.get(), 2, native.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK,
                    "cannot bind native session ID");
            require(sqlite3_bind_text(statement.get(), 3, workspace.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK,
                    "cannot bind fixture workspace");
            require(sqlite3_step(statement.get()) == SQLITE_DONE, sqlite3_errmsg(observer.get()));
            require(sqlite3_reset(statement.get()) == SQLITE_OK, "cannot reset session insert");
        }
    }

    void sql(const std::string &statement) const { execute(observer.get(), statement); }
    int number(const std::string &statement) const { return scalar(observer.get(), statement); }

    int edges(int task_id) const
    {
        return number("SELECT count(*) FROM task_dependencies WHERE task_id=" + std::to_string(task_id));
    }

    std::vector<fs::path> invocation_files(const std::string &title) const
    {
        std::vector<fs::path> files;
        for (const auto &entry : fs::directory_iterator(control))
        {
            const auto name = entry.path().filename().string();
            if (entry.path().extension() == ".started" && name.compare(0, title.size() + 1, title + ".") == 0)
                files.push_back(entry.path());
        }
        return files;
    }

    std::size_t calls(const std::string &title) const { return invocation_files(title).size(); }

    std::size_t enqueues(const std::string &title) const
    {
        std::ifstream log(control / "scheduler-enqueue.log");
        std::size_t count = 0;
        for (std::string line; std::getline(log, line);)
        {
            if (line == title)
                ++count;
        }
        return count;
    }

    void marker(const std::string &name) const
    {
        const std::ofstream file(control / name);
        require(file.good(), "cannot write fixture marker " + name);
    }

    std::string diagnostics() const { return file_text(control / "harness.log"); }

    fs::path database;
    fs::path control;

private:
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> prepare_session_insert()
    {
        sqlite3_stmt *raw = nullptr;
        const auto code = sqlite3_prepare_v2(observer.get(),
            "INSERT INTO agent_sessions(session_id,agent_id,external_session_id,workspace) VALUES (?,1,?,?)",
            -1, &raw, nullptr);
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
        require(code == SQLITE_OK, sqlite3_errmsg(observer.get()));
        return statement;
    }

    Connection observer;
};

class StopStubs
{
public:
    explicit StopStubs(const Fixture &fixture) : abort_(fixture.control / "abort") {}
    ~StopStubs() { std::ofstream{abort_}; }

private:
    fs::path abort_;
};

Task task(const std::string &title, int session)
{
    Task value;
    value.set_title(title);
    value.set_instruction("Synthetic DAG integration fixture");
    value.set_assigned_to(1);
    value.set_agent_session_id(session);
    value.set_input_json("{}");
    return value;
}

std::vector<int> accept(TaskCoordinator &coordinator, const Fixture &fixture, std::vector<TaskBatchEntry> entries)
{
    std::vector<std::string> titles;
    for (const auto &entry : entries)
        titles.push_back(entry.task.get_title());
    const auto result = coordinator.submit_batch(std::move(entries));
    require(result.status == TaskSubmitStatus::ACCEPTED && result.task_ids.size() == titles.size(),
            "batch submission failed");
    for (std::size_t index = 0; index < titles.size(); ++index)
    {
        const auto id = result.task_ids[index];
        require(id > 0 && fixture.number("SELECT count(*) FROM tasks WHERE task_id=" + std::to_string(id) +
                                        " AND title='" + titles[index] + "'") == 1,
                "batch task IDs must follow input order and point at committed tasks");
    }
    return result.task_ids;
}

TaskSummary snapshot(TaskCoordinator &coordinator, int task_id)
{
    const auto value = coordinator.query(task_id);
    require(value.has_value(), "fixture task did not persist");
    return *value;
}

void blocked(TaskCoordinator &coordinator, const Fixture &fixture, int task_id, const std::string &title, int edges)
{
    const auto row = snapshot(coordinator, task_id);
    require(row.status == TaskStatus::PENDING && !row.execution_id && !row.result_summary,
            title + " should remain unclaimed and PENDING");
    require(fixture.edges(task_id) == edges, title + " should keep its unsatisfied edges");
    require(fixture.calls(title) == 0 && fixture.enqueues(title) == 0, title + " must not be enqueued or invoked");
}

TaskSummary started(TaskCoordinator &coordinator, const Fixture &fixture, int task_id, const std::string &title)
{
    wait_for([&] { return fixture.calls(title) == 1; }, title + " CLI start");
    const auto row = snapshot(coordinator, task_id);
    require(row.status == TaskStatus::RUNNING && row.execution_id && *row.execution_id > 0,
            title + " should have a committed RUNNING execution");
    require(fixture.enqueues(title) == 1, title + " should be enqueued exactly once");
    const int session = fixture.number("SELECT agent_session_id FROM tasks WHERE task_id=" + std::to_string(task_id));
    const auto logs = fixture.invocation_files(title);
    require(logs.size() == 1, title + " should have exactly one invocation log");
    const auto log = file_text(logs.front());
    const auto workspace = fs::u8path(log.substr(0, log.find('\n')));
    require(workspace == fixture.control && log.find("\n--resume\n" + native_id(session) + "\n") != std::string::npos,
            title + " did not resume its original native session and workspace");
    return row;
}

void finished(TaskCoordinator &coordinator, const Fixture &fixture, int task_id, const std::string &title)
{
    fixture.marker(title + ".release");
    wait_for([&] { return snapshot(coordinator, task_id).status == TaskStatus::FINISHED; }, title + " FINISHED");
    require(snapshot(coordinator, task_id).result_summary == "Synthetic reply for " + title,
            title + " has wrong output");
    require(fixture.calls(title) == 1, title + " should execute only once");
}

void session_fence(TaskCoordinator &coordinator, const Fixture &fixture, int session)
{
    const auto result = coordinator.submit(task("session-fence", session));
    require(result.status == TaskSubmitStatus::ACCEPTED, "cannot submit session fence");
    started(coordinator, fixture, result.task_id, "session-fence");
    finished(coordinator, fixture, result.task_id, "session-fence");
}

void admission_blocked(const Fixture &fixture)
{
    TaskCoordinator coordinator(fixture.database, 2);
    const StopStubs stop(fixture);
    const auto ids = accept(coordinator, fixture, {
        {"review", task("review", 11), {"build"}}, {"build", task("build", 11), {}},
    });
    started(coordinator, fixture, ids[1], "build");
    blocked(coordinator, fixture, ids[0], "review", 1);
}

void admission_rollback(const Fixture &fixture)
{
    TaskCoordinator coordinator(fixture.database, 3);
    const StopStubs stop(fixture);
    const auto reject = [&](std::vector<TaskBatchEntry> entries, TaskSubmitStatus status) {
        const auto result = coordinator.submit_batch(std::move(entries));
        require(result.status == status && result.task_ids.empty(), "unexpected rejected batch outcome");
        require(fixture.number("SELECT count(*) FROM tasks") == 0 &&
                fixture.number("SELECT count(*) FROM task_dependencies") == 0, "rejected batch left database rows");
        require(file_text(fixture.control / "scheduler-enqueue.log").empty(), "rejected batch enqueued work");
        require(fixture.calls("alpha") + fixture.calls("beta") + fixture.calls("join") == 0,
                "rejected batch started a CLI");
    };
    reject({{"a", task("alpha", 11), {"b"}}, {"b", task("beta", 12), {"a"}}}, TaskSubmitStatus::INVALID_TASK);
    reject({{"a", task("alpha", 11), {"a"}}}, TaskSubmitStatus::INVALID_TASK);
    reject({{"a", task("alpha", 11), {}}, {"b", task("beta", 12), {"missing"}}}, TaskSubmitStatus::INVALID_TASK);

    fixture.sql("CREATE TRIGGER test_second_edge BEFORE INSERT ON task_dependencies"
                " WHEN (SELECT count(*) FROM task_dependencies)>0"
                " BEGIN SELECT RAISE(ABORT,'fixture rejects second dependency edge'); END");
    reject({{"a", task("alpha", 11), {}}, {"b", task("beta", 12), {}},
            {"join", task("join", 13), {"a", "b"}}}, TaskSubmitStatus::UNAVAILABLE);
    require(fixture.diagnostics().find("fixture rejects second dependency edge") != std::string::npos,
            "temporary trigger did not reject a later edge");
    require(fixture.number("SELECT count(*) FROM sqlite_sequence WHERE name='tasks'") == 0,
            "aborted batch consumed task IDs");
}

void parallel_prerequisites(const Fixture &fixture, bool fail_last)
{
    TaskCoordinator coordinator(fixture.database, 3);
    const StopStubs stop(fixture);
    const auto ids = accept(coordinator, fixture, {
        {"join", task("join", 14), {"a", "b", "c"}}, {"a", task("alpha", 11), {}},
        {"b", task("beta", 12), {}}, {"c", task("gamma", 13), {}},
    });
    started(coordinator, fixture, ids[1], "alpha");
    started(coordinator, fixture, ids[2], "beta");
    started(coordinator, fixture, ids[3], "gamma");
    blocked(coordinator, fixture, ids[0], "join", 3);
    finished(coordinator, fixture, ids[1], "alpha");
    blocked(coordinator, fixture, ids[0], "join", 2);
    finished(coordinator, fixture, ids[2], "beta");
    blocked(coordinator, fixture, ids[0], "join", 1);

    if (fail_last)
    {
        fixture.marker("gamma.fail");
        fixture.marker("gamma.release");
        wait_for([&] { return snapshot(coordinator, ids[3]).status == TaskStatus::FAILED; }, "gamma FAILED");
        const auto failed = snapshot(coordinator, ids[3]);
        require(failed.error_summary && failed.error_summary->find("Synthetic Qoder failure") != std::string::npos &&
                fixture.calls("gamma") == 1, "expected a single real CLI failure");
        session_fence(coordinator, fixture, 14);
        blocked(coordinator, fixture, ids[0], "join", 1);
        require(fixture.number("SELECT count(*) FROM task_dependencies WHERE task_id=" + std::to_string(ids[0]) +
                               " AND prerequisite_task_id=" + std::to_string(ids[3])) == 1,
                "only the failed prerequisite edge should remain");
        return;
    }

    finished(coordinator, fixture, ids[3], "gamma");
    started(coordinator, fixture, ids[0], "join");
    require(fixture.edges(ids[0]) == 0, "all prerequisite edges must commit before join starts");
    finished(coordinator, fixture, ids[0], "join");
}

void permanent_claim_failure(const Fixture &fixture)
{
    fixture.sql("CREATE TRIGGER reject_running BEFORE UPDATE OF task_status ON tasks"
                " WHEN OLD.title='build' AND NEW.task_status=1"
                " BEGIN SELECT RAISE(ABORT,'fixture rejects RUNNING claim'); END");
    TaskCoordinator coordinator(fixture.database, 1);
    const StopStubs stop(fixture);
    const auto ids = accept(coordinator, fixture, {
        {"review", task("review", 11), {"build"}}, {"build", task("build", 11), {}},
    });
    wait_for([&] { return snapshot(coordinator, ids[1]).status == TaskStatus::FAILED; }, "build FAILED before CLI");
    session_fence(coordinator, fixture, 11);

    const auto failed = snapshot(coordinator, ids[1]);
    require(failed.status == TaskStatus::FAILED && failed.error_summary &&
            failed.error_summary->find("fixture rejects RUNNING claim") != std::string::npos &&
            !failed.execution_id && !failed.settlement_error, "build must retain the original claim failure");
    const auto review_id = std::to_string(ids[0]);
    const auto build_id = std::to_string(ids[1]);
    require(fixture.number("SELECT count(*) FROM tasks WHERE task_id=" + build_id + " AND task_status=3") == 1 &&
            fixture.number("SELECT count(*) FROM task_runs WHERE task_id=" + build_id) == 0 &&
            fixture.calls("build") == 0, "failed claim must persist without running the CLI or recording execution");
    blocked(coordinator, fixture, ids[0], "review", 1);
    require(fixture.number("SELECT count(*) FROM task_dependencies WHERE task_id=" + review_id +
                           " AND prerequisite_task_id=" + build_id) == 1, "the failed prerequisite's edge must remain");
}

void settlement_write_lock(const Fixture &fixture)
{
    TaskCoordinator coordinator(fixture.database, 2);
    const StopStubs stop(fixture);
    const auto ids = accept(coordinator, fixture, {
        {"review", task("review", 11), {"build"}}, {"build", task("build", 11), {}},
    });
    const auto claimed = started(coordinator, fixture, ids[1], "build");
    blocked(coordinator, fixture, ids[0], "review", 1);
    {
        const auto writer = connect(fixture.database);
        execute(writer.get(), "BEGIN IMMEDIATE");
        const auto log_start = fixture.diagnostics().size();
        fixture.marker("build.release");
        wait_for([&] {
            const auto log = fixture.diagnostics().substr(log_start);
            return log.find("Cannot save task result:") != std::string::npos &&
                   log.find("(code 5): database is locked") != std::string::npos;
        }, "actual SQLite settlement write-lock error");
        const auto held = snapshot(coordinator, ids[1]);
        require(held.status == TaskStatus::RUNNING && held.execution_id == claimed.execution_id &&
                !held.result_summary && fixture.calls("build") == 1, "build must remain RUNNING during settlement BUSY");
        blocked(coordinator, fixture, ids[0], "review", 1);
        execute(writer.get(), "ROLLBACK");
    }
    finished(coordinator, fixture, ids[1], "build");
    require(snapshot(coordinator, ids[1]).execution_id == claimed.execution_id,
            "settlement retry must preserve the original execution generation");
    started(coordinator, fixture, ids[0], "review");
    require(fixture.edges(ids[0]) == 0, "review cannot start before the satisfied edge deletion commits");
    finished(coordinator, fixture, ids[0], "review");
}

void settlement_delete_rollback(const Fixture &fixture)
{
    TaskCoordinator coordinator(fixture.database, 2);
    const StopStubs stop(fixture);
    const auto ids = accept(coordinator, fixture, {
        {"review", task("review", 11), {"build"}}, {"build", task("build", 11), {}},
    });
    const auto claimed = started(coordinator, fixture, ids[1], "build");
    fixture.sql("CREATE TRIGGER reject_satisfied_edge BEFORE DELETE ON task_dependencies WHEN OLD.task_id=" +
                std::to_string(ids[0]) + " AND OLD.prerequisite_task_id=" + std::to_string(ids[1]) +
                " BEGIN SELECT RAISE(ABORT,'fixture rejects satisfied edge delete'); END");
    fixture.marker("build.release");
    wait_for([&] {
        return fixture.diagnostics().find("fixture rejects satisfied edge delete") != std::string::npos;
    }, "dependency delete trigger");
    session_fence(coordinator, fixture, 11);
    const auto held = snapshot(coordinator, ids[1]);
    require(held.status == TaskStatus::RUNNING && held.execution_id == claimed.execution_id &&
            !held.result_summary && fixture.calls("build") == 1,
            "deleting an edge failed after the task update, so terminal state must roll back");
    blocked(coordinator, fixture, ids[0], "review", 1);
}

void stale_execution_and_receipt(const Fixture &fixture)
{
    TaskCoordinator coordinator(fixture.database, 2);
    const StopStubs stop(fixture);
    const auto ids = accept(coordinator, fixture, {
        {"review", task("review", 11), {"build"}}, {"build", task("build", 11), {}},
    });
    const auto claimed = started(coordinator, fixture, ids[1], "build");
    const auto newer_execution = *claimed.execution_id + 4096;
    const auto newer = std::to_string(newer_execution);
    const auto build_id = std::to_string(ids[1]);
    fixture.sql("UPDATE tasks SET execution_id=" + newer + " WHERE task_id=" + build_id);
    fixture.sql("INSERT INTO task_runs(task_id,execution_id,outcome) VALUES(" + build_id + "," + newer + ",1)");
    const auto receipt = snapshot(coordinator, ids[1]);
    require(receipt.status == TaskStatus::RUNNING && receipt.settlement_error,
            "fixture receipt must be visible for the current RUNNING execution");
    blocked(coordinator, fixture, ids[0], "review", 1);

    fixture.sql("UPDATE tasks SET task_status=2,result_summary='Newer execution result',updated_at=2,"
                "finished_at=2 WHERE task_id=" + build_id);
    fixture.marker("build.release");
    wait_for([&] {
        return fixture.diagnostics().find("Task " + build_id + " settlement matched no row") != std::string::npos;
    }, "old-execution settlement rejection");
    session_fence(coordinator, fixture, 11);

    const auto current = snapshot(coordinator, ids[1]);
    require(current.status == TaskStatus::FINISHED && current.execution_id == newer_execution &&
            current.result_summary == "Newer execution result", "stale completion overwrote the newer task");
    require(fixture.number("SELECT count(*) FROM task_runs WHERE task_id=" + build_id) == 1 &&
            fixture.number("SELECT count(*) FROM task_runs WHERE task_id=" + build_id + " AND execution_id=" + newer) == 1,
            "stale completion must not leave a receipt");
    require(fixture.calls("build") == 1, "old CLI should run only once");
    blocked(coordinator, fixture, ids[0], "review", 1);
}
}

int main(int argc, char **argv)
{
    try
    {
        require(argc == 5, "usage: task_dag_test CASE DB SCHEMA CONTROL");
        const std::string scenario = argv[1];
        const Fixture fixture(argv[2], argv[3], argv[4]);
        if (scenario == "admission-blocked")
            admission_blocked(fixture);
        else if (scenario == "admission-rollback")
            admission_rollback(fixture);
        else if (scenario == "parallel-success" || scenario == "parallel-failed")
            parallel_prerequisites(fixture, scenario == "parallel-failed");
        else if (scenario == "permanent-claim-failure")
            permanent_claim_failure(fixture);
        else if (scenario == "settlement-write-lock")
            settlement_write_lock(fixture);
        else if (scenario == "settlement-delete-rollback")
            settlement_delete_rollback(fixture);
        else if (scenario == "stale-execution-and-receipt")
            stale_execution_and_receipt(fixture);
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
