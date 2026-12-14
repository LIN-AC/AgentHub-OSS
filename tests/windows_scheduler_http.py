"""Windows HTTP smoke and SQLite contention checks with a native Qoder stand-in.

From the repository root, run:
    python tests/windows_scheduler_http.py path/to/agent_hub.exe
Uses Python 3, MinGW C++17, the checked-in schema and disposable SQLite files.
"""

import argparse
from contextlib import closing, contextmanager
import http.client
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import sqlite3
import subprocess
import tempfile
import time


HOST = "127.0.0.1"
MODEL = "scheduler-fixture-model"
NATIVE = "00000000-0000-4000-8000-000000000101"
SESSION = 101
PENDING, RUNNING, FINISHED, FAILED = 0, 1, 2, 3


def wait_for(predicate, description, timeout=12):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(0.025)
    raise AssertionError(f"Timed out waiting for {description}")


class Fixture:
    def __init__(self, directory, schema, stub, runtime):
        self.database = directory / "fixture.sqlite3"
        self.control = directory / "cli-control"
        self.workspace = directory / "synthetic session workspace"
        self.workdir = directory / "server workspace"
        self.log = directory / "server.log"
        captures = directory / "captures"
        for path in (self.control, self.workspace, self.workdir, captures):
            path.mkdir(parents=True)

        self.env = {name: os.environ[name] for name in ("SystemRoot", "WINDIR", "SystemDrive", "ComSpec") if name in os.environ}
        self.token = secrets.token_hex(24)
        self.env.update({
            "PATH": os.pathsep.join(str(path) for path in (stub.parent, *runtime)),
            "AGENT_HUB_TOKEN": self.token,
            "AGENT_HUB_HTTP_TEST_CONTROL": str(self.control),
            "TMP": str(captures),
            "TEMP": str(captures),
        })
        with closing(socket.socket(socket.AF_INET, socket.SOCK_STREAM)) as probe:
            probe.bind((HOST, 0))
            self.port = probe.getsockname()[1]
        with closing(sqlite3.connect(self.database)) as db, db:
            db.executescript(schema)
            db.executemany("""INSERT INTO agents (agent_id,name,platform,invoke_type,endpoint,capabilities,enabled)
                              VALUES (?,?,?,'cli',?,'{}',1)""",
                           [(1, "native CLI stand-in", "qoder", MODEL),
                            (2, "unsupported agent", "fixture-unsupported", MODEL)])
            db.execute("""INSERT INTO agent_sessions (session_id,agent_id,external_session_id,workspace,created_at,updated_at,last_used_at)
                          VALUES (?,1,?,?,1,1,NULL)""", (SESSION, NATIVE, str(self.workspace)))

    @contextmanager
    def running(self, executable):
        command = [str(executable), "serve", str(self.database), str(self.port), "1"]
        with self.log.open("wb") as log:
            process = subprocess.Popen(command, env=self.env, cwd=self.workdir, stdin=subprocess.DEVNULL,
                                       stdout=log, stderr=subprocess.STDOUT)

            def listening():
                assert process.poll() is None, f"Server exited with code {process.returncode}"
                try:
                    with socket.create_connection((HOST, self.port), timeout=0.2):
                        return True
                except (ConnectionRefusedError, TimeoutError):
                    return False

            try:
                wait_for(listening, "IPv4 loopback listener")
                yield
                assert process.poll() is None, f"Server exited with code {process.returncode}"
            except BaseException:
                print(self.log_text(), flush=True)
                raise
            finally:
                (self.control / "abort").touch()
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=5)

    def sql(self, statement, parameters=()):
        with closing(sqlite3.connect(self.database, timeout=3)) as db, db:
            return db.execute(statement, parameters).fetchall()

    def task(self, task_id):
        rows = self.sql("""SELECT task_status, execution_id, result_summary, error_summary, finished_at
                           FROM tasks WHERE task_id = ?""", (task_id,))
        assert len(rows) == 1, rows
        return rows[0]

    def runs(self, task_id):
        return self.sql("SELECT execution_id,outcome FROM task_runs WHERE task_id = ?", (task_id,))

    def session_times(self):
        rows = self.sql("SELECT updated_at,last_used_at FROM agent_sessions WHERE session_id = ?", (SESSION,))
        assert len(rows) == 1, rows
        return rows[0]

    @contextmanager
    def write_lock(self):
        with closing(sqlite3.connect(self.database, timeout=3)) as writer:
            writer.execute("BEGIN IMMEDIATE")
            try:
                yield
            finally:
                writer.rollback()

    def request(self, method, path, expected, data=None):
        headers = {"Authorization": f"Bearer {self.token}"}
        if data is not None:
            headers["Content-Type"] = "application/json; charset=utf-8"
            data = json.dumps(data).encode("utf-8")
        with closing(http.client.HTTPConnection(HOST, self.port, timeout=4)) as connection:
            connection.request(method, path, data, headers)
            response = connection.getresponse()
            result = json.loads(response.read().decode("utf-8"))
            assert response.status == expected, (method, path, expected, response.status, result)
            return result

    def post(self, title, *, expected=202, agent=1, bound=True):
        payload = {"title": title, "instruction": "Synthetic local HTTP test", "assigned_to": agent}
        if bound:
            payload["agent_session_id"] = SESSION
        result = self.request("POST", "/tasks", expected, payload)
        if expected != 202:
            return result
        task_id = result["task_id"]
        assert type(task_id) is int and task_id > 0 and result["status"] == "PENDING", result
        return task_id

    def get(self, task_id):
        result = self.request("GET", f"/tasks/{task_id}", 200)
        assert result["task_id"] == task_id, result
        return result

    def check_rpc(self, task_id, expected):
        request = {"jsonrpc": "2.0", "method": "task.get", "params": {"task_id": task_id}, "id": "lookup"}
        result = self.request("POST", "/rpc", 200, request)
        assert result == {"jsonrpc": "2.0", "id": "lookup", "result": expected}, result

    def calls(self, title):
        return list(self.control.glob(f"{title}.*.started"))

    def release(self, title):
        (self.control / f"{title}.release").touch()

    def check_started(self, task_id, title, *, bound=True):
        calls = wait_for(lambda: self.calls(title), f"{title} CLI start")
        assert len(calls) == 1, calls
        cwd, *arguments = calls[0].read_text(encoding="utf-8").splitlines()
        expected = ["--print", "--input-format", "text", "--output-format", "text", "--model", MODEL]
        if bound:
            expected.extend(["--resume", NATIVE])
        assert Path(cwd) == (self.workspace if bound else self.workdir), cwd
        assert arguments == expected, arguments
        state, execution_id, result, error, finished_at = self.task(task_id)
        assert state == RUNNING and type(execution_id) is int and execution_id > 0, (state, execution_id)
        assert (result, error, finished_at) == (None, None, None)
        assert self.get(task_id)["status"] == "RUNNING"
        return execution_id

    def check_finished(self, task_id, title, execution_id):
        def finished_response():
            view = self.get(task_id)
            assert view["status"] != "FAILED", view
            return view if view["status"] == "FINISHED" else None

        reply = f"Synthetic reply for {title}"
        result = wait_for(finished_response, f"{title} SQLite settlement")
        assert result == {"task_id": task_id, "status": "FINISHED", "result_summary": reply,
                          "error_summary": "", "settlement_error": None}, result
        state, stored_id, summary, error, finished_at = self.task(task_id)
        assert (state, stored_id, summary, error) == (FINISHED, execution_id, reply, ""), self.task(task_id)
        assert finished_at > 1 and len(self.calls(title)) == 1, (finished_at, self.calls(title))
        return finished_at

    def log_text(self):
        return self.log.read_text(encoding="utf-8", errors="replace")

    def wait_for_busy(self, after, prefix):
        def busy_line():
            for line in self.log_text()[after:].splitlines():
                if not line.startswith(prefix):
                    continue
                code = re.search(r"\(code (\d+)\)", line)
                if code and (int(code[1]) & 0xff) in (sqlite3.SQLITE_BUSY, sqlite3.SQLITE_LOCKED):
                    return line
            return None

        return wait_for(busy_line, f"SQLite BUSY/LOCKED diagnostic for {prefix}")


def check_http(fixture):
    rejected = fixture.post("unsupported", expected=422, agent=2, bound=False)
    assert rejected == {"error": "Assigned Agent is unavailable"}, rejected
    missing_parent = fixture.request("POST", "/tasks", 422, {
        "title": "orphan", "instruction": "Synthetic missing parent", "assigned_to": 1, "parent_task_id": 999,
    })
    assert missing_parent == {"error": "Parent task does not exist"}, missing_parent
    assert fixture.sql("SELECT task_id FROM tasks") == []
    assert fixture.sql("SELECT task_id FROM task_runs") == []
    assert list(fixture.control.glob("*.started")) == []

    task_id = fixture.post("normal")
    execution_id = fixture.check_started(task_id, "normal")
    fixture.release("normal")
    finished_at = fixture.check_finished(task_id, "normal", execution_id)
    assert fixture.runs(task_id) == []
    assert fixture.session_times() == (finished_at, finished_at)
    print(f"PASS unsupported 422 left no rows; POST → CLI → SQLite → GET preserved execution_id {execution_id}", flush=True)


def check_create_commit_lock(fixture):
    # A reader allows INSERT but blocks the outer COMMIT in rollback-journal mode.
    with closing(sqlite3.connect(fixture.database)) as reader:
        assert reader.execute("PRAGMA journal_mode").fetchone() == ("delete",)
        reader.execute("BEGIN")
        assert reader.execute("SELECT task_id FROM tasks").fetchall() == []
        rejected = fixture.post("commit-busy", expected=500, bound=False)
        assert rejected == {"error": "Task could not be saved"}, rejected
        fixture.wait_for_busy(0, "")

    accepted = []
    for title in ("after-lock", "next-task"):
        task_id = fixture.post(title, bound=False)
        accepted.append((task_id, title))
        # A 202 must already be visible on a separate connection, not just to Hub.
        assert fixture.sql("SELECT task_id,title FROM tasks ORDER BY task_id") == accepted
        execution_id = fixture.check_started(task_id, title, bound=False)
        fixture.release(title)
        fixture.check_finished(task_id, title, execution_id)

    assert accepted[0][0] != accepted[1][0]
    assert fixture.calls("commit-busy") == []
    assert all(len(fixture.calls(title)) == 1 for _, title in accepted)
    print("PASS failed POST commit rolled back; both subsequent IDs persisted and ran once", flush=True)


def check_claim_lock(fixture):
    blocker = fixture.post("claim-blocker", bound=False)
    blocker_execution = fixture.check_started(blocker, "claim-blocker", bound=False)
    target = fixture.post("claim-target")
    # The sole worker is occupied, so POST has committed the target before
    # it can attempt a claim. Releasing the worker under the lock forces BUSY.
    assert fixture.task(target) == (PENDING, None, None, None, None)
    assert fixture.get(target)["status"] == "PENDING" and fixture.calls("claim-target") == []

    with fixture.write_lock():
        after = len(fixture.log_text())
        fixture.release("claim-blocker")
        evidence = fixture.wait_for_busy(after, "Cannot mark task running")
        assert fixture.task(target) == (PENDING, None, None, None, None)
        assert fixture.get(target)["status"] == "PENDING"
        assert fixture.runs(target) == [] and fixture.calls("claim-target") == []

    execution_id = fixture.check_started(target, "claim-target")
    assert execution_id != blocker_execution
    fixture.release("claim-target")
    fixture.check_finished(target, "claim-target", execution_id)
    fixture.check_finished(blocker, "claim-blocker", blocker_execution)
    assert fixture.runs(target) == []
    print(f"PASS claim lock left target PENDING with no CLI; after unlock it ran once (execution_id {execution_id})", flush=True)
    print(f"     {evidence}", flush=True)


def check_claim_rejection(fixture, *, persist_failure=True):
    blocker = fixture.post("claim-gate")
    blocker_execution = fixture.check_started(blocker, "claim-gate")
    title = "rejected-claim"
    task_id = fixture.post(title)
    followup = fixture.post("after-claim-rejection")
    pending = fixture.task(task_id)
    assert pending == (PENDING, None, None, None, None), pending

    # Keep the sole Worker occupied until the accepted task and its fault are both committed.
    fixture.sql(f"""CREATE TRIGGER reject_claim BEFORE UPDATE OF task_status ON tasks
                    WHEN OLD.task_id={task_id} AND OLD.task_status={PENDING} AND NEW.task_status={RUNNING}
                    BEGIN SELECT RAISE(ABORT,'fixture rejects RUNNING'); END""")
    if not persist_failure:
        fixture.sql(f"""CREATE TRIGGER reject_start_failure BEFORE UPDATE OF task_status ON tasks
                        WHEN OLD.task_id={task_id} AND OLD.task_status={PENDING} AND NEW.task_status={FAILED}
                        BEGIN SELECT RAISE(ABORT,'fixture rejects FAILED'); END""")

    fixture.release("claim-gate")
    followup_execution = fixture.check_started(followup, "after-claim-rejection")
    view = fixture.get(task_id)
    assert view["status"] == ("FAILED" if persist_failure else "PENDING"), view
    assert view["result_summary"] is None and view["settlement_error"] is None, view
    prefix = "启动失败，CLI 尚未执行" + ("：" if persist_failure else "，失败状态未持久化：")
    assert view["error_summary"].startswith(prefix) and "fixture rejects RUNNING" in view["error_summary"], view
    fixture.check_rpc(task_id, view)
    if persist_failure:
        state, execution_id, result, error, _ = fixture.task(task_id)
        assert (state, execution_id, result, error) == (FAILED, None, None, view["error_summary"])
    else:
        assert fixture.task(task_id) == pending
        assert "fixture rejects FAILED" in fixture.log_text()
        # A later persisted state suppresses the process-local PENDING hint.
        fixture.sql("UPDATE tasks SET task_status=?,error_summary='external change' WHERE task_id=?",
                    (FINISHED, task_id))
        view = fixture.get(task_id)
        assert view["status"] == "FINISHED" and view["error_summary"] == "external change", view
        fixture.check_rpc(task_id, view)

    fixture.check_finished(blocker, "claim-gate", blocker_execution)
    fixture.release("after-claim-rejection")
    fixture.check_finished(followup, "after-claim-rejection", followup_execution)
    assert fixture.runs(task_id) == [] and fixture.calls(title) == []
    report = "persisted FAILED" if persist_failure else "kept PENDING and exposed the process-local error_summary"
    print(f"PASS permanent claim error after 202 {report} on the original ID via GET/RPC; "
          "zero CLI calls and no receipt; same-session follow-up ran", flush=True)


def check_unpersisted_claim_rejection(fixture):
    check_claim_rejection(fixture, persist_failure=False)


def check_claim_cleanup(fixture):
    blocker = fixture.post("cleanup-gate")
    gate_execution = fixture.check_started(blocker, "cleanup-gate")
    rejected = fixture.post("cleanup-rejected")
    next_task = fixture.post("cleanup-next")
    for task_id in (rejected, next_task):
        fixture.sql("INSERT INTO task_runs(task_id,execution_id,outcome) VALUES (?,91,1)", (task_id,))
    fixture.sql(f"""CREATE TRIGGER reject_cleanup BEFORE DELETE ON task_runs
                    WHEN OLD.task_id={rejected}
                    BEGIN SELECT RAISE(ABORT,'fixture rejects receipt cleanup'); END""")

    fixture.release("cleanup-gate")
    execution = fixture.check_started(next_task, "cleanup-next")
    fixture.check_finished(blocker, "cleanup-gate", gate_execution)
    state, generation, result, error, _ = fixture.task(rejected)
    assert (state, generation, result) == (FAILED, None, None)
    assert "fixture rejects receipt cleanup" in error
    assert fixture.runs(rejected) == [(91, 1)] and fixture.calls("cleanup-rejected") == []
    assert fixture.runs(next_task) == []
    fixture.release("cleanup-next")
    fixture.check_finished(next_task, "cleanup-next", execution)
    print("PASS failed receipt cleanup rolled back RUNNING and preserved the old receipt; "
          "the next claim cleaned only its own receipt before CLI execution", flush=True)


def check_claim_not_pending(fixture):
    blocker = fixture.post("not-pending-gate")
    blocker_execution = fixture.check_started(blocker, "not-pending-gate")
    title = "not-pending-target"
    task_id = fixture.post(title)
    followup = fixture.post("after-not-pending")
    previous_error = "external state before the claim"
    fixture.sql("UPDATE tasks SET task_status=?,error_summary=? WHERE task_id=?", (FAILED, previous_error, task_id))
    previous = fixture.task(task_id)
    expected = fixture.get(task_id)
    assert expected["status"] == "FAILED" and expected["error_summary"] == previous_error, expected

    fixture.release("not-pending-gate")
    followup_execution = fixture.check_started(followup, "after-not-pending")
    assert fixture.task(task_id) == previous and fixture.get(task_id) == expected
    fixture.check_rpc(task_id, expected)
    fixture.check_finished(blocker, "not-pending-gate", blocker_execution)
    fixture.release("after-not-pending")
    fixture.check_finished(followup, "after-not-pending", followup_execution)
    assert fixture.runs(task_id) == [] and fixture.calls(title) == []
    print("PASS NOT_PENDING claim preserved externally changed state and error; zero CLI calls and no receipt; "
          "same-session follow-up ran", flush=True)


def check_settlement_lock(fixture):
    task_id = fixture.post("settlement")
    execution_id = fixture.check_started(task_id, "settlement")
    running = fixture.task(task_id)

    with fixture.write_lock():
        after = len(fixture.log_text())
        fixture.release("settlement")
        evidence = fixture.wait_for_busy(after, f"TaskRepository: cannot update task {task_id}:")
        fixture.wait_for_busy(after, f"Cannot record unsettled run for task {task_id}:")
        assert fixture.task(task_id) == running
        assert fixture.get(task_id)["status"] == "RUNNING"
        assert fixture.runs(task_id) == [] and len(fixture.calls("settlement")) == 1

    fixture.check_finished(task_id, "settlement", execution_id)
    assert fixture.runs(task_id) == []
    print(f"PASS settlement lock retried only the write and preserved execution_id {execution_id} and one CLI call", flush=True)
    print(f"     {evidence}", flush=True)


def reject_terminal_update(fixture, task_id):
    fixture.sql(f"""CREATE TRIGGER reject_target_terminal BEFORE UPDATE OF task_status ON tasks
                    WHEN OLD.task_id={task_id} AND OLD.task_status=1 AND NEW.task_status=2
                    BEGIN SELECT RAISE(ABORT,'fixture blocks terminal task update'); END""")


def check_settlement_receipt(fixture):
    title = "blocked-terminal"
    task_id = fixture.post(title)
    execution_id = fixture.check_started(task_id, title)
    reject_terminal_update(fixture, task_id)
    running = fixture.task(task_id)
    session_times = fixture.session_times()
    fixture.release(title)
    wait_for(lambda: "fixture blocks terminal task update" in fixture.log_text(), "terminal UPDATE rejection")
    wait_for(lambda: fixture.runs(task_id), "independently persisted task_runs receipt")
    assert fixture.runs(task_id) == [(execution_id, 1)]
    assert fixture.task(task_id) == running
    view = fixture.get(task_id)
    assert view == {"task_id": task_id, "status": "RUNNING", "result_summary": None,
                    "error_summary": None, "settlement_error": "执行结束，未结算"}, view
    fixture.check_rpc(task_id, view)
    assert fixture.session_times() == session_times

    next_title = "after-terminal-rejection"
    next_task_id = fixture.post(next_title)
    next_execution_id = fixture.check_started(next_task_id, next_title)
    fixture.release(next_title)
    fixture.check_finished(next_task_id, next_title, next_execution_id)
    assert fixture.runs(task_id) == [(execution_id, 1)]
    assert len(fixture.calls(title)) == 1
    print("PASS rejected terminal UPDATE kept RUNNING, wrote one matching receipt and released the native session", flush=True)


def check_stale_execution(fixture):
    title = "stale-result"
    task_id = fixture.post(title)
    old_execution_id = fixture.check_started(task_id, title)
    session_times = fixture.session_times()
    newer_execution_id = old_execution_id + 4096
    fixture.sql("""UPDATE tasks SET task_status=2,execution_id=?,result_summary='Newer execution result',
                   error_summary='',updated_at=2,finished_at=2 WHERE task_id=?""", (newer_execution_id, task_id))
    newer_task = fixture.task(task_id)
    newer_view = fixture.get(task_id)
    assert newer_view["status"] == "FINISHED" and newer_view["result_summary"] == "Newer execution result"

    fixture.release(title)
    wait_for(lambda: f"Task {task_id} settlement matched no row" in fixture.log_text(), "stale completion rejection")
    assert fixture.task(task_id) == newer_task and fixture.get(task_id) == newer_view
    assert fixture.runs(task_id) == [] and len(fixture.calls(title)) == 1
    assert fixture.session_times() == session_times
    print("PASS old execution result matched no row and left the newer result, task_runs and session unchanged", flush=True)


def check_session_touch_failure(fixture):
    title = "touch-failure"
    task_id = fixture.post(title)
    execution_id = fixture.check_started(task_id, title)
    fixture.sql(f"""CREATE TRIGGER reject_session_touch BEFORE UPDATE OF updated_at,last_used_at ON agent_sessions
                    WHEN OLD.session_id={SESSION}
                    BEGIN SELECT RAISE(ABORT,'fixture blocks session timestamp update'); END""")
    session_times = fixture.session_times()
    fixture.release(title)
    wait_for(lambda: "fixture blocks session timestamp update" in fixture.log_text(), "session timestamp rejection")
    fixture.check_finished(task_id, title, execution_id)
    assert fixture.runs(task_id) == [] and fixture.session_times() == session_times
    print("PASS session touch rejection preserved the committed terminal result and did not rerun the CLI", flush=True)


def check_unknown_settlement(fixture, *, ignore_receipt=False):
    title = "no-settlement-receipt"
    task_id = fixture.post(title)
    fixture.check_started(task_id, title)
    reject_terminal_update(fixture, task_id)
    action = "IGNORE" if ignore_receipt else "ABORT,'fixture blocks settlement receipt'"
    fixture.sql(f"""CREATE TRIGGER reject_task_run BEFORE INSERT ON task_runs
                    WHEN NEW.task_id={task_id}
                    BEGIN SELECT RAISE({action}); END""")
    running = fixture.task(task_id)
    fixture.release(title)
    wait_for(lambda: f"Task {task_id} settlement failed and the run could not be recorded" in fixture.log_text(),
             "in-memory result-unknown hint")
    view = fixture.get(task_id)
    assert view["status"] == "RUNNING" and view["settlement_error"] == "结果未知", view
    fixture.check_rpc(task_id, view)
    assert fixture.task(task_id) == running and fixture.runs(task_id) == []
    assert len(fixture.calls(title)) == 1
    receipt = "zero-row receipt" if ignore_receipt else "rejected receipt"
    print(f"PASS rejected terminal UPDATE and {receipt} kept the result-unknown hint for this execution", flush=True)


def check_zero_row_settlement(fixture):
    check_unknown_settlement(fixture, ignore_receipt=True)


def check_database_startup(executable, temporary, schema, stub, runtime):
    missing_migrations = (
        ("003", "DROP TABLE task_runs", "no such table: task_runs"),
        ("004", "ALTER TABLE tasks DROP COLUMN execution_id", "no such column: execution_id"),
    )
    for mode in ("v1", "v2"):
        for migration, setup, cause in missing_migrations:
            fixture = Fixture(temporary / f"{mode}-missing-{migration}", schema, stub, runtime)
            fixture.sql(setup)
            args = [str(executable), str(fixture.database)]
            if mode == "v2":
                args = [str(executable), "serve", str(fixture.database), str(fixture.port), "1"]
            result = subprocess.run(
                args, env=fixture.env, cwd=fixture.workdir, stdin=subprocess.DEVNULL,
                capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=10,
            )
            assert result.returncode == 1, (result.returncode, result.stdout, result.stderr)
            assert "Cannot initialize TaskRepository" in result.stderr, result.stderr
            if mode == "v2":
                assert "Database initialization failed" in result.stderr, result.stderr
            assert f"migrations/{migration}_" in result.stderr and cause in result.stderr, result.stderr
            assert list(fixture.control.glob("*.started")) == []
            print(f"PASS {mode} missing migration {migration}: original SQLite cause reported", flush=True)


def check_v1(executable, fixture):
    title = "vone"
    fixture.sql("""INSERT INTO tasks (task_id,title,instruction,assigned_to,task_status,input_json,created_at,agent_session_id)
                   VALUES (1,?,'Synthetic V1 test',1,0,'{}',1,?)""", (title, SESSION))
    fixture.release(title)
    agents = fixture.sql("SELECT * FROM agents ORDER BY agent_id")
    result = subprocess.run(
        [str(executable), str(fixture.database), "1"], env=fixture.env, cwd=fixture.workdir,
        stdin=subprocess.DEVNULL, capture_output=True, text=True, encoding="utf-8",
        errors="replace", timeout=10,
    )
    assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
    state, execution_id, summary, error, finished_at = fixture.task(1)
    assert (state, execution_id, summary, error) == (FINISHED, None, f"Synthetic reply for {title}", "")
    assert fixture.session_times() == (finished_at, finished_at)
    assert fixture.sql("SELECT * FROM agents ORDER BY agent_id") == agents
    calls = fixture.calls(title)
    assert len(calls) == 1
    cwd, *arguments = calls[0].read_text(encoding="utf-8").splitlines()
    assert Path(cwd) == fixture.workspace
    assert arguments == ["--print", "--input-format", "text", "--output-format", "text",
                         "--model", MODEL, "--resume", NATIVE]
    print("PASS v1 valid schema executed fake CLI once without modifying agents", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent_hub", type=Path, help="path to the Windows agent_hub.exe")
    parser.add_argument("--schema", type=Path, default=Path("database/schema.sql"))
    parser.add_argument("--compiler", default="g++", help="MinGW C++ compiler executable")
    parser.add_argument("--runtime-dir", type=Path, action="append", default=[], help="additional executable DLL directory")
    parser.add_argument("--scratch-root", type=Path, help="optional existing directory for disposable fixtures")
    args = parser.parse_args()
    if os.name != "nt" or not __debug__:
        parser.error("Run with Windows Python without -O")
    compiler_path = shutil.which(args.compiler)
    if not compiler_path:
        parser.error(f"MinGW compiler was not found: {args.compiler}")
    compiler = Path(compiler_path).resolve(strict=True)
    runtime = [compiler.parent, *(path.resolve(strict=True) for path in args.runtime_dir)]
    if any((path / "qoderclicn.exe").exists() for path in runtime):
        parser.error("A real Qoder CLI was found in a test runtime directory")
    executable = args.agent_hub.resolve(strict=True)
    schema = args.schema.read_text(encoding="utf-8-sig")
    source = Path(__file__).resolve().with_name("qoder_http_stub.cpp")

    with tempfile.TemporaryDirectory(prefix="scheduler-http-", dir=args.scratch_root) as name:
        temporary = Path(name).resolve(strict=True)
        stub = temporary / "qoderclicn.exe"
        env = {**os.environ, "TMP": str(temporary), "TEMP": str(temporary)}
        subprocess.run([str(compiler), "-std=c++17", "-Wall", "-Wextra", "-static", str(source), "-o", str(stub)],
                       check=True, cwd=temporary, env=env, timeout=45)
        check_database_startup(executable, temporary, schema, stub, runtime)
        check_v1(executable, Fixture(temporary / "v1-valid", schema, stub, runtime))
        for check in (check_http, check_create_commit_lock, check_claim_lock, check_claim_rejection,
                      check_unpersisted_claim_rejection,
                      check_claim_cleanup, check_claim_not_pending, check_settlement_lock, check_settlement_receipt,
                      check_stale_execution,
                      check_session_touch_failure, check_unknown_settlement, check_zero_row_settlement):
            fixture = Fixture(temporary / check.__name__, schema, stub, runtime)
            with fixture.running(executable):
                check(fixture)


if __name__ == "__main__":
    main()
