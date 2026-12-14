"""Exercise the wait client against a real Windows Hub and gated fake Qoder."""

import argparse
from collections import Counter
from contextlib import closing, contextmanager
import http.client
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
from threading import Thread

from hub_authorization_http import BEARER_PREFIX
from windows_scheduler_http import HOST, PENDING, Fixture, wait_for
from windows_task_submit_dag import accept_tasks, configure_sqlite_admin, enable_submission, task


class AuditHandler(BaseHTTPRequestHandler):
    def parse_request(self):
        if not super().parse_request():
            return False
        self.server.routes.append((self.command, self.path))
        return True

    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        self.server.calls.append(json.loads(body))
        headers = {name: self.headers[name] for name in ("Authorization", "Content-Type") if name in self.headers}
        with closing(http.client.HTTPConnection(HOST, self.server.hub_port, timeout=4)) as hub:
            hub.request(self.command, self.path, body, headers)
            response = hub.getresponse()
            status = response.status
            content_type = response.getheader("Content-Type")
            result = response.read()

        if status == 200:
            reply = json.loads(result)
            view = reply.get("result") if isinstance(reply, dict) else None
            if isinstance(view, dict) and "status" in view:
                self.server.observations.append((view["task_id"], view["status"]))
        self.send_response(status)
        if content_type:
            self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(result)))
        self.end_headers()
        self.wfile.write(result)

    def log_message(self, format, *args):
        pass


@contextmanager
def audit_wait_requests(fixture):
    # Only the client uses this listener. Fixture submissions and control queries reach the Hub directly.
    with HTTPServer((HOST, 0), AuditHandler) as audit:
        audit.hub_port = fixture.port
        audit.routes = []
        audit.calls = []
        audit.observations = []
        thread = Thread(target=audit.serve_forever, daemon=True)
        thread.start()
        try:
            yield audit
        finally:
            audit.shutdown()
            thread.join(timeout=5)
            assert not thread.is_alive()


def assert_read_requests(audit, task_ids):
    assert audit.routes == [("POST", "/rpc")] * len(audit.calls), "wait sent a request outside POST /rpc"
    for call in audit.calls:
        assert isinstance(call, dict) and call.get("jsonrpc") == "2.0", "unexpected RPC envelope"
        assert call.get("method") == "task.get" and "id" in call, "client called a method other than task.get"
        assert set(call["params"]) == {"task_id"}, "unexpected task.get parameters"
        assert type(call["params"]["task_id"]) is int, "unexpected task_id type"
    counts = Counter(call["params"]["task_id"] for call in audit.calls)
    assert set(counts) == set(task_ids), counts
    return counts


@contextmanager
def wait_client(client, fixture, audit, token_file, *targets):
    env = {**fixture.env, "PYTHONIOENCODING": "utf-8"}
    env.pop("AGENT_HUB_TOKEN")
    command = [sys.executable, "-B", client, "wait", *targets, "--token-file", token_file,
               "--port", str(audit.server_port), "--timeout", "15"]
    with subprocess.Popen(command, cwd=fixture.workdir, env=env, stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        try:
            yield process
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)


def read_wait(process, expected_exit, expected_outcome):
    stdout, stderr = process.communicate(timeout=20)
    assert BEARER_PREFIX.encode("ascii") not in stdout + stderr, "wait included a bearer in its output"
    assert process.returncode == expected_exit, (process.returncode, stdout, stderr)
    reply = json.loads(stdout)
    assert set(reply) == {"outcome", "tasks", "error"}, reply
    assert reply["outcome"] == expected_outcome and reply["error"] is None, reply
    assert all(type(row["blocked"]) is bool and type(row["current"]) is bool for row in reply["tasks"]), reply
    return reply["tasks"]


def submit_manifest(fixture, entries):
    ids = accept_tasks(fixture, entries, "submit-for-wait")
    manifest = [{"key": entry["key"], "task_id": task_id, "depends_on": entry.get("depends_on", [])}
                for entry, task_id in zip(entries, ids)]
    path = fixture.database.parent / "manifest.json"
    path.write_text(json.dumps(manifest), encoding="utf-8")
    return path, ids


def observed_task(fixture, task_id, key, *, blocked=False):
    return {"key": key, **fixture.get(task_id), "blocked": blocked, "current": True}


def check_success(client, fixture, token_file):
    entries = [task("implementation", "wait-implementation"),
               task("review", "wait-review", depends_on=["implementation"])]
    manifest, (implementation_id, review_id) = submit_manifest(fixture, entries)
    implementation_execution = fixture.check_started(implementation_id, "wait-implementation", bound=False)

    with audit_wait_requests(fixture) as audit:
        with wait_client(client, fixture, audit, token_file, "--manifest", manifest) as process:
            wait_for(lambda: (implementation_id, "RUNNING") in audit.observations and
                     (review_id, "PENDING") in audit.observations, "client to observe running implementation")
            assert fixture.calls("wait-review") == []
            fixture.release("wait-implementation")
            review_execution = fixture.check_started(review_id, "wait-review", bound=False)
            fixture.check_finished(implementation_id, "wait-implementation", implementation_execution)
            wait_for(lambda: (review_id, "RUNNING") in audit.observations, "client to observe running review")
            fixture.release("wait-review")
            rows = read_wait(process, 0, "success")
        counts = assert_read_requests(audit, (implementation_id, review_id))
        assert min(counts.values()) > 1, counts

    fixture.check_finished(review_id, "wait-review", review_execution)
    assert rows == [observed_task(fixture, implementation_id, "implementation"),
                    observed_task(fixture, review_id, "review")], rows
    assert fixture.sql("SELECT * FROM task_dependencies") == []
    print(f"PASS manifest wait observed implementation and review finish using {sum(counts.values())} task.get calls",
          flush=True)

    with audit_wait_requests(fixture) as audit:
        with wait_client(client, fixture, audit, token_file, str(review_id)) as process:
            rows = read_wait(process, 0, "success")
        assert assert_read_requests(audit, (review_id,)) == {review_id: 1}
    assert rows == [observed_task(fixture, review_id, None)], rows
    print("PASS single task ID wait returned the already-finished task using one task.get call", flush=True)


def check_failure(client, fixture, token_file):
    entries = [task("implementation", "wait-fails"),
               task("review", "wait-blocked-review", depends_on=["implementation"]),
               task("independent", "wait-independent")]
    manifest, ids = submit_manifest(fixture, entries)
    implementation_id, review_id, independent_id = ids
    fixture.check_started(implementation_id, "wait-fails", bound=False)
    (fixture.control / "wait-fails.fail").touch()

    with audit_wait_requests(fixture) as audit:
        with wait_client(client, fixture, audit, token_file, "--manifest", manifest) as process:
            initial = ((implementation_id, "RUNNING"), (review_id, "PENDING"), (independent_id, "PENDING"))
            wait_for(lambda: all(item in audit.observations for item in initial), "client to observe the initial DAG")
            fixture.release("wait-fails")
            rows = read_wait(process, 1, "failed")
        counts = assert_read_requests(audit, ids)

    assert len(rows) == 3 and fixture.get(implementation_id)["status"] == "FAILED", rows
    assert rows[0] == observed_task(fixture, implementation_id, "implementation"), rows
    assert rows[1] == observed_task(fixture, review_id, "review", blocked=True), rows
    assert rows[2]["status"] in ("PENDING", "RUNNING"), rows[2]
    assert rows[2] == {"key": "independent", "task_id": independent_id, "status": rows[2]["status"],
                       "result_summary": None, "error_summary": None, "settlement_error": None,
                       "blocked": False, "current": True}, rows[2]

    independent_execution = fixture.check_started(independent_id, "wait-independent", bound=False)
    fixture.release("wait-independent")
    fixture.check_finished(independent_id, "wait-independent", independent_execution)
    assert fixture.task(review_id)[0] == PENDING and fixture.calls("wait-blocked-review") == []
    assert len(fixture.calls("wait-fails")) == 1
    assert fixture.sql("SELECT task_id,prerequisite_task_id FROM task_dependencies") == [(review_id, implementation_id)]
    print(f"PASS failure blocked only its review, left the independent task runnable, "
          f"and used {sum(counts.values())} task.get calls", flush=True)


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
    client = (tests.parent / "tools/hub/hub.py").resolve(strict=True)
    schema = (tests.parent / "database/schema.sql").read_text(encoding="utf-8-sig")

    with tempfile.TemporaryDirectory(dir=args.scratch_root, prefix="hub-wait-") as temporary:
        directory = Path(temporary).resolve()
        stub = directory / "qoderclicn.exe"
        env = {**os.environ, "TMP": str(directory), "TEMP": str(directory)}
        subprocess.run([compiler, "-std=c++17", "-static", tests / "qoder_http_stub.cpp", "-o", stub],
                       check=True, cwd=directory, env=env, timeout=60)
        for scenario in (check_success, check_failure):
            fixture = Fixture(directory / scenario.__name__, schema, stub, [compiler.parent])
            _, reader = configure_sqlite_admin(fixture)
            enable_submission(fixture)
            token_file = fixture.database.parent / "reader.token"
            token_file.write_bytes(reader.encode("ascii") + b"\r\n")
            with fixture.running(executable):
                scenario(client, fixture, token_file)


if __name__ == "__main__":
    main()
