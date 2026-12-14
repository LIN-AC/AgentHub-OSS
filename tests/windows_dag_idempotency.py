"""Check durable task.submitDag replay against a disposable Windows Hub and fake Qoder."""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import sqlite3
import subprocess
import tempfile
from threading import Barrier

from hub_authorization_http import add_credential, add_principal, disposable_bearer
from windows_scheduler_http import FINISHED, PENDING, SESSION, Fixture, wait_for
from windows_task_rpc import check_error, wire
from windows_task_submit_dag import accept_tasks, configure_sqlite_admin, enable_submission, submission, task


MISSING = object()
KEY = "shared-key"


def keyed(tasks, request_id, *, key=KEY, scope=MISSING):
    envelope = submission(tasks, request_id)
    envelope["params"]["idempotency_key"] = key
    if scope is not MISSING:
        envelope["params"]["idempotency_scope"] = scope
    if isinstance(tasks, bytes):
        envelope["params"]["tasks"] = "raw-tasks-placeholder"
        return json.dumps(envelope, ensure_ascii=False).encode("utf-8").replace(b'"raw-tasks-placeholder"', tasks, 1)
    return envelope


def receipt(reply, request_id, keys, replayed):
    rows = reply["result"]["tasks"]
    assert reply == {"jsonrpc": "2.0", "id": request_id, "result": {"tasks": rows, "replayed": replayed}}, reply
    assert reply["result"]["replayed"] is replayed, reply
    assert [row["key"] for row in rows] == keys, rows
    ids = [row["task_id"] for row in rows]
    assert all(type(task_id) is int and task_id > 0 for task_id in ids) and len(ids) == len(set(ids)), rows
    assert rows == [{"key": key, "task_id": task_id} for key, task_id in zip(keys, ids)], rows
    return ids


def probe(fixture, tasks, request_id, *, authorization=True):
    reply = wire(fixture, keyed(tasks, request_id, scope=None), authorization=authorization)
    scope = reply["result"]["idempotency_scope"]
    assert re.fullmatch(r"[0-9a-f]{32}:[1-9][0-9]*", scope), scope
    assert reply == {"jsonrpc": "2.0", "id": request_id, "result": {"idempotency_scope": scope}}, reply
    return scope


def check_concurrent_and_conflicts(fixture):
    input_json = b'{"integer":18446744073709551617,"decimal":-0.123456789012345678901}'
    root = json.dumps(task("root", "concurrent-root", input_json="input-placeholder")).encode("ascii")
    root = root.replace(b'"input-placeholder"', input_json)
    child = json.dumps(task("child", "concurrent-child", depends_on=["root"])).encode("ascii")
    tasks = b"[" + root + b"," + child + b"]"
    barrier = Barrier(2)

    def submit(request_id):
        barrier.wait(timeout=5)
        return wire(fixture, keyed(tasks, request_id))

    with ThreadPoolExecutor(max_workers=2) as pool:
        first, second = list(pool.map(submit, ("first", "second")))
    assert {first["result"]["replayed"], second["result"]["replayed"]} == {True, False}, (first, second)
    root_id, child_id = receipt(first, "first", ["root", "child"], first["result"]["replayed"])
    assert receipt(second, "second", ["root", "child"], not first["result"]["replayed"]) == [root_id, child_id]
    assert fixture.sql("SELECT COUNT(*) FROM tasks") == [(2,)]
    assert fixture.sql("SELECT fingerprint FROM task_dag_receipts") == [(hashlib.sha256(tasks).hexdigest(),)]
    assert fixture.sql("SELECT task_id,prerequisite_task_id FROM task_dependencies") == [(child_id, root_id)]
    assert fixture.sql("SELECT CAST(input_json AS BLOB) FROM tasks WHERE task_id=?", (root_id,)) == [(input_json,)]

    root_execution = fixture.check_started(root_id, "concurrent-root", bound=False)
    assert fixture.task(child_id)[0] == PENDING and fixture.calls("concurrent-child") == []
    outside = keyed(b"\r\n " + tasks + b" \t", "outside")
    assert receipt(wire(fixture, outside), "outside", ["root", "child"], True) == [root_id, child_id]
    variants = {
        "inner-whitespace": b"[ " + tasks[1:],
        "number-spelling": tasks.replace(b"-0.123456789012345678901", b"-0.1234567890123456789010"),
        "task-order": b"[" + child + b"," + root + b"]",
        "field-order": root.replace(b'{"key": "root", "title": "concurrent-root",',
                                    b'{"title": "concurrent-root", "key": "root",', 1),
    }
    variants["field-order"] = b"[" + variants["field-order"] + b"," + child + b"]"
    for name, changed in variants.items():
        assert changed != tasks, name
        check_error(wire(fixture, keyed(changed, name)), -32006, name)
    assert fixture.sql("SELECT COUNT(*) FROM tasks") == [(2,)]
    assert fixture.sql("SELECT task_id FROM task_dag_receipt_tasks ORDER BY position") == [(root_id,), (child_id,)]

    fixture.release("concurrent-root")
    child_execution = fixture.check_started(child_id, "concurrent-child", bound=False)
    assert fixture.task(root_id)[0] == FINISHED
    fixture.release("concurrent-child")
    fixture.check_finished(root_id, "concurrent-root", root_execution)
    fixture.check_finished(child_id, "concurrent-child", child_execution)
    print("PASS concurrent same-key requests record one DAG and dispatch each task once; raw tasks changes conflict", flush=True)


def check_scope(fixture, second_admin, reader):
    first_tasks = [task("same", "first-principal")]
    second_tasks = [task("same", "second-principal")]
    first_scope = probe(fixture, first_tasks, "scope-one")
    second_scope = probe(fixture, second_tasks, "scope-two", authorization=second_admin)
    database_id, principal = first_scope.split(":")
    assert principal == "1" and second_scope == database_id + ":3", (first_scope, second_scope)
    assert fixture.sql("SELECT COUNT(*) FROM tasks") == [(0,)]
    check_error(wire(fixture, keyed(first_tasks, "reader-scope", scope=None), authorization=reader), -32003, "reader-scope")
    check_error(wire(fixture, keyed(first_tasks, "wrong-principal", scope=first_scope), authorization=second_admin),
                -32007, "wrong-principal")
    other_database = ("0" if database_id[0] != "0" else "1") + database_id[1:] + ":1"
    check_error(wire(fixture, keyed(first_tasks, "wrong-database", scope=other_database)), -32007, "wrong-database")
    for invalid in ("", "é", "x" * 129, None, 1):
        check_error(wire(fixture, keyed(first_tasks, "invalid-key", key=invalid)), -32602, "invalid-key")
    assert fixture.sql("SELECT COUNT(*) FROM tasks") == [(0,)]

    scoped_key = " \t\x00\x7f" + "x" * 124
    first_id, = receipt(wire(fixture, keyed(first_tasks, "first", key=scoped_key, scope=first_scope)),
                        "first", ["same"], False)
    second_id, = receipt(wire(fixture, keyed(second_tasks, "second", key=scoped_key, scope=second_scope),
                              authorization=second_admin),
                         "second", ["same"], False)
    assert first_id != second_id
    assert fixture.sql("SELECT principal_id,idempotency_key FROM task_dag_receipts ORDER BY principal_id") == [
        (1, scoped_key), (3, scoped_key)
    ]
    for task_id, title in ((first_id, "first-principal"), (second_id, "second-principal")):
        execution = fixture.check_started(task_id, title, bound=False)
        fixture.release(title)
        fixture.check_finished(task_id, title, execution)
    print("PASS scope probes do not mutate; wrong scopes and invalid keys are rejected; administrators isolate keys", flush=True)
    return first_scope


def check_receipt_rollback(fixture):
    tasks = [task("root", "receipt-rollback-root"), task("child", "receipt-rollback-child", depends_on=["root"])]
    fixture.sql("""CREATE TRIGGER reject_second_receipt_task BEFORE INSERT ON task_dag_receipt_tasks
                    WHEN EXISTS (SELECT 1 FROM task_dag_receipt_tasks)
                    BEGIN SELECT RAISE(ABORT,'fixture blocks second receipt task'); END""")
    reply = check_error(wire(fixture, keyed(tasks, "write-fails")), -32603, "write-fails")
    assert "fixture blocks" not in reply["error"]["message"], reply
    for table in ("tasks", "task_dependencies", "task_dag_receipts", "task_dag_receipt_tasks"):
        assert fixture.sql(f"SELECT COUNT(*) FROM {table}") == [(0,)], table
    assert not list(fixture.control.glob("*.started"))

    fixture.sql("DROP TRIGGER reject_second_receipt_task")
    root_id, child_id = receipt(wire(fixture, keyed(tasks, "recover")), "recover", ["root", "child"], False)
    root_execution = fixture.check_started(root_id, "receipt-rollback-root", bound=False)
    fixture.release("receipt-rollback-root")
    child_execution = fixture.check_started(child_id, "receipt-rollback-child", bound=False)
    fixture.release("receipt-rollback-child")
    fixture.check_finished(root_id, "receipt-rollback-root", root_execution)
    fixture.check_finished(child_id, "receipt-rollback-child", child_execution)
    print("PASS failing a later receipt row rolls back receipt, tasks and edges and leaves the key reusable", flush=True)


def check_restart(executable, fixture):
    tasks = [task("root", "restart-root", agent_session_id=SESSION),
             task("child", "restart-child", depends_on=["root"])]
    with fixture.running(executable):
        blocker_id = fixture.post("restart-blocker", bound=False)
        fixture.check_started(blocker_id, "restart-blocker", bound=False)
        original_scope = probe(fixture, tasks, "scope-before")
        ids = receipt(wire(fixture, keyed(tasks, "initial", scope=original_scope)), "initial", ["root", "child"], False)
        assert all(fixture.task(task_id)[0] == PENDING for task_id in ids)
        assert fixture.calls("restart-root") == fixture.calls("restart-child") == []

    # The prior process was terminated with the worker occupied and the accepted DAG still unclaimed.
    fixture.release("restart-blocker")
    fixture.control.joinpath("abort").unlink()
    old_admin = fixture.token
    fixture.token = disposable_bearer()
    fixture.sql("UPDATE auth_credentials SET revoked_at=2 WHERE credential_id=1")
    add_credential(fixture, 3, 1, fixture.token)
    fixture.sql("UPDATE agent_sessions SET agent_id=2 WHERE session_id=?", (SESSION,))
    with fixture.running(executable):
        wire(fixture, keyed(tasks, "old-token"), 401, authorization=old_admin)
        assert probe(fixture, tasks, "scope-after") == original_scope
        check_error(wire(fixture, keyed(tasks, "new-key-invalid-session", key="new-key")), -32602, "new-key-invalid-session")
        assert receipt(wire(fixture, keyed(tasks, "rotated", scope=original_scope)), "rotated", ["root", "child"], True) == ids
        # The fence checks the sole worker is available without redispatching the old DAG.
        fence_id = fixture.post("restart-fence", bound=False)
        fence_execution = fixture.check_started(fence_id, "restart-fence", bound=False)
        fixture.release("restart-fence")
        fixture.check_finished(fence_id, "restart-fence", fence_execution)
        assert all(fixture.task(task_id)[0] == PENDING for task_id in ids)
        assert fixture.calls("restart-root") == fixture.calls("restart-child") == []

    fixture.control.joinpath("abort").unlink()
    fixture.sql("UPDATE agents SET enabled=0 WHERE agent_id=1")
    with fixture.running(executable):
        check_error(wire(fixture, keyed(tasks, "new-key-disabled-agent", key="new-key")), -32602, "new-key-disabled-agent")
        assert receipt(wire(fixture, keyed(tasks, "disabled-agent")), "disabled-agent", ["root", "child"], True) == ids
        assert fixture.sql("SELECT COUNT(*) FROM task_dag_receipts") == [(1,)]
        assert fixture.sql("SELECT task_id,prerequisite_task_id FROM task_dependencies") == [(ids[1], ids[0])]
    print("PASS restart and credential rotation preserve original IDs before mutable eligibility checks without redispatch", flush=True)


def check_migration(executable, fixture, migration):
    fixture.sql("DROP TABLE task_dag_receipt_tasks")
    fixture.sql("DROP TABLE task_dag_receipts")
    fixture.sql("DROP TABLE hub_dag_idempotency")
    title = "pre-migration-keyless"
    tasks = [task("legacy", title)]
    with fixture.running(executable):
        check_error(wire(fixture, keyed(tasks, "missing-schema")), -32603, "missing-schema")
        check_error(wire(fixture, keyed(tasks, "missing-schema-probe", scope=None)), -32603, "missing-schema-probe")
        assert fixture.sql("SELECT COUNT(*) FROM tasks") == [(0,)]
        assert not list(fixture.control.glob("*.started"))
        fixture.release(title)
        legacy_id, = accept_tasks(fixture, tasks, "keyless")
        execution = wait_for(lambda: fixture.task(legacy_id)[1], "keyless task execution ID")
        fixture.check_finished(legacy_id, title, execution)

    with closing(sqlite3.connect(fixture.database)) as db:
        db.executescript(migration)
    assert fixture.sql("SELECT task_id,title FROM tasks") == [(legacy_id, title)]
    [(database_id,)] = fixture.sql("SELECT database_id FROM hub_dag_idempotency WHERE id=1")
    assert re.fullmatch(r"[0-9a-f]{32}", database_id), database_id
    assert fixture.sql("SELECT COUNT(*) FROM task_dag_receipts") == [(0,)]
    print("PASS before migration keyed requests fail closed and keyless submissions work; offline migration preserves tasks", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent_hub", type=Path)
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--scratch-root", type=Path, help="existing directory for temporary fixtures")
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
    migration = (tests.parent / "migrations/008_dag_idempotency.sql").read_text(encoding="utf-8-sig")

    with tempfile.TemporaryDirectory(dir=args.scratch_root, prefix="dag-idempotency-") as temporary:
        directory = Path(temporary).resolve()
        stub = directory / "qoderclicn.exe"
        env = {**os.environ, "TMP": str(directory), "TEMP": str(directory)}
        subprocess.run([compiler, "-std=c++17", "-static", tests / "qoder_http_stub.cpp", "-o", stub],
                       check=True, cwd=directory, env=env, timeout=60)

        def make_fixture(name):
            fixture = Fixture(directory / name, schema, stub, [compiler.parent])
            _, reader = configure_sqlite_admin(fixture)
            enable_submission(fixture)
            return fixture, reader

        for scenario in (check_concurrent_and_conflicts, check_receipt_rollback):
            fixture, _ = make_fixture(scenario.__name__)
            with fixture.running(executable):
                scenario(fixture)
        fixture, reader = make_fixture("scope")
        other = disposable_bearer()
        add_principal(fixture, 3, "admin")
        add_credential(fixture, 3, 3, other)
        with fixture.running(executable):
            previous_scope = check_scope(fixture, other, reader)
        foreign, _ = make_fixture("foreign-database")
        add_credential(foreign, 3, 1, fixture.token)
        with foreign.running(executable):
            tasks = [task("foreign", "foreign-database")]
            assert probe(foreign, tasks, "foreign-scope", authorization=fixture.token) != previous_scope
            check_error(wire(foreign, keyed(tasks, "foreign", scope=previous_scope), authorization=fixture.token), -32007, "foreign")
            assert foreign.sql("SELECT COUNT(*) FROM tasks") == [(0,)]
        print("PASS the same admin credential and principal cannot use a scope from a different database", flush=True)
        check_restart(executable, make_fixture("restart")[0])
        check_migration(executable, make_fixture("migration")[0], migration)


if __name__ == "__main__":
    main()
