"""Exercise submit --wait against a disposable loopback JSON-RPC server."""

import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager
from dataclasses import dataclass
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile
import threading
from typing import Optional
import unittest

from hub_wait_test import HUB, Reply, UNSETTLED, rpc_error, rpc_task


SCOPE = "8" * 32 + ":1"


@dataclass(frozen=True)
class Request:
    method: str
    path: str
    rpc_method: Optional[str]
    credential: Optional[str]
    wire: bytes
    manifest: Optional[bytes]
    pending: Optional[bytes]


def receipt(*pairs):
    return Reply({"result": {"tasks": [{"key": key, "task_id": task_id} for key, task_id in pairs],
                             "replayed": False}})


def submission_task(key, depends_on=None):
    task = {"key": key, "assigned_to": 1, "title": key, "instruction": "fixture"}
    if depends_on is not None:
        task["depends_on"] = depends_on
    return task


class HubSubmitWaitTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="hub-submit-wait-")
        self.addCleanup(temporary.cleanup)
        directory = Path(temporary.name)
        self.admin = secrets.token_urlsafe(32)
        self.reader = secrets.token_urlsafe(32)
        self.admin_file = directory / "admin.token"
        self.reader_file = directory / "reader.token"
        self.write_token(self.admin_file, self.admin)
        self.write_token(self.reader_file, self.reader)
        self.request_file = directory / "tasks.json"
        self.manifest_file = directory / "manifest.json"
        self.recovery_file = directory / "manifest.json.submit.recovery" / "request.json"
        self.write_tasks(submission_task("build"))

    def write_token(self, path, token):
        with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600),
                      "w", encoding="ascii") as output:
            output.write(token)

    def write_tasks(self, *tasks):
        self.request_file.write_text(json.dumps({"tasks": tasks}), encoding="utf-8")

    @contextmanager
    def mock_rpc(self, submit_reply, *, status="FINISHED", result=None, settlement=None, execution=None,
                 probe_reply=Reply({"result": {"idempotency_scope": SCOPE}})):
        requests = []
        authorization = {"Bearer " + self.admin: "admin", "Bearer " + self.reader: "reader"}
        manifest_path = self.manifest_file
        recovery_path = self.recovery_file

        class Handler(BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def do_GET(self):
                requests.append(Request(self.command, self.path, "", "", b"", None, None))
                self.send_error(405)

            def do_POST(self):
                wire = self.rfile.read(int(self.headers["Content-Length"]))
                data = json.loads(wire)
                try:
                    manifest = manifest_path.read_bytes()
                except FileNotFoundError:
                    manifest = None
                try:
                    pending = recovery_path.read_bytes()
                except FileNotFoundError:
                    pending = None
                rpc_method = data.get("method")
                if (rpc_method == "task.submitDag" and "idempotency_scope" in data["params"]
                        and data["params"]["idempotency_scope"] is None):
                    rpc_method = "scope probe"
                request = Request(self.command, self.path, rpc_method,
                                  authorization.get(self.headers.get("Authorization")), wire, manifest, pending)
                requests.append(request)
                if request.rpc_method == "task.submitDag":
                    reply = submit_reply(request) if callable(submit_reply) else submit_reply
                elif request.rpc_method == "scope probe":
                    reply = probe_reply
                elif request.rpc_method == "task.get":
                    reply = rpc_task(data["params"]["task_id"], status, result=result,
                                     settlement=settlement, execution=execution)
                else:
                    reply = rpc_error(-32601)
                if reply is None:
                    self.close_connection = True
                    return
                body = {"jsonrpc": "2.0", "id": data.get("id"), **reply.body}
                payload = json.dumps(body).encode("utf-8")
                try:
                    self.send_response(reply.http_status)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(payload)))
                    self.end_headers()
                    self.wfile.write(payload)
                except ConnectionError:
                    pass

        with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
            worker = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.02}, daemon=True)
            worker.start()
            try:
                yield server.server_port, requests
            finally:
                server.shutdown()
                worker.join()

    def run_submit(self, port, exit_code, outcome, *, timeout=3, include_execution=False):
        execution_option = ["--include-execution"] if include_execution else []
        completed = subprocess.run(
            [sys.executable, "-B", str(HUB), "submit", str(self.request_file), "--wait",
             "--admin-token-file", str(self.admin_file), "--reader-token-file", str(self.reader_file),
             "--manifest", str(self.manifest_file), "--port", str(port), "--timeout", str(timeout), *execution_option],
            capture_output=True, encoding="utf-8", timeout=10,
        )
        self.assertFalse(any(token in completed.stdout or token in completed.stderr
                             for token in (self.admin, self.reader)), "submit emitted a bearer token")
        self.assertEqual(completed.returncode, exit_code, completed.stdout + completed.stderr)
        self.assertEqual(len(completed.stdout.splitlines()), 1, completed.stdout)
        output = json.loads(completed.stdout)
        self.assertEqual(output["outcome"], outcome)
        return output

    def assert_calls(self, requests, *expected):
        self.assertEqual([(item.method, item.path, item.rpc_method, item.credential) for item in requests],
                         [("POST", "/rpc", method, credential) for method, credential in expected])

    def test_match_receipt_by_key_and_publish_before_reading(self):
        number_text = b'{"integer":184467440737095516151,"decimal":0.123456789012345678901234567890}'
        tasks = [submission_task("build"), submission_task("review", ["build"])]
        tasks[0]["input_json"] = "fixture numbers"
        self.request_file.write_bytes(json.dumps({"tasks": tasks}).encode("utf-8").replace(
            b'"fixture numbers"', number_text))
        echo = f"both {self.admin} and {self.reader} must be hidden"
        with self.mock_rpc(receipt(("review", 12), ("build", 11)), result=echo) as (port, requests):
            output = self.run_submit(port, 0, "success")
        self.assert_calls(requests, ("scope probe", "admin"), ("task.submitDag", "admin"),
                          ("task.get", "reader"), ("task.get", "reader"))
        probe, mutation, first_read, _ = requests
        self.assertIn(number_text, mutation.wire)
        self.assertIn("id", json.loads(mutation.wire))
        self.assertEqual([json.loads(call.wire)["params"] for call in requests[2:]],
                         [{"task_id": 11}, {"task_id": 12}])
        expected = [{"key": "build", "task_id": 11, "depends_on": []},
                    {"key": "review", "task_id": 12, "depends_on": ["build"]}]
        self.assertIsNone(mutation.manifest)
        self.assertEqual(json.loads(first_read.manifest), expected)
        self.assertEqual(json.loads(self.manifest_file.read_bytes()), expected)
        self.assertEqual([(row["key"], row["task_id"]) for row in output["tasks"]], [("build", 11), ("review", 12)])
        self.assertTrue(all("execution" not in row for row in output["tasks"]))
        draft, pending = json.loads(probe.pending), json.loads(mutation.pending)
        self.assertIsNone(draft["scope"])
        self.assertIsNone(draft["body_b64"])
        self.assertEqual(draft["key"], pending["key"])
        self.assertEqual(pending["scope"], SCOPE)
        self.assertEqual(base64.b64decode(pending["source_b64"]), self.request_file.read_bytes())
        self.assertEqual(base64.b64decode(pending["body_b64"]), mutation.wire)
        self.assertFalse(any(token.encode("ascii") in mutation.pending for token in (self.admin, self.reader)))
        self.assertFalse(self.recovery_file.exists())

    def test_existing_manifest_is_preserved_without_a_request(self):
        original = b'[{"key":"existing","task_id":1,"depends_on":[]}]'
        self.manifest_file.write_bytes(original)
        with self.mock_rpc(receipt(("build", 11))) as (port, requests):
            output = self.run_submit(port, 5, "input_error")
        self.assertEqual(output["error"]["code"], "manifest_exists")
        self.assert_calls(requests)
        self.assertEqual(self.manifest_file.read_bytes(), original)

    def test_duplicate_json_is_rejected_even_in_nested_input(self):
        request = self.request_file.read_text(encoding="utf-8")
        duplicates = (r'"input_json":{"nested":{"x":1,"\u0078":2}}', '"depends_on":[],"depends_on":[]')
        for duplicate in duplicates:
            with self.subTest(duplicate=duplicate):
                self.request_file.write_text(request.replace('"key":', duplicate + ', "key":', 1), encoding="utf-8")
                with self.mock_rpc(receipt(("build", 11))) as (port, requests):
                    output = self.run_submit(port, 5, "input_error")
                self.assertEqual(output["error"]["code"], "invalid_submission")
                self.assert_calls(requests)
                self.assertFalse(self.manifest_file.exists())

    def test_same_credential_is_rejected_before_submission(self):
        self.reader_file.write_text(self.admin, encoding="ascii")
        with self.mock_rpc(receipt(("build", 11))) as (port, requests):
            output = self.run_submit(port, 5, "input_error")
        self.assertEqual(output["error"]["code"], "invalid_token_file")
        self.assert_calls(requests)
        self.assertFalse(self.manifest_file.exists())

    def test_rejected_submission_does_not_poll_or_retry(self):
        cases = ((rpc_error(-32602, self.admin), -32602),
                 (rpc_error(-32003, self.admin), -32003),
                 (rpc_error(-32006, self.admin), -32006),
                 (Reply({"error": self.admin}, http_status=401), "authentication"),
                 (Reply({"error": self.admin}, http_status=413), 413))
        for reply, code in cases:
            with self.subTest(code=code):
                with self.mock_rpc(reply) as (port, requests):
                    output = self.run_submit(port, 6, "submission_rejected")
                self.assertEqual(output["error"]["code"], code)
                self.assert_calls(requests, ("scope probe", "admin"), ("task.submitDag", "admin"))
                self.assertFalse(self.manifest_file.exists())
                self.assertFalse(self.recovery_file.exists())

    def test_definite_rejection_allows_resubmission_after_correcting_the_dag(self):
        self.write_tasks(submission_task("build", ["missing"]))

        def validate_fixture(request):
            task = json.loads(request.wire)["params"]["tasks"][0]
            if task.get("depends_on"):
                return rpc_error(-32602)
            return receipt(("build", 11))

        with self.mock_rpc(validate_fixture) as (port, requests):
            for _ in range(2):
                output = self.run_submit(port, 6, "submission_rejected")
                self.assertEqual(output["error"]["code"], -32602)
                self.assertFalse(self.recovery_file.exists())
                self.assertFalse(self.manifest_file.exists())
            self.write_tasks(submission_task("build"))
            self.run_submit(port, 0, "success")

        submission = (("scope probe", "admin"), ("task.submitDag", "admin"))
        self.assert_calls(requests, *(submission * 3), ("task.get", "reader"))
        keys = [json.loads(request.wire)["params"]["idempotency_key"] for request in requests[1:6:2]]
        self.assertEqual(len(set(keys)), 3)
        self.assertEqual(json.loads(self.manifest_file.read_bytes()),
                         [{"key": "build", "task_id": 11, "depends_on": []}])

    def test_unusable_receipt_does_not_poll_or_retry(self):
        replies = (receipt(("unknown", 11)), receipt(("build", 11), ("build", 12)),
                   Reply({"id": "wrong", **receipt(("build", 11)).body}))
        for index, reply in enumerate(replies):
            with self.subTest(case=index):
                with self.mock_rpc(reply) as (port, requests):
                    self.run_submit(port, 7, "submission_unknown")
                self.assert_calls(requests, ("scope probe", "admin"), ("task.submitDag", "admin"))
                self.assertFalse(self.manifest_file.exists())
                self.recovery_file.unlink()

    def test_internal_write_error_preserves_recovery_without_retrying(self):
        with self.mock_rpc(rpc_error(-32603)) as (port, requests):
            output = self.run_submit(port, 7, "submission_unknown")
        self.assertEqual(output["error"]["code"], -32603)
        self.assert_calls(requests, ("scope probe", "admin"), ("task.submitDag", "admin"))
        pending = json.loads(self.recovery_file.read_bytes())
        self.assertEqual(base64.b64decode(pending["body_b64"]), requests[1].wire)
        self.assertFalse(self.manifest_file.exists())

    def test_older_server_rejects_keyed_probe_without_a_fallback(self):
        with self.mock_rpc(receipt(("build", 11)), probe_reply=rpc_error(-32602)) as (port, requests):
            output = self.run_submit(port, 6, "submission_rejected")
        self.assertEqual(output["error"]["code"], -32602)
        self.assert_calls(requests, ("scope probe", "admin"))
        self.assertTrue(json.loads(requests[0].wire)["params"]["idempotency_key"])
        self.assertFalse(self.manifest_file.exists())
        self.assertFalse(self.recovery_file.exists())

    def test_legacy_lock_without_a_saved_key_does_not_generate_one(self):
        self.manifest_file.with_name(self.manifest_file.name + ".submit.lock").mkdir()
        with self.mock_rpc(receipt(("build", 11))) as (port, requests):
            output = self.run_submit(port, 7, "submission_unknown")
        self.assertEqual(output["error"]["code"], "legacy_recovery_unavailable")
        self.assert_calls(requests)
        self.assertFalse(self.recovery_file.exists())

    def test_interrupted_probe_reuses_the_saved_draft_key(self):
        with self.mock_rpc(receipt(("build", 11)), probe_reply=None) as (port, requests):
            self.run_submit(port, 7, "submission_unknown")
        self.assert_calls(requests, *(("scope probe", "admin"),) * 3)
        first_probe = requests[0].wire
        self.assertEqual([request.wire for request in requests], [first_probe] * 3)
        with self.mock_rpc(receipt(("build", 11))) as (port, requests):
            self.run_submit(port, 0, "success")
        self.assert_calls(requests, ("scope probe", "admin"), ("task.submitDag", "admin"),
                          ("task.get", "reader"))
        self.assertEqual(requests[0].wire, first_probe)
        self.assertEqual(json.loads(requests[1].wire)["params"]["idempotency_key"],
                         json.loads(first_probe)["params"]["idempotency_key"])

    def test_ambiguous_retries_and_recovery_reuse_exact_guarded_bytes(self):
        self.request_file.write_bytes(b"\xef\xbb\xbf" + self.request_file.read_bytes())
        with self.mock_rpc(None) as (port, requests):
            self.run_submit(port, 7, "submission_unknown")
        write = ("task.submitDag", "admin")
        self.assert_calls(requests, ("scope probe", "admin"), write, write, write)
        body = requests[1].wire
        self.assertEqual([request.wire for request in requests[1:]], [body] * 3)
        saved = json.loads(self.recovery_file.read_bytes())
        self.assertEqual(base64.b64decode(saved["source_b64"]), self.request_file.read_bytes())
        self.assertEqual(base64.b64decode(saved["body_b64"]), body)
        self.assertFalse(self.manifest_file.exists())

        self.write_tasks(submission_task("different"))
        self.manifest_file.with_name(self.manifest_file.name + ".submit.lock").mkdir()
        with self.mock_rpc(receipt(("build", 11))) as (port, requests):
            output = self.run_submit(port, 5, "input_error")
        self.assertEqual(output["error"]["code"], "recovery_request_mismatch")
        self.assert_calls(requests)

        self.request_file.unlink()
        with self.mock_rpc(rpc_error(-32007)) as (port, requests):
            output = self.run_submit(port, 7, "submission_unknown")
        self.assertEqual(output["error"]["code"], -32007)
        self.assert_calls(requests, write)
        self.assertEqual(requests[0].wire, body)

        replay = receipt(("build", 11))
        replay.body["result"]["replayed"] = True
        with self.mock_rpc(replay) as (port, requests):
            self.run_submit(port, 0, "success")
        self.assert_calls(requests, write, ("task.get", "reader"))
        self.assertEqual(requests[0].wire, body)
        self.assertFalse(self.recovery_file.exists())

    def test_rejection_after_a_lost_write_receipt_preserves_uncertainty(self):
        writes = []

        def lose_then_reject(request):
            writes.append(request.wire)
            if len(writes) == 1:
                return None
            return rpc_error(-32003)

        with self.mock_rpc(lose_then_reject) as (port, requests):
            output = self.run_submit(port, 7, "submission_unknown")
        self.assertEqual(output["error"]["code"], -32003)
        self.assert_calls(requests, ("scope probe", "admin"), ("task.submitDag", "admin"),
                          ("task.submitDag", "admin"))
        self.assertEqual(writes, [writes[0]] * 2)
        saved = self.recovery_file.read_bytes()
        pending = json.loads(saved)
        self.assertEqual(base64.b64decode(pending["body_b64"]), writes[0])
        self.assertEqual(pending["key"], json.loads(writes[0])["params"]["idempotency_key"])
        self.assertFalse(self.manifest_file.exists())

        with self.mock_rpc(rpc_error(-32003)) as (port, requests):
            output = self.run_submit(port, 7, "submission_unknown")
        self.assertEqual(output["error"]["code"], -32003)
        self.assert_calls(requests, ("task.submitDag", "admin"))
        self.assertEqual(requests[0].wire, writes[0])
        self.assertEqual(self.recovery_file.read_bytes(), saved)

        self.write_tasks(submission_task("changed"))
        with self.mock_rpc(receipt(("changed", 12))) as (port, requests):
            output = self.run_submit(port, 5, "input_error")
        self.assertEqual(output["error"]["code"], "recovery_request_mismatch")
        self.assert_calls(requests)
        self.assertEqual(self.recovery_file.read_bytes(), saved)
        self.assertFalse(self.manifest_file.exists())

    def test_timeout_keeps_the_saved_manifest(self):
        with self.mock_rpc(receipt(("build", 11)), status="RUNNING") as (port, requests):
            output = self.run_submit(port, 3, "timeout", timeout=0.5)
        self.assertEqual(output["tasks"][0]["status"], "RUNNING")
        self.assertGreaterEqual(len(requests), 3)
        queries = [("task.get", "reader")] * (len(requests) - 2)
        self.assert_calls(requests, ("scope probe", "admin"), ("task.submitDag", "admin"), *queries)
        self.assertEqual(json.loads(self.manifest_file.read_bytes()),
                         [{"key": "build", "task_id": 11, "depends_on": []}])

    def test_include_execution_only_changes_the_read_requests(self):
        execution = {"execution_id": 23, "settlement": "unsettled", "adapter_outcome": "succeeded", "exit_code": None}
        with self.mock_rpc(receipt(("build", 11)), status="RUNNING", settlement=UNSETTLED,
                           execution=execution) as (port, requests):
            output = self.run_submit(port, 3, "timeout", timeout=0.5, include_execution=True)
        task, = output["tasks"]
        self.assertEqual(task["status"], "RUNNING")
        self.assertEqual(task["execution"], execution)
        probe, mutation, *queries = requests
        self.assertTrue(queries)
        self.assert_calls(requests, ("scope probe", "admin"), ("task.submitDag", "admin"),
                          *(("task.get", "reader"),) * len(queries))
        for request in (probe, mutation):
            self.assertNotIn("include_execution", json.loads(request.wire)["params"])
        for query in queries:
            params = json.loads(query.wire)["params"]
            self.assertEqual(params, {"task_id": 11, "include_execution": True})
            self.assertIs(params["include_execution"], True)

    def test_concurrent_submission_to_the_same_path_is_rejected(self):
        received = threading.Event()
        release = threading.Event()

        def held_receipt(_request):
            if not received.is_set():
                received.set()
                if not release.wait(6):
                    return None
            return receipt(("build", 11))

        with self.mock_rpc(held_receipt) as (port, requests), ThreadPoolExecutor(max_workers=1) as clients:
            first_submit = clients.submit(self.run_submit, port, 0, "success")
            try:
                self.assertTrue(received.wait(5), "first submission did not reach the server")
                self.assertFalse(self.manifest_file.exists())
                output = self.run_submit(port, 5, "input_error")
                self.assertEqual(output["error"]["code"], "manifest_in_use")
                self.assert_calls(requests, ("scope probe", "admin"), ("task.submitDag", "admin"))
            finally:
                release.set()
            first_submit.result(timeout=5)
        self.assert_calls(requests, ("scope probe", "admin"), ("task.submitDag", "admin"),
                          ("task.get", "reader"))

    def test_destination_created_during_submission_is_not_overwritten(self):
        original = b'[{"key":"existing","task_id":1,"depends_on":[]}]'

        def competing_writer(_request):
            self.manifest_file.write_bytes(original)
            return receipt(("build", 11))

        with self.mock_rpc(competing_writer) as (port, requests):
            output = self.run_submit(port, 8, "manifest_save_error")
        self.assert_calls(requests, ("scope probe", "admin"), ("task.submitDag", "admin"))
        self.assertEqual(output["tasks"], [{"key": "build", "task_id": 11, "depends_on": []}])
        self.assertEqual(self.manifest_file.read_bytes(), original)


if __name__ == "__main__":
    unittest.main()
