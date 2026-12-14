"""Exercise hub submit --wait against a temporary Windows Hub and gated fake Qoder."""

import argparse
import base64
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
from threading import Event, Thread

from hub_authorization_http import BEARER_PREFIX
from windows_scheduler_http import FINISHED, HOST, PENDING, Fixture, wait_for
from windows_task_submit_dag import configure_sqlite_admin, enable_submission, task


class RelayHandler(BaseHTTPRequestHandler):
    def do_POST(self):
        body = self.rfile.read(int(self.headers["Content-Length"]))
        rpc_request = json.loads(body)
        method = rpc_request.get("method")
        if method == "task.submitDag":
            params = rpc_request["params"]
            if "idempotency_scope" in params and params["idempotency_scope"] is None:
                method = "scope_probe"
            else:
                self.server.mutations.append(body)
        headers = {name: self.headers[name] for name in ("Authorization", "Content-Type") if name in self.headers}
        role = self.server.roles.get(headers.get("Authorization"))
        self.server.calls.append((self.path, method, role, self.server.manifest.exists()))
        with closing(http.client.HTTPConnection(HOST, self.server.hub_port, timeout=4)) as hub:
            hub.request(self.command, self.path, body, headers)
            response = hub.getresponse()
            status = response.status
            content_type = response.getheader("Content-Type")
            reply = response.read()

        if status == 200:
            rpc = json.loads(reply)
            if method == "task.submitDag" and "result" in rpc:
                self.server.receipts.append(rpc["result"])
                if self.server.hold_first_receipt and len(self.server.receipts) == 1:
                    self.server.release_receipt.wait(timeout=15)
                    return
                if len(self.server.receipts) <= self.server.drop_receipts:
                    # The real Hub committed before the relay drops the response.
                    return
                if self.server.reverse_receipt:
                    rpc["result"] = {**rpc["result"], "tasks": list(reversed(rpc["result"]["tasks"]))}
                    reply = json.dumps(rpc).encode("utf-8")
            if method == "task.get" and "result" in rpc:
                view = rpc["result"]
                self.server.observations.append((view["task_id"], view["status"]))

        try:
            self.send_response(status)
            if content_type:
                self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(reply)))
            self.end_headers()
            self.wfile.write(reply)
        except ConnectionError:
            # The interrupted-wait scenario may close its side during a read.
            pass

    def log_message(self, format, *args):
        pass


@contextmanager
def relay_requests(fixture, reader, manifest, *, drop_receipts=0, reverse_receipt=False, hold_first_receipt=False):
    with HTTPServer((HOST, 0), RelayHandler) as relay:
        relay.hub_port = fixture.port
        relay.roles = {f"Bearer {fixture.token}": "admin", f"Bearer {reader}": "reader"}
        relay.manifest = manifest
        relay.drop_receipts = drop_receipts
        relay.reverse_receipt = reverse_receipt
        relay.hold_first_receipt = hold_first_receipt
        relay.release_receipt = Event()
        relay.calls = []
        relay.receipts = []
        relay.mutations = []
        relay.observations = []
        thread = Thread(target=relay.serve_forever, daemon=True)
        thread.start()
        try:
            yield relay
        finally:
            relay.release_receipt.set()
            relay.shutdown()
            thread.join(timeout=5)
            assert not thread.is_alive()


@contextmanager
def client_process(client, fixture, relay, *args, timeout="15"):
    env = {**fixture.env, "PYTHONIOENCODING": "utf-8"}
    env.pop("AGENT_HUB_TOKEN")
    command = [sys.executable, "-B", client, *args, "--port", str(relay.server_port), "--timeout", timeout]
    with subprocess.Popen(command, cwd=fixture.workdir, env=env, stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        try:
            yield process
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)


def client_output(process):
    stdout, stderr = process.communicate(timeout=20)
    assert BEARER_PREFIX.encode("ascii") not in stdout + stderr, "client included a bearer in its output"
    return stdout, stderr


def read_result(process, expected_exit, outcome):
    stdout, stderr = client_output(process)
    assert process.returncode == expected_exit, (process.returncode, stdout, stderr)
    result = json.loads(stdout)
    assert result["outcome"] == outcome, result
    return result


def read_manifest(manifest, process):
    def saved():
        if manifest.is_file():
            return manifest.read_bytes()
        if process.poll() is not None:
            raise AssertionError(("client exited without a manifest", process.returncode, *client_output(process)))
        return None

    body = wait_for(saved, "client to save the receipt manifest")
    assert BEARER_PREFIX.encode("ascii") not in body, "client included a bearer in the manifest"
    return json.loads(body)


def prepare_submission(fixture, reader, params):
    directory = fixture.database.parent
    admin_file, reader_file = directory / "admin.token", directory / "reader.token"
    admin_file.write_bytes(fixture.token.encode("ascii") + b"\r\n")
    reader_file.write_bytes(reader.encode("ascii") + b"\r\n")
    request_file = directory / "tasks.json"
    request_file.write_bytes(params)
    manifest = directory / "manifest.json"
    args = ("submit", request_file, "--wait", "--admin-token-file", admin_file,
            "--reader-token-file", reader_file, "--manifest", manifest)
    return manifest, reader_file, args


def assert_submit_then_read(relay, mutations=1):
    end = 1 + mutations
    assert relay.calls[:end] == [("/rpc", "scope_probe", "admin", False)] + [
        ("/rpc", "task.submitDag", "admin", False)
    ] * mutations, relay.calls
    assert len(relay.calls) > end and all(
        call == ("/rpc", "task.get", "reader", True) for call in relay.calls[end:]
    ), relay.calls


def check_single(client, fixture, reader):
    title = "submit-precise-numbers"
    input_json = b'{ "integer": 18446744073709551617, "decimal": -0.123456789012345678901, "overflow": 1e400 }'
    expected = input_json.replace(b" ", b"")
    entries = [task("numbers", title, input_json="input-placeholder")]
    params = json.dumps({"tasks": entries}).encode("ascii").replace(b'"input-placeholder"', input_json)
    (fixture.control / f"{title}.capture-prompt").touch()
    manifest, _, args = prepare_submission(fixture, reader, params)

    with relay_requests(fixture, reader, manifest) as relay:
        with client_process(client, fixture, relay, *args) as process:
            rows = read_manifest(manifest, process)
            task_id = rows[0]["task_id"]
            assert rows == [{"key": "numbers", "task_id": task_id, "depends_on": []}], rows
            assert relay.receipts == [{"tasks": [{"key": "numbers", "task_id": task_id}], "replayed": False}], relay.receipts
            assert fixture.sql("SELECT CAST(input_json AS BLOB) FROM tasks WHERE task_id=?", (task_id,)) == [(expected,)]
            execution = fixture.check_started(task_id, title, bound=False)
            captured = fixture.calls(title)[0].with_suffix(".prompt").read_bytes()
            assert captured.endswith(b"\n\nInput JSON\n" + expected), captured
            fixture.release(title)
            result = read_result(process, 0, "success")
            assert [(row["task_id"], row["status"]) for row in result["tasks"]] == [(task_id, "FINISHED")], result
        assert_submit_then_read(relay)
        calls, saved = relay.calls.copy(), manifest.read_bytes()
        with client_process(client, fixture, relay, *args) as process:
            read_result(process, 5, "input_error")
        assert relay.calls == calls and manifest.read_bytes() == saved

    fixture.check_finished(task_id, title, execution)
    assert fixture.sql("SELECT task_id FROM tasks") == [(task_id,)]
    print("PASS single node saves its manifest before reader polling, preserves input numbers in SQLite and CLI stdin, "
          "and refuses to submit again with the same manifest path", flush=True)


def check_resume(client, fixture, reader):
    # The dependent appears first in the request. The relay reverses the real receipt to test key matching.
    entries = [task("review", "submit-review", depends_on=["构建"]), task("构建", "submit-build")]
    params = json.dumps({"tasks": entries}, ensure_ascii=False).encode("utf-8")
    manifest, reader_file, args = prepare_submission(fixture, reader, params)

    with relay_requests(fixture, reader, manifest, reverse_receipt=True) as relay:
        with client_process(client, fixture, relay, *args) as process:
            rows = read_manifest(manifest, process)
            review_id, build_id = (row["task_id"] for row in rows)
            assert rows == [{"key": "review", "task_id": review_id, "depends_on": ["构建"]},
                            {"key": "构建", "task_id": build_id, "depends_on": []}], rows
            assert fixture.sql("SELECT title FROM tasks WHERE task_id=?", (review_id,)) == [("submit-review",)]
            assert fixture.sql("SELECT title FROM tasks WHERE task_id=?", (build_id,)) == [("submit-build",)]
            build_execution = fixture.check_started(build_id, "submit-build", bound=False)
            assert fixture.task(review_id)[0] == PENDING and fixture.calls("submit-review") == []
            assert fixture.sql("SELECT task_id,prerequisite_task_id FROM task_dependencies") == [(review_id, build_id)]
            wait_for(lambda: (build_id, "RUNNING") in relay.observations and
                     (review_id, "PENDING") in relay.observations, "submit client to observe blocked review")
            saved = manifest.read_bytes()
            assert process.poll() is None, "submit client returned while the fake CLI was gated"
            process.kill()
            process.wait(timeout=5)

        offset = len(relay.observations)
        with client_process(client, fixture, relay, "wait", "--manifest", manifest, "--token-file", reader_file) as process:
            wait_for(lambda: (build_id, "RUNNING") in relay.observations[offset:] and
                     (review_id, "PENDING") in relay.observations[offset:], "resumed reader to observe original DAG")
            fixture.release("submit-build")
            review_execution = fixture.check_started(review_id, "submit-review", bound=False)
            assert fixture.task(build_id)[0] == FINISHED
            fixture.release("submit-review")
            result = read_result(process, 0, "success")
            assert [(row["task_id"], row["status"]) for row in result["tasks"]] == [
                (review_id, "FINISHED"), (build_id, "FINISHED")
            ], result
        assert manifest.read_bytes() == saved
        assert_submit_then_read(relay)

    fixture.check_finished(build_id, "submit-build", build_execution)
    fixture.check_finished(review_id, "submit-review", review_execution)
    assert fixture.sql("SELECT COUNT(*) FROM tasks") == [(2,)]
    assert fixture.sql("SELECT * FROM task_dependencies") == []
    print("PASS two-node DAG matches reversed receipt by key and resumes from the unchanged manifest after client exit", flush=True)


def check_timeout(client, fixture, reader):
    title = "submit-wait-timeout"
    params = json.dumps({"tasks": [task("hold", title)]}).encode("ascii")
    manifest, _, args = prepare_submission(fixture, reader, params)

    with relay_requests(fixture, reader, manifest) as relay:
        with client_process(client, fixture, relay, *args, timeout="0.5") as process:
            read_result(process, 3, "timeout")
            task_id = read_manifest(manifest, process)[0]["task_id"]
            execution = fixture.check_started(task_id, title, bound=False)
        assert_submit_then_read(relay)

    fixture.release(title)
    fixture.check_finished(task_id, title, execution)
    print("PASS wait timeout keeps the accepted task's manifest and leaves the task running", flush=True)


def check_lost_receipt(client, fixture, reader):
    title = "submit-lost-receipt"
    params = json.dumps({"tasks": [task("lost", title)]}).encode("ascii")
    manifest, _, args = prepare_submission(fixture, reader, params)

    with relay_requests(fixture, reader, manifest, drop_receipts=1) as relay:
        with client_process(client, fixture, relay, *args) as process:
            task_id = read_manifest(manifest, process)[0]["task_id"]
            execution = fixture.check_started(task_id, title, bound=False)
            fixture.release(title)
            read_result(process, 0, "success")
        assert_submit_then_read(relay, mutations=2)
        assert len(relay.mutations) == 2 and relay.mutations[0] == relay.mutations[1]
        rows = [{"key": "lost", "task_id": task_id}]
        assert relay.receipts == [{"tasks": rows, "replayed": False}, {"tasks": rows, "replayed": True}], relay.receipts

    assert fixture.sql("SELECT task_id FROM tasks") == [(task_id,)]
    fixture.check_finished(task_id, title, execution)
    print("PASS dropped committed receipt retries identical RPC bytes, recovers the original ID and dispatches once", flush=True)


def check_killed_before_receipt(client, fixture, reader):
    title = "submit-killed-before-receipt"
    params = json.dumps({"tasks": [task("resume", title)]}).encode("ascii")
    manifest, _, args = prepare_submission(fixture, reader, params)
    recovery = manifest.with_name(manifest.name + ".submit.recovery")
    old_lock = manifest.with_name(manifest.name + ".submit.lock")

    with relay_requests(fixture, reader, manifest, hold_first_receipt=True) as relay:
        with client_process(client, fixture, relay, *args) as process:
            wait_for(lambda: relay.receipts, "Hub to commit while relay withholds the response")
            task_id = relay.receipts[0]["tasks"][0]["task_id"]
            execution = fixture.check_started(task_id, title, bound=False)
            assert process.poll() is None and not manifest.exists()
            saved = (recovery / "request.json").read_bytes()
            assert BEARER_PREFIX.encode("ascii") not in saved, "credentials appeared in recovery state"
            state = json.loads(saved)
            assert base64.b64decode(state["source_b64"]) == params
            assert base64.b64decode(state["body_b64"]) == relay.mutations[0]
            assert json.loads(relay.mutations[0])["params"]["idempotency_key"] == state["key"]
            process.kill()
            process.wait(timeout=5)

        relay.release_receipt.set()
        old_lock.mkdir()
        with client_process(client, fixture, relay, *args) as process:
            assert read_manifest(manifest, process) == [{"key": "resume", "task_id": task_id, "depends_on": []}]
            fixture.release(title)
            read_result(process, 0, "success")
        assert_submit_then_read(relay, mutations=2)
        assert len(relay.mutations) == 2 and relay.mutations[0] == relay.mutations[1]
        rows = [{"key": "resume", "task_id": task_id}]
        assert relay.receipts == [{"tasks": rows, "replayed": False}, {"tasks": rows, "replayed": True}], relay.receipts
        assert old_lock.is_dir() and not (recovery / "request.json").exists()

    assert fixture.sql("SELECT task_id FROM tasks") == [(task_id,)]
    fixture.check_finished(task_id, title, execution)
    print("PASS kill before receipt preserves token-free recovery state; rerun restores the original ID despite an old lock", flush=True)


def check_legacy_refusal(client, fixture, reader):
    params = json.dumps({"tasks": [task("legacy", "submit-legacy-refusal")]}).encode("ascii")
    manifest, _, args = prepare_submission(fixture, reader, params)
    with relay_requests(fixture, reader, manifest) as relay:
        with client_process(client, fixture, relay, *args) as process:
            result = read_result(process, 6, "submission_rejected")
            assert result["error"]["code"] == -32602, result
        assert relay.calls == [("/rpc", "scope_probe", "admin", False)], relay.calls
        assert relay.mutations == relay.receipts == []
        assert not manifest.exists()
    assert fixture.sql("SELECT COUNT(*) FROM tasks") == [(0,)]
    assert not list(fixture.control.glob("*.started"))
    print("PASS old Hub rejects the scope probe without client fallback to an unkeyed or mutating request", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent_hub", type=Path)
    parser.add_argument("--legacy-hub", type=Path, help="optional Hub version before DAG idempotency")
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
    client = tests.parent / "tools/hub/hub.py"
    schema = (tests.parent / "database/schema.sql").read_text(encoding="utf-8-sig")

    with tempfile.TemporaryDirectory(dir=args.scratch_root, prefix="hub-submit-wait-") as temporary:
        directory = Path(temporary).resolve()
        stub = directory / "qoderclicn.exe"
        env = {**os.environ, "TMP": str(directory), "TEMP": str(directory)}
        subprocess.run([compiler, "-std=c++17", "-static", tests / "qoder_http_stub.cpp", "-o", stub],
                       check=True, cwd=directory, env=env, timeout=60)
        for scenario in (check_single, check_resume, check_timeout, check_lost_receipt, check_killed_before_receipt):
            fixture = Fixture(directory / scenario.__name__, schema, stub, [compiler.parent])
            _, reader = configure_sqlite_admin(fixture)
            enable_submission(fixture)
            with fixture.running(executable):
                scenario(client, fixture, reader)
        if args.legacy_hub:
            fixture = Fixture(directory / "legacy", schema, stub, [compiler.parent])
            _, reader = configure_sqlite_admin(fixture)
            enable_submission(fixture)
            with fixture.running(args.legacy_hub.resolve(strict=True)):
                check_legacy_refusal(client, fixture, reader)


if __name__ == "__main__":
    main()
