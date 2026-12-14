"""Exercise authenticated task.get over HTTP using disposable Windows fixtures.

From the repository root, run:
    python tests/windows_task_rpc.py path/to/agent_hub.exe
Requires Python 3 with SQLite and a MinGW compiler for the existing local CLI stub.
"""

import argparse
from contextlib import closing
import http.client
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile


HOST = "127.0.0.1"
RUNNING_ID = 31
LEGACY_TEXT_ID = 32
NOT_FOUND = -32004


def wire(fixture, data, status=200, *, method="POST", authorization=True):
    headers = {"Content-Type": "application/json; charset=utf-8"}
    if authorization is True:
        headers["Authorization"] = "Bearer " + fixture.token
    elif authorization is not False:
        headers["Authorization"] = "Bearer " + authorization
    if not isinstance(data, bytes):
        data = json.dumps(data, ensure_ascii=False, allow_nan=False).encode("utf-8")
    with closing(http.client.HTTPConnection(HOST, fixture.port, timeout=4)) as connection:
        connection.request(method, "/rpc", data, headers)
        response = connection.getresponse()
        body = response.read()
        assert response.status == status, (method, status, response.status, body, data)
        if status == 204:
            assert body == b"" and response.getheader("Content-Length") is None, body
            return None
        assert response.getheader("Content-Type", "").split(";", 1)[0] == "application/json", body
        return json.loads(body.decode("utf-8"))


def get_request(task_id, request_id):
    return {"jsonrpc": "2.0", "method": "task.get", "id": request_id, "params": {"task_id": task_id}}


def check_error(reply, code, request_id):
    assert isinstance(reply, dict) and set(reply) == {"jsonrpc", "error", "id"} and reply["jsonrpc"] == "2.0", reply
    assert reply["id"] == request_id and type(reply["id"]) is type(request_id), reply
    assert reply["error"]["code"] == code and isinstance(reply["error"]["message"], str), reply
    return reply


def expect_error(fixture, request, code, request_id):
    return check_error(wire(fixture, request), code, request_id)


def expect_result(fixture, task_id, request_id, task_view):
    reply = wire(fixture, get_request(task_id, request_id))
    assert reply == {"jsonrpc": "2.0", "id": request_id, "result": task_view}, reply
    assert type(reply["id"]) is type(request_id), reply


def check_protocol(fixture, task_id):
    malformed = b'{"jsonrpc":"2.0","method":'
    for authorization in (False, "wrong-token"):
        error = wire(fixture, malformed, 401, authorization=authorization)
        assert isinstance(error["error"], str) and "jsonrpc" not in error, error
    wrong_verb = wire(fixture, get_request(task_id, 1), 405, method="GET")
    assert isinstance(wrong_verb["error"], str) and "jsonrpc" not in wrong_verb, wrong_verb
    expect_error(fixture, malformed, -32700, None)
    valid = json.dumps(get_request(task_id, "trailing")).encode("utf-8")
    expect_error(fixture, valid + b"\x00trailing", -32700, None)

    expect_error(fixture, [], -32600, None)
    expect_error(fixture, {}, -32600, None)
    expect_error(fixture, {**get_request(task_id, "version"), "jsonrpc": "1.0"}, -32600, "version")
    expect_error(fixture, {**get_request(task_id, 82), "method": 42}, -32600, 82)
    expect_error(fixture, get_request(task_id, True), -32600, None)
    expect_error(fixture, get_request(task_id, {"ambiguous": "id"}), -32600, None)
    for params in (None, 1, True, "scalar"):
        expect_error(fixture, {**get_request(task_id, "scalar"), "params": params}, -32600, "scalar")

    title = {"jsonrpc": "2.0", "method": "task.get", "id": 9}
    expect_error(fixture, title, -32602, 9)
    for params in ([], [task_id], {}, {"wrong": task_id}, {"task_id": task_id, "extra": 1}):
        expect_error(fixture, {**title, "params": params}, -32602, 9)
    for invalid_id in (None, True, str(task_id), 1.0, -1, 0, 2147483648, 4294967296):
        expect_error(fixture, get_request(invalid_id, f"invalid-{invalid_id}"), -32602, f"invalid-{invalid_id}")
    expect_error(fixture, b'{"jsonrpc":"2.0","method":"task.get","id":7,"params":{"task_id":1e0}}', -32602, 7)
    expect_error(fixture, get_request(2147483647, "not-found"), NOT_FOUND, "not-found")

    for payload in (
        {"jsonrpc": "2.0", "method": "task.get", "params": {"task_id": task_id}},
        {"jsonrpc": "2.0", "method": "task.get", "params": []},
        {"jsonrpc": "2.0", "method": "unknown.notification"},
    ):
        wire(fixture, payload, 204)
    expect_error(fixture, {"jsonrpc": "2.0", "method": "task.get", "params": None}, -32600, None)
    print("PASS transport authentication/method, parse and envelope errors, params, missing task and notifications", flush=True)


def check_batch(fixture, task_id, task_view):
    first = get_request(task_id, "first")
    notification = {"jsonrpc": "2.0", "method": "task.get", "params": {"task_id": task_id}}
    unknown = {"jsonrpc": "2.0", "method": "task.submit", "id": "unknown", "params": {}}
    invalid = {**get_request(task_id, 17), "params": []}
    last = get_request(task_id, None)
    result = wire(fixture, [notification, first, 42, unknown, invalid, notification, last])
    assert isinstance(result, list) and len(result) == 5, result
    assert result[0] == {"jsonrpc": "2.0", "id": "first", "result": task_view}, result
    check_error(result[1], -32600, None)
    check_error(result[2], -32601, "unknown")
    check_error(result[3], -32602, 17)
    assert result[4] == {"jsonrpc": "2.0", "id": None, "result": task_view}, result
    wire(fixture, [notification, {"jsonrpc": "2.0", "method": "unknown.notification"}], 204)
    print("PASS mixed batch preserves reply order, omits notifications and returns 204 for an all-notification batch",
          flush=True)


def seed(fixture):
    fixture.sql("""INSERT INTO tasks(task_id,title,instruction,task_status,input_json,created_at,execution_id)
                   VALUES (?,'historical-running','fixture',1,'{}',1,901)""", (RUNNING_ID,))
    fixture.sql("INSERT INTO task_runs(task_id,execution_id,outcome) VALUES (?,901,1)", (RUNNING_ID,))
    fixture.sql("""INSERT INTO tasks(task_id,title,instruction,task_status,input_json,created_at,result_summary)
                   VALUES (?,'historical-finished','fixture',2,'{}',1,CAST(? AS TEXT))""",
                (LEGACY_TEXT_ID, b"prefix\xe2\x82"))


def persisted(fixture):
    with closing(sqlite3.connect(fixture.database)) as db:
        # Preserve raw legacy TEXT bytes in the read-only mutation snapshot.
        db.text_factory = bytes
        return tuple(db.execute(query).fetchall() for query in (
            "SELECT * FROM tasks ORDER BY task_id",
            "SELECT * FROM task_runs ORDER BY task_id,execution_id",
            "SELECT * FROM task_dependencies ORDER BY task_id,prerequisite_task_id",
            "SELECT * FROM agents ORDER BY agent_id",
            "SELECT * FROM agent_sessions ORDER BY session_id",
            "SELECT * FROM sqlite_sequence ORDER BY name",
        ))


def check_read_only(fixture, task_id):
    before_db = persisted(fixture)
    before_calls = sorted(fixture.control.glob("*.started"))
    task_params = {"assigned_to": 1, "title": "rpc-must-not-write", "instruction": "Synthetic write attempt",
                   "task_id": task_id}
    for method in ("task.submit", "task.batch", "task.submit_batch", "task.cancel", "task.update", "task.delete"):
        expect_error(fixture, {"jsonrpc": "2.0", "method": method, "id": method, "params": task_params},
                     -32601, method)
    wire(fixture, {"jsonrpc": "2.0", "method": "task.submit", "params": task_params}, 204)
    expect_result(fixture, task_id, "after-write-attempts", fixture.get(task_id))
    assert persisted(fixture) == before_db, "write methods changed the fixture database"
    assert sorted(fixture.control.glob("*.started")) == before_calls and len(before_calls) == 1
    print("PASS write-method requests and notification left every application row and CLI count unchanged", flush=True)


def check_database_error(fixture, finished_id, finished_view, running_view):
    before = persisted(fixture)
    fixture.sql("ALTER TABLE task_runs RENAME TO unavailable_rpc_task_runs")
    try:
        assert fixture.sql("SELECT name FROM sqlite_schema WHERE name='task_runs'") == []
        reply = expect_error(fixture, get_request(RUNNING_ID, "sqlite-error"), -32603, "sqlite-error")
        assert reply["error"] == {"code": -32603, "message": "Internal error"}, reply

        expect_result(fixture, finished_id, "service-still-alive", finished_view)
        wire(fixture, {"jsonrpc": "2.0", "method": "task.get", "params": {"task_id": RUNNING_ID}}, 204)
    finally:
        fixture.sql("ALTER TABLE unavailable_rpc_task_runs RENAME TO task_runs")
    expect_result(fixture, RUNNING_ID, "database-restored", running_view)
    assert persisted(fixture) == before
    print("PASS real SQLite query error was generic -32603; the same server answered later requests", flush=True)


def check_rpc(fixture):
    task_id = fixture.post("legacy-http")
    execution_id = fixture.check_started(task_id, "legacy-http")
    expect_result(fixture, task_id, "while-running", fixture.get(task_id))
    fixture.release("legacy-http")
    fixture.check_finished(task_id, "legacy-http", execution_id)
    finished_view = fixture.get(task_id)

    for request_id in (0, "query 猫 🚀", "escaped\u0000id", 4294967296, 18446744073709551615, 1.5, None):
        expect_result(fixture, task_id, request_id, finished_view)
    running_view = fixture.get(RUNNING_ID)
    assert running_view["status"] == "RUNNING" and running_view["settlement_error"] == "执行结束，未结算"
    expect_result(fixture, RUNNING_ID, "unsettled", running_view)

    legacy_view = fixture.get(LEGACY_TEXT_ID)
    assert legacy_view["result_summary"] == "prefix\ufffd\ufffd", legacy_view
    expect_result(fixture, LEGACY_TEXT_ID, "legacy-utf8", legacy_view)
    print("PASS legacy REST POST/GET and RPC return identical task views, including stored invalid UTF-8", flush=True)

    check_protocol(fixture, task_id)
    check_batch(fixture, task_id, finished_view)
    check_read_only(fixture, task_id)
    check_database_error(fixture, task_id, finished_view, running_view)
    assert len(list(fixture.control.glob("*.started"))) == 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent_hub", type=Path, help="path to the Windows agent_hub.exe")
    parser.add_argument("--repo", type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--scratch-root", type=Path, help="existing directory for temporary fixtures")
    args = parser.parse_args()
    compiler_name = shutil.which(args.compiler)
    if os.name != "nt" or not __debug__ or not compiler_name:
        parser.error("Run on Windows with MinGW and without -O")
    compiler = Path(compiler_name).resolve(strict=True)
    runtime = [compiler.parent]
    if (compiler.parent / "qoderclicn.exe").exists():
        parser.error("Compiler runtime directory contains a real Qoder executable")
    executable = args.agent_hub.resolve(strict=True)
    worktree = args.repo.resolve(strict=True)
    tests = worktree / "tests"
    schema = (worktree / "database/schema.sql").read_text(encoding="utf-8-sig")
    sys.path.insert(0, str(tests))
    from windows_scheduler_http import Fixture

    with tempfile.TemporaryDirectory(dir=args.scratch_root, prefix="task-rpc-") as path:
        directory = Path(path).resolve(strict=True)
        stub = directory / "qoderclicn.exe"
        env = {**os.environ, "TMP": str(directory), "TEMP": str(directory)}
        subprocess.run([compiler, "-std=c++17", "-static", tests / "qoder_http_stub.cpp", "-o", stub],
                       check=True, cwd=directory, env=env, timeout=60)
        fixture = Fixture(directory / "rpc", schema, stub, runtime)
        seed(fixture)
        with fixture.running(executable):
            check_rpc(fixture)


if __name__ == "__main__":
    main()
