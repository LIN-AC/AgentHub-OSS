"""Exercise legacy and SQLite Hub credentials using a local Qoder stand-in."""

import argparse
from contextlib import closing
import hashlib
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
import sys
import tempfile
import time


HOST = "127.0.0.1"
BEARER_PREFIX = "hub-fixture-bearer-"
WRITE_TASK = {"assigned_to": 1, "title": "must-not-run", "instruction": "Synthetic authorization check"}


def disposable_bearer():
    return BEARER_PREFIX + secrets.token_urlsafe(32)


def sha256(token):
    return hashlib.sha256(token.encode("ascii")).hexdigest()


def request(fixture, token, method, path, expected, data=None):
    headers = {}
    if token is not None:
        headers["Authorization"] = "Bearer " + token
    if data is not None:
        headers["Content-Type"] = "application/json"
        if not isinstance(data, bytes):
            data = json.dumps(data).encode("utf-8")
    with closing(http.client.HTTPConnection(HOST, fixture.port, timeout=4)) as connection:
        connection.request(method, path, data, headers)
        response = connection.getresponse()
        raw = response.read()
        assert BEARER_PREFIX.encode("ascii") not in raw, "bearer appeared in HTTP response"
        assert response.status == expected, (method, path, expected, response.status, raw)
        if expected == 204:
            assert raw == b"", raw
            return None
        return json.loads(raw.decode("utf-8"))


def task_get(task_id):
    return {"jsonrpc": "2.0", "method": "task.get", "id": "lookup", "params": {"task_id": task_id}}


def expect_rpc_view(fixture, token, task_id, view):
    result = request(fixture, token, "POST", "/rpc", 200, task_get(task_id))
    assert result == {"jsonrpc": "2.0", "id": "lookup", "result": view}, result


def expect_denied(fixture, token, method, path, expected, data=None):
    result = request(fixture, token, method, path, expected, data)
    assert "jsonrpc" not in result and isinstance(result["error"], str), result


def persisted(fixture):
    return tuple(fixture.sql(query) for query in (
        "SELECT * FROM tasks ORDER BY task_id",
        "SELECT * FROM task_dependencies ORDER BY task_id,prerequisite_task_id",
        "SELECT * FROM task_runs ORDER BY task_id,execution_id",
        "SELECT * FROM agents ORDER BY agent_id",
        "SELECT * FROM agent_sessions ORDER BY session_id",
        "SELECT * FROM sqlite_sequence ORDER BY name",
    ))


def set_cli_environment(fixture):
    fixture.env.update(QODER_API_KEY="fixture-qoder-login",
                       HTTPS_PROXY="http://127.0.0.1:9",
                       AGENT_HUB_TEST_UNICODE="猫-€-🚀")


def execute_task(fixture, title, reader=None):
    task_id = fixture.post(title)
    execution_id = fixture.check_started(task_id, title)
    running = fixture.get(task_id)
    expect_rpc_view(fixture, fixture.token, task_id, running)
    if reader is not None:
        expect_rpc_view(fixture, reader, task_id, running)
    fixture.release(title)
    fixture.check_finished(task_id, title, execution_id)

    check = (fixture.control / f"{title}.environment").read_text(encoding="ascii").splitlines()
    assert check == ["admin_removed=1", "config_removed=1", "login_preserved=1", "proxy_preserved=1",
                     "unicode_preserved=1"], check
    finished = fixture.get(task_id)
    expect_rpc_view(fixture, fixture.token, task_id, finished)
    if reader is not None:
        expect_rpc_view(fixture, reader, task_id, finished)
    return task_id


def check_optional(executable, fixture):
    assert "AGENT_HUB_CALLER_CONFIG" not in fixture.env
    fixture.sql("DROP TABLE auth_credentials")
    fixture.sql("DROP TABLE auth_principals")
    set_cli_environment(fixture)
    with fixture.running(executable):
        task_id = execute_task(fixture, "auth-optional")
        expect_denied(fixture, None, "POST", "/rpc", 401, task_get(task_id))
        expect_denied(fixture, "unconfigured-reader", "POST", "/rpc", 401, task_get(task_id))
    print("PASS absent caller config preserves admin REST/RPC and rejects an unconfigured caller", flush=True)


def write_config(path, digest, permissions):
    path.write_text(json.dumps({"token_sha256": digest, "permissions": permissions}), encoding="utf-8")


def check_configured(executable, fixture):
    fixture.env["AGENT_HUB_AUTH_MODE"] = "legacy"
    reader = disposable_bearer()
    assert reader != fixture.token
    reader_hash = sha256(reader)
    config = fixture.database.parent / "caller read scope \u732b.json"
    write_config(config, reader_hash, ["task.get"])
    fixture.env["AGENT_HUB_CALLER_CONFIG"] = str(config)
    set_cli_environment(fixture)

    with fixture.running(executable):
        task_id = execute_task(fixture, "auth-configured", reader)
        before = persisted(fixture)
        calls = sorted(fixture.control.glob("*.started"))
        assert len(calls) == 1
        expect_denied(fixture, reader, "GET", f"/tasks/{task_id}", 403)
        expect_denied(fixture, reader, "POST", "/tasks", 403, WRITE_TASK)
        expect_denied(fixture, reader, "POST", "/tasks", 403, b"{broken-json")
        expect_denied(fixture, None, "POST", "/tasks", 401, WRITE_TASK)
        expect_denied(fixture, "wrong-token", "GET", f"/tasks/{task_id}", 401)
        for token in (None, "wrong-token", reader_hash):
            expect_denied(fixture, token, "POST", "/rpc", 401, task_get(task_id))

        dag = {"jsonrpc": "2.0", "method": "task.submitDag", "id": "dag",
               "params": {"tasks": [{"key": "blocked", **WRITE_TASK}]}}
        for token in (fixture.token, reader):
            result = request(fixture, token, "POST", "/rpc", 200, dag)
            assert result["jsonrpc"] == "2.0" and result["id"] == "dag" and result["error"]["code"] == -32003, result
        notification = {key: value for key, value in dag.items() if key != "id"}
        request(fixture, reader, "POST", "/rpc", 204, notification)

        assert persisted(fixture) == before and sorted(fixture.control.glob("*.started")) == calls
        expect_rpc_view(fixture, reader, task_id, fixture.get(task_id))
        logs = fixture.log.read_bytes()
        assert fixture.token.encode("ascii") not in logs and reader.encode("ascii") not in logs, "bearer appeared in logs"
    print("PASS independent read token can query RPC only; forbidden DAG submissions leave all rows unchanged",
          flush=True)
    print("PASS CLI omits both Hub variables and preserves login, proxy and Unicode values; parent admin remains usable",
          flush=True)


def check_invalid_configs(executable, fixture):
    root = fixture.database.parent
    bad_json = root / "broken.json"
    bad_json.write_text('{"token_sha256":', encoding="utf-8")
    bad_digest = root / "bad-digest.json"
    write_config(bad_digest, "not-a-sha256", ["task.get"])
    bad_permissions = root / "bad-permissions.json"
    write_config(bad_permissions, sha256(secrets.token_hex(24)), ["task.submitDag"])
    conflict = root / "admin-digest.json"
    write_config(conflict, sha256(fixture.token), ["task.get"])
    command = [executable, "serve", fixture.database, str(fixture.port), "1"]
    before = persisted(fixture)
    for path in (root / "missing.json", bad_json, bad_digest, bad_permissions, conflict):
        env = {**fixture.env, "AGENT_HUB_CALLER_CONFIG": str(path)}
        process = subprocess.run(command, cwd=fixture.workdir, env=env, capture_output=True, timeout=6)
        assert process.returncode != 0 and b"HTTP listening" not in process.stdout, path.name
        assert b"caller" in process.stderr.lower(), f"{path.name}: no caller-config diagnostic"
        assert fixture.token.encode("ascii") not in process.stdout + process.stderr, "bearer appeared in logs"
    assert persisted(fixture) == before and not list(fixture.control.glob("*.started"))
    print("PASS missing/malformed caller files, invalid digest/permission and the admin digest fail startup", flush=True)


def expect_startup_denied(executable, fixture, case):
    command = [executable, "serve", fixture.database, str(fixture.port), "1"]
    process = subprocess.run(command, cwd=fixture.workdir, env=fixture.env, capture_output=True, timeout=6)
    assert BEARER_PREFIX.encode("ascii") not in process.stdout + process.stderr, "bearer appeared in startup diagnostics"
    assert process.returncode != 0 and b"HTTP listening" not in process.stdout and process.stderr, case
    print(f"PASS startup refused {case} before listening", flush=True)


def check_invalid_modes(executable, fixture):
    for mode in ("", "unknown", "SQLite", " sqlite"):
        fixture.env["AGENT_HUB_AUTH_MODE"] = mode
        expect_startup_denied(executable, fixture, f"explicit auth mode {mode!r}")


def add_principal(fixture, principal_id, role, *, disabled=False):
    fixture.sql("INSERT INTO auth_principals (principal_id, role, disabled) VALUES (?, ?, ?)",
                (principal_id, role, disabled))


def add_credential(fixture, credential_id, principal_id, token, *, created_at=1, expires_at=None, revoked_at=None):
    digest = hashlib.sha256(token.encode("ascii")).digest()
    fixture.sql("""INSERT INTO auth_credentials
                   (credential_id, principal_id, token_sha256, created_at, expires_at, revoked_at)
                   VALUES (?, ?, ?, ?, ?, ?)""", (credential_id, principal_id, digest, created_at, expires_at, revoked_at))


def check_unicode_database(executable, fixture):
    from windows_scheduler_http import check_v1

    # The directory is representable in CP936; the filename also requires a surrogate pair.
    directory = fixture.workdir / "中文 目录"
    directory.mkdir()
    fixture.database = fixture.database.rename(directory / "任务 🚀.sqlite3")
    check_v1(executable, fixture)
    relative = fixture.database.relative_to(fixture.workdir)
    result = subprocess.run([executable, relative], cwd=fixture.workdir, env=fixture.env,
                            stdin=subprocess.DEVNULL, capture_output=True, timeout=10)
    assert result.returncode == 0, result.stderr

    fixture.env["AGENT_HUB_AUTH_MODE"] = "sqlite"
    fixture.env.pop("AGENT_HUB_TOKEN")
    add_principal(fixture, 1, "admin")
    add_credential(fixture, 1, 1, fixture.token)
    set_cli_environment(fixture)
    with fixture.running(executable):
        assert fixture.get(1)["status"] == "FINISHED"
        task_id = execute_task(fixture, "auth-unicode")
        assert task_id != 1
    assert fixture.sql("SELECT title FROM tasks ORDER BY task_id") == [("vone",), ("auth-unicode",)]
    assert list(directory.iterdir()) == [fixture.database]
    print("PASS V1 and SQLite-authenticated V2 share one Unicode database with spaces", flush=True)


def check_invalid_sqlite_database(executable, fixture, migration):
    fixture.env["AGENT_HUB_AUTH_MODE"] = "sqlite"
    fixture.sql("DROP TABLE auth_credentials")
    fixture.sql("DROP TABLE auth_principals")
    expect_startup_denied(executable, fixture, "missing SQLite auth tables")
    with closing(sqlite3.connect(fixture.database)) as db:
        db.executescript(migration)
    fixture.sql("ALTER TABLE auth_principals RENAME COLUMN role TO invalid_role")
    expect_startup_denied(executable, fixture, "incompatible SQLite auth table")
    fixture.sql("ALTER TABLE auth_principals RENAME COLUMN invalid_role TO role")
    expect_startup_denied(executable, fixture, "empty SQLite auth tables")

    add_principal(fixture, 1, "task_reader")
    add_credential(fixture, 1, 1, disposable_bearer())
    add_principal(fixture, 2, "admin", disabled=True)
    add_credential(fixture, 2, 2, disposable_bearer())
    add_principal(fixture, 3, "admin")
    add_credential(fixture, 3, 3, disposable_bearer(), expires_at=2)
    add_credential(fixture, 4, 3, disposable_bearer(), revoked_at=2)
    expect_startup_denied(executable, fixture, "reader and disabled, expired or revoked admin credentials")

    add_credential(fixture, 5, 3, disposable_bearer())
    with closing(sqlite3.connect(fixture.database)) as db, db:
        db.execute("PRAGMA ignore_check_constraints=ON")
        db.execute("UPDATE auth_credentials SET token_sha256=? WHERE credential_id=1", (b"\x00" * 31,))
    expect_startup_denied(executable, fixture, "invalid stored digest despite a valid admin")


def check_sqlite_rotation(executable, fixture):
    legacy = fixture.token
    admin, reader, successor, disabled, expired = (disposable_bearer() for _ in range(5))
    config = fixture.database.parent / "legacy config ignored in sqlite mode.json"
    config.write_text('{"token_sha256":', encoding="utf-8")
    fixture.env.update(AGENT_HUB_AUTH_MODE="sqlite", AGENT_HUB_CALLER_CONFIG=str(config))
    fixture.token = admin
    set_cli_environment(fixture)
    add_principal(fixture, 1, "admin")
    add_principal(fixture, 2, "task_reader")
    add_principal(fixture, 3, "admin", disabled=True)
    add_credential(fixture, 1, 1, admin)
    add_credential(fixture, 2, 2, reader)
    add_credential(fixture, 3, 3, disabled)
    add_credential(fixture, 4, 1, expired, expires_at=2)

    with fixture.running(executable):
        task_id = execute_task(fixture, "auth-sqlite", reader)
        view = fixture.get(task_id)
        before = persisted(fixture)
        calls = sorted(fixture.control.glob("*.started"))
        expect_denied(fixture, reader, "GET", f"/tasks/{task_id}", 403)
        expect_denied(fixture, reader, "POST", "/tasks", 403, WRITE_TASK)
        expect_denied(fixture, legacy, "POST", "/tasks", 401, WRITE_TASK)
        for token in (None, legacy, successor, disabled, expired, sha256(reader)):
            expect_denied(fixture, token, "POST", "/rpc", 401, task_get(task_id))
        assert persisted(fixture) == before and sorted(fixture.control.glob("*.started")) == calls

        now = int(time.time())
        with closing(sqlite3.connect(fixture.database)) as db, db:
            db.execute("""INSERT INTO auth_credentials (credential_id, principal_id, token_sha256, created_at)
                          VALUES (5, 1, ?, ?)""", (hashlib.sha256(successor.encode("ascii")).digest(), now))
            db.execute("UPDATE auth_credentials SET revoked_at=? WHERE credential_id=1", (now,))
            db.execute("UPDATE auth_principals SET role='admin' WHERE principal_id=2")

        expect_rpc_view(fixture, admin, task_id, view)
        expect_denied(fixture, successor, "POST", "/rpc", 401, task_get(task_id))
        expect_denied(fixture, reader, "GET", f"/tasks/{task_id}", 403)
    assert BEARER_PREFIX.encode("ascii") not in fixture.log.read_bytes(), "bearer appeared in pre-rotation logs"

    # Restart against the same database with a fresh socket and a new CLI task.
    (fixture.control / "abort").unlink()
    with closing(socket.socket(socket.AF_INET, socket.SOCK_STREAM)) as probe:
        probe.bind((HOST, 0))
        fixture.port = probe.getsockname()[1]
    fixture.token = successor
    with fixture.running(executable):
        expect_denied(fixture, admin, "GET", f"/tasks/{task_id}", 401)
        expect_denied(fixture, legacy, "POST", "/rpc", 401, task_get(task_id))
        assert request(fixture, reader, "GET", f"/tasks/{task_id}", 200) == view
        expect_rpc_view(fixture, successor, task_id, view)
        execute_task(fixture, "auth-rotated")
    assert BEARER_PREFIX.encode("ascii") not in fixture.log.read_bytes(), "bearer appeared in post-rotation logs"
    print("PASS SQLite-only authentication and permissions; restart applied credential rotation, revocation and role update",
          flush=True)
    print("PASS fake CLI environment, prompt and arguments excluded bearers; server logs contained no bearers", flush=True)


def check_sqlite_expiry(executable, fixture):
    fixture.env.pop("AGENT_HUB_TOKEN")
    fixture.env["AGENT_HUB_AUTH_MODE"] = "sqlite"
    admin, reader = disposable_bearer(), disposable_bearer()
    add_principal(fixture, 1, "admin")
    add_principal(fixture, 2, "task_reader")
    expiry = int(time.time()) + 6
    add_credential(fixture, 1, 1, admin, expires_at=expiry)
    add_credential(fixture, 2, 2, reader)
    unknown_task = task_get(1)
    with fixture.running(executable):
        reply = request(fixture, admin, "POST", "/rpc", 200, unknown_task)
        assert reply["error"]["code"] == -32004, reply
        time.sleep(max(0, expiry - time.time()) + 0.05)
        expect_denied(fixture, admin, "POST", "/rpc", 401, unknown_task)
        reply = request(fixture, reader, "POST", "/rpc", 200, unknown_task)
        assert reply["error"]["code"] == -32004, reply
    assert BEARER_PREFIX.encode("ascii") not in fixture.log.read_bytes(), "bearer appeared in expiration logs"
    print("PASS existing listener expired its admin credential against the wall clock while reader RPC remained live",
          flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent_hub", type=Path)
    parser.add_argument("--repo", type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--scratch-root", type=Path, help="existing directory for temporary fixtures")
    args = parser.parse_args()
    compiler_name = shutil.which(args.compiler)
    if not __debug__ or not compiler_name:
        parser.error("Run with a C++17 compiler and without -O")
    compiler = Path(compiler_name).resolve(strict=True)
    stub_name = "qoderclicn.exe" if os.name == "nt" else "qoderclicn"
    executable = args.agent_hub.resolve(strict=True)
    repo = args.repo.resolve(strict=True)
    schema = (repo / "database/schema.sql").read_text(encoding="utf-8-sig")
    migration = (repo / "migrations/006_auth_credentials.sql").read_text(encoding="utf-8-sig")
    sys.path.insert(0, str(repo / "tests"))
    from windows_scheduler_http import Fixture

    class AuthorizationFixture(Fixture):
        def log_text(self):
            return re.sub(re.escape(BEARER_PREFIX) + r"[A-Za-z0-9_-]+", "[redacted]", super().log_text())

        def request(self, method, path, expected, data=None):
            return request(self, self.token, method, path, expected, data)

    with tempfile.TemporaryDirectory(dir=args.scratch_root, prefix="hub-auth-") as path:
        temporary = Path(path).resolve(strict=True)
        stub = temporary / stub_name
        source = Path(__file__).resolve().with_name("qoder_http_stub.cpp")
        env = {**os.environ, "TMP": str(temporary), "TEMP": str(temporary)}
        link_flags = ["-static"] if os.name == "nt" else []
        subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", *link_flags, source, "-o", stub],
                       check=True, cwd=temporary, env=env, timeout=60)
        for check in (check_optional, check_configured, check_invalid_configs, check_invalid_modes,
                      check_sqlite_rotation, check_sqlite_expiry, check_invalid_sqlite_database, check_unicode_database):
            fixture = AuthorizationFixture(temporary / check.__name__, schema, stub, [compiler.parent])
            fixture.token = disposable_bearer()
            fixture.env["AGENT_HUB_TOKEN"] = fixture.token
            selected = shutil.which(stub_name, path=fixture.env["PATH"])
            if not selected or not Path(selected).samefile(stub):
                raise RuntimeError("Fixture PATH did not select the local Qoder stub")
            if check is check_invalid_sqlite_database:
                check(executable, fixture, migration)
            else:
                check(executable, fixture)


if __name__ == "__main__":
    main()
