"""Exercise task.submitDag on Windows with a temporary database and fake Qoder."""

import argparse
from contextlib import closing
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import tempfile

from hub_authorization_http import add_credential, add_principal, disposable_bearer, persisted, request
from windows_scheduler_http import FAILED, FINISHED, PENDING, RUNNING, SESSION, Fixture, wait_for
from windows_task_rpc import check_error, expect_result, get_request, wire


def task(key, title, **fields):
    return {"key": key, "title": title, "instruction": "Synthetic DAG instruction", "assigned_to": 1, **fields}


def submission(tasks, request_id="submit"):
    return {"jsonrpc": "2.0", "method": "task.submitDag", "id": request_id, "params": {"tasks": tasks}}


def configure_sqlite_admin(fixture):
    legacy = fixture.token
    fixture.token, reader = disposable_bearer(), disposable_bearer()
    fixture.env["AGENT_HUB_AUTH_MODE"] = "sqlite"
    add_principal(fixture, 1, "admin")
    add_principal(fixture, 2, "task_reader")
    add_credential(fixture, 1, 1, fixture.token)
    add_credential(fixture, 2, 2, reader)
    return legacy, reader


def enable_submission(fixture):
    fixture.sql("UPDATE hub_dag_settings SET submit_enabled=1 WHERE id=1")
    assert fixture.sql("SELECT submit_enabled FROM hub_dag_settings WHERE id=1") == [(1,)]


def no_tasks_or_calls(fixture, before):
    assert persisted(fixture) == before, "rejected submission changed stored tasks, edges or execution records"
    assert not list(fixture.control.glob("*.started")), "rejected submission reached the fake CLI"


def check_disabled(fixture):
    before = persisted(fixture)
    check_error(wire(fixture, submission([task("root", "disabled-dag")])), -32005, "submit")
    no_tasks_or_calls(fixture, before)


def check_disabled_fixtures(executable, make_fixture, migration):
    fixture = make_fixture("fresh-disabled")
    configure_sqlite_admin(fixture)
    assert fixture.sql("SELECT submit_enabled FROM hub_dag_settings WHERE id=1") == [(0,)]
    with fixture.running(executable):
        check_disabled(fixture)

    fixture = make_fixture("pre-migration")
    fixture.sql("DROP TABLE hub_dag_settings")
    configure_sqlite_admin(fixture)
    with fixture.running(executable):
        check_disabled(fixture)
    with closing(sqlite3.connect(fixture.database)) as db:
        db.executescript(migration)
    assert fixture.sql("SELECT submit_enabled FROM hub_dag_settings WHERE id=1") == [(0,)]
    print("PASS fresh schema, pre-007 database and migration default keep DAG submission disabled", flush=True)


def check_admission(executable, make_fixture):
    valid = submission([task("root", "must-not-run")])
    malformed = {**valid, "params": {"tasks": None}}
    fixture = make_fixture("legacy-denial")
    enable_submission(fixture)
    before = persisted(fixture)
    with fixture.running(executable):
        for payload in (valid, malformed):
            check_error(wire(fixture, payload), -32003, "submit")
        no_tasks_or_calls(fixture, before)

    fixture = make_fixture("sqlite-denial")
    legacy, reader = configure_sqlite_admin(fixture)
    enable_submission(fixture)
    before = persisted(fixture)
    notice = {key: value for key, value in valid.items() if key != "id"}
    with fixture.running(executable):
        error = wire(fixture, valid, 401, authorization=legacy)
        assert "jsonrpc" not in error and "error" in error, error
        for payload in (valid, malformed):
            check_error(wire(fixture, payload, authorization=reader), -32003, "submit")
        wire(fixture, notice, 204)
        get_notice = {"jsonrpc": "2.0", "method": "task.get", "params": {"task_id": 1}}
        wire(fixture, [notice, get_notice, notice], 204)
        replies = wire(fixture, [get_request(1, "query"), notice, valid, {**valid, "id": None}])
        assert len(replies) == 3, replies
        check_error(replies[0], -32004, "query")
        check_error(replies[1], -32600, "submit")
        check_error(replies[2], -32600, None)
        no_tasks_or_calls(fixture, before)
    print("PASS legacy/admin/reader restrictions and JSON-RPC batch and notification handling leave no work",
          flush=True)


def check_validation(fixture):
    other_session = SESSION + 1
    fixture.sql("INSERT INTO agent_sessions (session_id, agent_id, external_session_id) VALUES (?,2,'other-agent')",
                (other_session,))
    root = task("root", "validation-root")
    graph = [
        [],
        [{**root, "key": ""}],
        [{**root, "key": 7}],
        [root, task("root", "duplicate-key")],
        [root, task("child", "unknown-reference", depends_on=["foreign"])],
        [task("root", "self-cycle", depends_on=["root"])],
        [task("root", "cycle-root", depends_on=["child"]), task("child", "cycle-child", depends_on=["root"])],
    ]
    bad_fields = (
        {"depends_on": None}, {"depends_on": "root"}, {"depends_on": [None]},
        {"assigned_to": True}, {"assigned_to": 2}, {"assigned_to": 999}, {"title": " "}, {"instruction": ""},
        {"input_json": "string"}, {"agent_session_id": 999}, {"agent_session_id": other_session}, {"agent_session_id": 0},
        {"parent_task_id": None}, {"created_by": 1}, {"task_id": 2},
    )
    graph.extend([root, {**task("child", "invalid-child"), **fields}] for fields in bad_fields)
    graph.append([root, {key: value for key, value in task("child", "missing-title").items() if key != "title"}])
    bad_params = [None, 1, {}, [], {"tasks": None}, {"tasks": [root], "extra": True},
                  *({"tasks": tasks} for tasks in graph)]

    before = persisted(fixture)
    for index, params in enumerate(bad_params):
        request = {**submission([]), "id": index, "params": params}
        check_error(wire(fixture, request), -32602, index)
    missing_params = {key: value for key, value in submission([], "missing-params").items() if key != "params"}
    check_error(wire(fixture, missing_params), -32602, "missing-params")
    # Form the raw JSON directly so the test does not depend on Python's recursion limit.
    deep = submission([{**root, "input_json": "array-placeholder"}], "too-deep")
    body = json.dumps(deep).encode("ascii").replace(b'"array-placeholder"', b"[" * 1000 + b"0" + b"]" * 1000)
    check_error(wire(fixture, body), -32602, "too-deep")
    no_tasks_or_calls(fixture, before)
    print("PASS invalid params, fields, agent/session, foreign dependencies and cycles add no tasks or edges", flush=True)


def check_duplicate_fields(fixture):
    root = json.dumps(task("root", "duplicate-root")).encode("ascii")
    child = json.dumps(task("child", "duplicate-child")).encode("ascii")
    prefix = b'{"tasks":[' + root + b',' + child[:-1] + b','
    duplicate_params = {
        "duplicate-dependency-member": prefix + b'"depends_on":["root"],"depends_on":[]}]}',
        "escaped-dependency-member": prefix + br'"depends_on":["root"],"depends\u005fon":[]}]}',
        "duplicate-title": prefix + b'"title":"changed-title"}]}',
        "duplicate-input": prefix + b'"input_json":{"item":1},"input_json":{"item":2}}]}',
        "duplicate-nested-input": prefix + b'"input_json":[{"item":1,"item":2}]}]}',
        "duplicate-tasks": b'{"tasks":[' + root + b'],"tasks":[' + child + b']}',
    }
    before = persisted(fixture)
    for name, params in duplicate_params.items():
        payload = {**submission([], name), "params": "params-placeholder"}
        body = json.dumps(payload).encode("ascii").replace(b'"params-placeholder"', params)
        check_error(wire(fixture, body), -32602, name)

    body = json.dumps(submission([task("root", "duplicate-root")], "duplicate-params")).encode("ascii")
    body = body[:-1] + b',"params":{"tasks":[' + child + b']}}'
    check_error(wire(fixture, body), -32600, "duplicate-params")
    no_tasks_or_calls(fixture, before)
    print("PASS repeated DAG members, including escaped equivalent names, leave no tasks, edges or CLI calls",
          flush=True)


def check_rollback(fixture):
    fixture.sql("""CREATE TRIGGER reject_later_dag_edge BEFORE INSERT ON task_dependencies
                    WHEN EXISTS (SELECT 1 FROM task_dependencies)
                    BEGIN SELECT RAISE(ABORT,'fixture blocks second dependency'); END""")
    before = persisted(fixture)
    dag = [task("root", "rollback-root"), task("first", "rollback-first", depends_on=["root"]),
           task("second", "rollback-second", depends_on=["root"])]
    error = check_error(wire(fixture, submission(dag)), -32603, "submit")["error"]
    assert error == {"code": -32603, "message": "Internal error"}, error
    no_tasks_or_calls(fixture, before)
    fixture.sql("DROP TRIGGER reject_later_dag_edge")
    print("PASS failure writing a later edge rolls back all rows and the first edge, with no CLI dispatch", flush=True)


def check_input_number_text(fixture):
    input_json = (b'{ "integer": 18446744073709551617, "decimal": -0.123456789012345678901, '
                  b'"overflow": 1e400, "spelling": -0.0e+0004 }')
    expected = input_json.replace(b" ", b"")
    for title in ("rest-number-text", "dag-number-text"):
        (fixture.control / f"{title}.capture-prompt").touch()
        entry = task("numbers", title, input_json="input-placeholder")
        if title.startswith("rest"):
            del entry["key"]
            body = json.dumps(entry).encode("ascii").replace(b'"input-placeholder"', input_json)
            reply = request(fixture, fixture.token, "POST", "/tasks", 202, body)
            task_id = reply["task_id"]
            assert reply == {"task_id": task_id, "status": "PENDING"}, reply
        else:
            body = json.dumps(submission([entry])).encode("ascii").replace(b'"input-placeholder"', input_json)
            reply = wire(fixture, body)
            task_id = reply["result"]["tasks"][0]["task_id"]
            assert reply == {"jsonrpc": "2.0", "id": "submit", "result": {"tasks": [
                {"key": "numbers", "task_id": task_id}
            ]}}, reply
        assert fixture.sql("SELECT CAST(input_json AS BLOB) FROM tasks WHERE task_id=?", (task_id,)) == [(expected,)]
        execution_id = fixture.check_started(task_id, title, bound=False)
        captured = fixture.calls(title)[0].with_suffix(".prompt").read_bytes()
        assert captured.endswith(b"\n\nInput JSON\n" + expected), captured
        fixture.release(title)
        fixture.check_finished(task_id, title, execution_id)
    print("PASS REST and DAG preserve identical large integer, decimal and exponent text in SQLite and CLI stdin",
          flush=True)


def accept_tasks(fixture, tasks, request_id):
    reply = wire(fixture, submission(tasks, request_id))
    accepted = reply["result"]["tasks"]
    assert reply == {"jsonrpc": "2.0", "id": request_id, "result": {"tasks": accepted}}, reply
    assert len(tasks) == len(accepted), reply
    ids = []
    for entry, record in zip(tasks, accepted):
        task_id = record["task_id"]
        assert type(task_id) is int and task_id > 0 and record == {"key": entry["key"], "task_id": task_id}, record
        assert fixture.sql("SELECT title FROM tasks WHERE task_id=?", (task_id,)) == [(entry["title"],)]
        ids.append(task_id)
    assert len(set(ids)) == len(ids), reply
    return ids


def check_committed_success(fixture):
    tasks = [task("review", "dag-review", depends_on=["构建", "构建"], input_json=["synthetic"]),
             task("构建", "dag-build", agent_session_id=SESSION, input_json={"kind": "synthetic"})]
    child, parent = accept_tasks(fixture, tasks, None)
    root_execution = fixture.check_started(parent, "dag-build")
    view = fixture.get(child)
    assert view["status"] == "PENDING" and fixture.calls("dag-review") == []
    expect_result(fixture, child, "submitted-dag-child", view)
    assert fixture.sql("SELECT task_id,prerequisite_task_id FROM task_dependencies") == [(child, parent)]

    # A reader blocks COMMIT in rollback-journal mode after the CLI has returned.
    with closing(sqlite3.connect(fixture.database)) as db:
        db.execute("BEGIN")
        db.execute("SELECT task_id FROM tasks").fetchall()
        after = len(fixture.log_text())
        fixture.release("dag-build")
        fixture.wait_for_busy(after, "Cannot save task result:")
        assert fixture.task(parent)[0] == RUNNING and fixture.task(child)[0] == PENDING
        assert fixture.sql("SELECT task_id,prerequisite_task_id FROM task_dependencies") == [(child, parent)]
        assert fixture.calls("dag-review") == []

    child_execution = fixture.check_started(child, "dag-review", bound=False)
    assert fixture.task(parent)[0] == FINISHED
    assert fixture.sql("SELECT task_id FROM task_dependencies") == []
    fixture.check_finished(parent, "dag-build", root_execution)
    fixture.release("dag-review")
    fixture.check_finished(child, "dag-review", child_execution)
    print("PASS id:null accepted ordered persisted IDs; dependent CLI starts after committed success", flush=True)


def check_failed_parent(fixture):
    parent, child = accept_tasks(fixture, [task("root", "failed-root"),
                                          task("review", "blocked-review", depends_on=["root"])], "failure")
    fixture.check_started(parent, "failed-root", bound=False)
    (fixture.control / "failed-root.fail").touch()
    fixture.release("failed-root")
    wait_for(lambda: fixture.get(parent)["status"] == "FAILED", "failed parent settlement")
    assert fixture.task(parent)[0] == FAILED
    assert fixture.get(child)["status"] == "PENDING"
    assert fixture.sql("SELECT task_id,prerequisite_task_id FROM task_dependencies") == [(child, parent)]

    followup = fixture.post("rest-after-dag")
    execution = fixture.check_started(followup, "rest-after-dag")
    fixture.release("rest-after-dag")
    fixture.check_finished(followup, "rest-after-dag", execution)
    assert fixture.task(child)[0] == PENDING
    assert fixture.sql("SELECT task_id,prerequisite_task_id FROM task_dependencies") == [(child, parent)]
    assert len(fixture.calls("failed-root")) == 1 and fixture.calls("blocked-review") == []
    print("PASS failed upstream remains FAILED, blocks its child, and allows independent REST work", flush=True)


def run_v1(executable, fixture, task_id=None):
    args = [executable, fixture.database]
    if task_id is not None:
        args.append(str(task_id))
    return subprocess.run(args, cwd=fixture.workdir, env=fixture.env, stdin=subprocess.DEVNULL,
                          capture_output=True, timeout=12)


def seed_v1(fixture):
    fixture.sql("""INSERT INTO tasks (task_id,title,instruction,assigned_to,task_status,input_json,created_at)
                   VALUES (1,'vone-root','Synthetic V1 root',1,0,'{}',1),
                          (2,'vone-child','Synthetic V1 child',1,0,'{}',1)""")
    fixture.release("vone-root")
    fixture.release("vone-child")


def check_v1(executable, make_fixture):
    for mode in ("enabled", "old-edges"):
        fixture = make_fixture(f"v1-{mode}")
        seed_v1(fixture)
        if mode == "enabled":
            enable_submission(fixture)
        else:
            fixture.sql("DROP TABLE hub_dag_settings")
            fixture.sql("INSERT INTO task_dependencies(task_id,prerequisite_task_id) VALUES (2,1)")
        before = persisted(fixture)
        for task_id in (None, 1):
            result = run_v1(executable, fixture, task_id)
            diagnostic = (result.stdout + result.stderr).lower()
            reason = b"dag" if mode == "enabled" else b"dependenc"
            assert result.returncode != 0 and b"v1" in diagnostic and reason in diagnostic, (mode, diagnostic)
            no_tasks_or_calls(fixture, before)

    fixture = make_fixture("v1-old-no-edges")
    fixture.sql("DROP TABLE hub_dag_settings")
    seed_v1(fixture)
    for task_id in (1, None):
        result = run_v1(executable, fixture, task_id)
        assert result.returncode == 0, result.stderr
        assert fixture.task(1)[0] == FINISHED
        assert fixture.task(2)[0] == (PENDING if task_id else FINISHED)
    assert len(fixture.calls("vone-root")) == len(fixture.calls("vone-child")) == 1
    print("PASS both V1 entry forms reject enabled or edge-bearing databases; pre-007 with no edges still runs",
          flush=True)


def check_imported_ids(executable, make_fixture):
    alias = (1 << 32) + 1  # Unchecked SQLite int reads used to map this row to ID 1.
    for value in (alias, 0, -1):
        fixture = make_fixture(f"v1-task-id-{value}")
        seed_v1(fixture)
        fixture.sql("UPDATE tasks SET task_status=?, result_summary='keep', execution_id=77 WHERE task_id=1",
                    (FINISHED,))
        fixture.sql("UPDATE tasks SET task_id=? WHERE task_id=2", (value,))
        before = persisted(fixture)
        for task_id in (None, 1):
            result = run_v1(executable, fixture, task_id)
            assert result.returncode != 0 and b"Cannot initialize TaskRepository" in result.stderr, result.stderr
            no_tasks_or_calls(fixture, before)

    fixture = make_fixture("invalid-agent-id")
    seed_v1(fixture)
    fixture.sql("UPDATE agents SET agent_id=? WHERE agent_id=2", (alias,))
    before = persisted(fixture)
    result = run_v1(executable, fixture)
    assert result.returncode != 0 and b"Cannot initialize AgentRepository" in result.stderr, result.stderr
    with fixture.log.open("wb") as log:
        result = subprocess.run([executable, "serve", fixture.database, str(fixture.port)], cwd=fixture.workdir,
                                env=fixture.env, stdin=subprocess.DEVNULL, stdout=log, stderr=log, timeout=12)
    assert result.returncode != 0 and "Cannot initialize AgentRepository" in fixture.log_text()
    assert "HTTP listening" not in fixture.log_text()
    no_tasks_or_calls(fixture, before)

    for owner in (alias, 1.5, 0):
        fixture = make_fixture(f"invalid-session-owner-{owner}")
        seed_v1(fixture)
        fixture.sql("""INSERT INTO agent_sessions (session_id,agent_id,external_session_id,workspace,created_at,updated_at)
                       VALUES (?,1,'valid-binding',?,1,1)""", (SESSION + 1, str(fixture.workspace)))
        fixture.sql("UPDATE tasks SET agent_session_id=?, execution_id=77 WHERE task_id=1", (SESSION,))
        fixture.sql("UPDATE tasks SET agent_session_id=? WHERE task_id=2", (SESSION + 1,))
        fixture.sql("UPDATE agent_sessions SET agent_id=? WHERE session_id=?", (owner, SESSION))
        before = persisted(fixture)
        with fixture.running(executable):
            fixture.post("bad-owner", expected=422)
        no_tasks_or_calls(fixture, before)

        # The unrelated bad binding must not prevent V1 from executing a selected, valid task.
        result = run_v1(executable, fixture, 2)
        assert result.returncode == 0, result.stderr
        good = fixture.task(2)
        assert good[0] == FINISHED and len(fixture.calls("vone-child")) == 1
        assert fixture.task(1) == (PENDING, 77, None, None, None) and not fixture.calls("vone-root")
        assert fixture.session_times() == (1, None)
        sessions = fixture.sql("SELECT * FROM agent_sessions ORDER BY session_id")
        assert fixture.sql("SELECT updated_at,last_used_at FROM agent_sessions WHERE session_id=?",
                           (SESSION + 1,)) == [(good[4], good[4])]

        # Conversely, rejecting the bad task must not change the completed task or either binding.
        result = run_v1(executable, fixture, 1)
        assert result.returncode != 0 and b"Agent session not found" in result.stderr, result.stderr
        assert fixture.task(1)[0] == FAILED and not fixture.calls("vone-root")
        assert fixture.task(2) == good and len(fixture.calls("vone-child")) == 1
        assert fixture.sql("SELECT * FROM agent_sessions ORDER BY session_id") == sessions
    print("PASS imported task, agent and session-owner IDs cannot alias another row or launch a CLI", flush=True)


def check_v1_session_touch(executable, make_fixture):
    fixture = make_fixture("v1-session-touch")
    seed_v1(fixture)
    fixture.sql("UPDATE tasks SET agent_session_id=?", (SESSION,))
    fixture.sql("""CREATE TRIGGER reject_touch BEFORE UPDATE OF updated_at, last_used_at ON agent_sessions
                   BEGIN SELECT RAISE(ABORT,'session touch rejected'); END""")
    result = run_v1(executable, fixture, 1)
    assert result.returncode == 0 and b"session touch rejected" in result.stderr, result.stderr
    assert fixture.task(1)[0] == FINISHED and len(fixture.calls("vone-root")) == 1

    fixture.sql("DROP TRIGGER reject_touch")
    fixture.sql("""CREATE TRIGGER rebind AFTER UPDATE OF task_status ON tasks WHEN NEW.task_status=2
                   BEGIN UPDATE agent_sessions SET external_session_id='replacement'; END""")
    result = run_v1(executable, fixture, 2)
    assert result.returncode == 0 and fixture.task(2)[0] == FINISHED, result.stderr
    assert len(fixture.calls("vone-child")) == 1 and fixture.session_times() == (1, None)
    assert fixture.sql("SELECT external_session_id FROM agent_sessions") == [("replacement",)]
    print("PASS V1 session timestamp failure and rebinding preserve finished tasks and the new binding", flush=True)


def check_valid_id_limits(executable, make_fixture):
    fixture = make_fixture("valid-id-limits")
    maximum = (1 << 31) - 1
    session = (1 << 32) + SESSION
    fixture.sql("UPDATE agents SET agent_id=? WHERE agent_id=1", (maximum,))
    fixture.sql("UPDATE agent_sessions SET session_id=?, agent_id=? WHERE session_id=?", (session, maximum, SESSION))
    fixture.sql("""INSERT INTO tasks (task_id,title,instruction,assigned_to,task_status,input_json,created_at,agent_session_id)
                   VALUES (?,'vone-upper','Synthetic V1 task',?,0,'{}',1,?)""", (maximum - 1, maximum, session))
    fixture.release("vone-upper")
    result = run_v1(executable, fixture, maximum - 1)
    assert result.returncode == 0 and fixture.task(maximum - 1)[0] == FINISHED, result.stderr
    assert len(fixture.calls("vone-upper")) == 1
    with fixture.running(executable):
        title = "vtwo-upper"
        response = fixture.request("POST", "/tasks", 202, {"title": title, "instruction": "Synthetic V2 task",
                                                           "assigned_to": maximum, "agent_session_id": session})
        assert response["task_id"] == maximum
        execution_id = fixture.check_started(maximum, title)
        assert execution_id > maximum
        fixture.release(title)
        fixture.check_finished(maximum, title, execution_id)
    print("PASS positive 32-bit boundary IDs and larger 64-bit session/execution IDs remain intact", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent_hub", type=Path)
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--scratch-root", type=Path, help="existing directory for temporary fixtures")
    parser.add_argument("--phase", choices=("v1", "rpc", "all"), default="all")
    args = parser.parse_args()
    compiler_name = shutil.which(args.compiler)
    if os.name != "nt" or not __debug__ or not compiler_name:
        parser.error("Run on Windows with MinGW and without -O")
    compiler = Path(compiler_name).resolve(strict=True)
    if (compiler.parent / "qoderclicn.exe").exists():
        parser.error("Compiler runtime directory contains a real Qoder executable")
    executable = args.agent_hub.resolve(strict=True)
    tests = Path(__file__).resolve().parent
    schema = (tests.parent / "database/schema.sql").read_text(encoding="utf-8-sig")
    migration = (tests.parent / "migrations/007_dag_submission.sql").read_text(encoding="utf-8-sig")

    with tempfile.TemporaryDirectory(dir=args.scratch_root, prefix="task-submit-dag-") as path:
        directory = Path(path).resolve()
        stub = directory / "qoderclicn.exe"
        env = {**os.environ, "TMP": str(directory), "TEMP": str(directory)}
        subprocess.run([compiler, "-std=c++17", "-static", tests / "qoder_http_stub.cpp", "-o", stub],
                       check=True, cwd=directory, env=env, timeout=60)

        def make_fixture(name):
            return Fixture(directory / name, schema, stub, [compiler.parent])

        if args.phase in ("v1", "all"):
            check_v1(executable, make_fixture)
            check_imported_ids(executable, make_fixture)
            check_v1_session_touch(executable, make_fixture)
            check_valid_id_limits(executable, make_fixture)
        if args.phase in ("rpc", "all"):
            check_disabled_fixtures(executable, make_fixture, migration)
            check_admission(executable, make_fixture)
            fixture = make_fixture("sqlite-enabled")
            configure_sqlite_admin(fixture)
            enable_submission(fixture)
            assert fixture.sql("PRAGMA journal_mode=DELETE") == [("delete",)]
            with fixture.running(executable):
                check_validation(fixture)
                check_duplicate_fields(fixture)
                check_rollback(fixture)
                check_committed_success(fixture)
                check_failed_parent(fixture)
                check_input_number_text(fixture)


if __name__ == "__main__":
    main()
