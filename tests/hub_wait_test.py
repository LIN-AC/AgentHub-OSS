"""Exercise the wait client against a disposable loopback JSON-RPC server."""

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
import time
import unittest


HUB = Path(__file__).resolve().parents[1] / "tools" / "hub" / "hub.py"
TASK_ID = 17
UNSETTLED = "执行结束，未结算"
UNKNOWN = "结果未知"
START_FAILURE = "启动失败，CLI 尚未执行，失败状态未持久化：fixture write error"


@dataclass(frozen=True)
class Reply:
    body: dict
    http_status: int = 200
    location: str = ""
    drip_delay: float = 0


def task_view(task_id, status, *, result=None, error=None, settlement=None, execution=None):
    view = {"task_id": task_id, "status": status, "result_summary": result,
            "error_summary": error, "settlement_error": settlement}
    if execution is not None:
        view["execution"] = execution
    return view


def rpc_task(task_id, status, *, result=None, error=None, settlement=None, execution=None, drip_delay=0):
    return Reply({"result": task_view(task_id, status, result=result, error=error, settlement=settlement,
                                     execution=execution)},
                 drip_delay=drip_delay)


def rpc_error(code, message="fixture RPC error"):
    return Reply({"error": {"code": code, "message": message}})


@contextmanager
def mock_rpc(token, *replies, include_execution=False):
    requests = []
    lock = threading.Lock()

    class RequestHandler(BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass

        def do_GET(self):
            with lock:
                requests.append((self.command, self.path, None, False))
            self.send_error(405)

        def do_POST(self):
            data = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            authorized = self.headers.get("Authorization") == "Bearer " + token
            params = data.get("params")
            expected_fields = {"task_id", "include_execution"} if include_execution else {"task_id"}
            valid = (authorized and data.get("jsonrpc") == "2.0" and data.get("method") == "task.get"
                     and "id" in data and isinstance(params, dict) and set(params) == expected_fields
                     and type(params["task_id"]) is int and (not include_execution or params["include_execution"] is True))
            task_id = params["task_id"] if valid else None
            with lock:
                index = len(requests)
                requests.append((self.command, self.path, task_id, valid))
            # Repeat the final reply when the client is expected to keep polling.
            reply = replies[min(index, len(replies) - 1)]
            body = reply.body
            if reply.http_status == 200:
                body = {"jsonrpc": "2.0", "id": data.get("id"), **body}
            payload = json.dumps(body).encode("utf-8")
            try:
                self.send_response(reply.http_status)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                if reply.location:
                    self.send_header("Location", reply.location)
                self.end_headers()
                if reply.drip_delay:
                    for offset in range(len(payload)):
                        self.wfile.write(payload[offset:offset + 1])
                        time.sleep(reply.drip_delay)
                else:
                    self.wfile.write(payload)
            except ConnectionError:
                # A client adhering to its deadline may have closed the connection.
                pass

    with ThreadingHTTPServer(("127.0.0.1", 0), RequestHandler) as server:
        worker = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.02}, daemon=True)
        worker.start()
        try:
            yield server.server_port, requests
        finally:
            server.shutdown()
            worker.join()


class HubWaitTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="hub-wait-")
        self.addCleanup(temporary.cleanup)
        self.directory = Path(temporary.name)
        self.token = secrets.token_urlsafe(32)
        self.token_file = self.directory / "reader.token"
        with os.fdopen(os.open(self.token_file, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600),
                      "w", encoding="ascii") as output:
            output.write(self.token)

    def run_wait(self, port, exit_code, *, timeout=3, manifest=None, env=None, include_execution=False):
        target = [str(TASK_ID)] if manifest is None else ["--manifest", str(manifest)]
        execution_option = ["--include-execution"] if include_execution else []
        completed = subprocess.run(
            [sys.executable, "-B", str(HUB), "wait", *target, "--token-file", str(self.token_file),
             "--port", str(port), "--timeout", str(timeout), *execution_option],
            capture_output=True, encoding="utf-8", env=env, timeout=8,
        )
        self.assertTrue(self.token not in completed.stdout and self.token not in completed.stderr,
                        "wait emitted the bearer token")
        self.assertEqual(completed.returncode, exit_code, completed.stdout + completed.stderr)
        self.assertEqual(len(completed.stdout.splitlines()), 1, completed.stdout)
        output = json.loads(completed.stdout)
        self.assertEqual(set(output), {"outcome", "tasks", "error"})
        self.assertEqual(output["outcome"], ("success", "failed", "unknown", "timeout",
                                             "query_error", "input_error")[exit_code])
        return output

    def assert_queries(self, requests, *task_ids):
        self.assertEqual(requests, [("POST", "/rpc", task_id, True) for task_id in task_ids])

    def assert_observation(self, actual, expected, *, key=None, blocked=False, current=True):
        self.assertEqual(actual, {"key": key, **expected, "blocked": blocked, "current": current})

    def manifest(self, entries):
        path = self.directory / "manifest.json"
        path.write_text(json.dumps(entries), encoding="utf-8")
        return path

    def test_start_failure_keeps_pending_status(self):
        with mock_rpc(self.token, rpc_task(TASK_ID, "PENDING", error=START_FAILURE)) as (port, requests):
            output = self.run_wait(port, 1)
            self.assert_queries(requests, TASK_ID)
        self.assertIsNone(output["error"])
        task, = output["tasks"]
        self.assert_observation(task, task_view(TASK_ID, "PENDING", error=START_FAILURE))

    def test_finished_after_unsettled(self):
        with mock_rpc(self.token, rpc_task(TASK_ID, "RUNNING", settlement=UNSETTLED),
                      rpc_task(TASK_ID, "FINISHED", result="fixture result", error="")) as (port, requests):
            output = self.run_wait(port, 0)
            self.assert_queries(requests, TASK_ID, TASK_ID)
        self.assertIsNone(output["error"])
        task, = output["tasks"]
        self.assert_observation(task, task_view(TASK_ID, "FINISHED", result="fixture result", error=""))

    def test_execution_opt_in_waits_for_task_settlement(self):
        execution = {"execution_id": 23, "settlement": "unsettled", "adapter_outcome": "succeeded", "exit_code": None}
        final_execution = {**execution, "settlement": "settled"}
        with mock_rpc(self.token, rpc_task(TASK_ID, "RUNNING", settlement=UNSETTLED, execution=execution),
                      rpc_task(TASK_ID, "FINISHED", result="fixture result", execution=final_execution),
                      include_execution=True) as (port, requests):
            output = self.run_wait(port, 0, include_execution=True)
            self.assert_queries(requests, TASK_ID, TASK_ID)
        task, = output["tasks"]
        self.assert_observation(task, task_view(TASK_ID, "FINISHED", result="fixture result",
                                               execution=final_execution))

    def test_execution_opt_in_preserves_nullable_no_evidence(self):
        execution = {"execution_id": None, "settlement": "no_evidence", "adapter_outcome": None, "exit_code": None}
        with mock_rpc(self.token, rpc_task(TASK_ID, "FINISHED", execution=execution),
                      include_execution=True) as (port, requests):
            output = self.run_wait(port, 0, include_execution=True)
            self.assert_queries(requests, TASK_ID)
        task, = output["tasks"]
        self.assert_observation(task, task_view(TASK_ID, "FINISHED", execution=execution))

    def test_execution_opt_in_rejects_an_untyped_receipt(self):
        execution = {"execution_id": True, "settlement": "settled", "adapter_outcome": "succeeded", "exit_code": None}
        with mock_rpc(self.token, rpc_task(TASK_ID, "FINISHED", execution=execution),
                      include_execution=True) as (port, requests):
            output = self.run_wait(port, 4, include_execution=True)
            self.assert_queries(requests, TASK_ID)
        self.assertEqual(output["error"], {"code": "invalid_response", "task_id": TASK_ID})
        task, = output["tasks"]
        self.assert_observation(task, {**task_view(TASK_ID, None), "execution": None}, current=False)

    def test_unknown_keeps_running_status(self):
        with mock_rpc(self.token, rpc_task(TASK_ID, "RUNNING", settlement=UNKNOWN)) as (port, requests):
            output = self.run_wait(port, 2)
            self.assert_queries(requests, TASK_ID)
        self.assertIsNone(output["error"])
        task, = output["tasks"]
        self.assert_observation(task, task_view(TASK_ID, "RUNNING", settlement=UNKNOWN))

    def test_token_echo_in_result_is_redacted(self):
        with mock_rpc(self.token, rpc_task(TASK_ID, "FINISHED", result=f"token {self.token} here")) as (port, requests):
            output = self.run_wait(port, 0)
            self.assert_queries(requests, TASK_ID)
        task, = output["tasks"]
        self.assert_observation(task, task_view(TASK_ID, "FINISHED", result="token [redacted] here"))

    def test_permanent_http_and_rpc_failures_do_not_retry(self):
        cases = (
            (Reply({"error": self.token}, http_status=401), "authentication"),
            (rpc_error(-32004, self.token), "task_not_found"),
        )
        for response, code in cases:
            with self.subTest(code=code):
                with mock_rpc(self.token, response, rpc_task(TASK_ID, "FINISHED")) as (port, requests):
                    output = self.run_wait(port, 4)
                    self.assert_queries(requests, TASK_ID)
                self.assertEqual(output["error"], {"code": code, "task_id": TASK_ID})
                task, = output["tasks"]
                self.assert_observation(task, task_view(TASK_ID, None), current=False)

    def test_transient_internal_error_then_success(self):
        with mock_rpc(self.token, rpc_error(-32603, self.token),
                      rpc_task(TASK_ID, "FINISHED", result="recovered")) as (port, requests):
            output = self.run_wait(port, 0)
            self.assert_queries(requests, TASK_ID, TASK_ID)
        self.assertIsNone(output["error"])
        task, = output["tasks"]
        self.assert_observation(task, task_view(TASK_ID, "FINISHED", result="recovered"))

    def test_total_timeout_preserves_last_observation(self):
        # Frequent bytes prevent an idle-read timeout but cannot extend the total wait budget.
        with mock_rpc(self.token, rpc_task(TASK_ID, "RUNNING", settlement=UNSETTLED),
                      rpc_task(TASK_ID, "FINISHED", drip_delay=0.05)) as (port, requests):
            start = time.monotonic()
            output = self.run_wait(port, 3, timeout=1)
            self.assertLess(time.monotonic() - start, 3)
            self.assert_queries(requests, TASK_ID, TASK_ID)
        self.assertIsNone(output["error"])
        task, = output["tasks"]
        self.assert_observation(task, task_view(TASK_ID, "RUNNING", settlement=UNSETTLED), current=False)

    def test_manifest_failure_wins_over_unknown_and_marks_blocked_child(self):
        manifest = self.manifest([
            {"key": "build", "task_id": 11, "depends_on": []},
            {"key": "review", "task_id": 12, "depends_on": ["build"]},
            {"key": "independent", "task_id": 13, "depends_on": []},
        ])
        with mock_rpc(self.token, rpc_task(11, "FAILED", error="fixture failure"),
                      rpc_task(12, "PENDING"), rpc_task(13, "RUNNING", settlement=UNKNOWN)) as (port, requests):
            output = self.run_wait(port, 1, manifest=manifest)
            self.assert_queries(requests, 11, 12, 13)
        self.assertIsNone(output["error"])
        build, review, independent = output["tasks"]
        self.assert_observation(build, task_view(11, "FAILED", error="fixture failure"), key="build")
        self.assert_observation(review, task_view(12, "PENDING"), key="review", blocked=True)
        self.assert_observation(independent, task_view(13, "RUNNING", settlement=UNKNOWN), key="independent")

    def test_invalid_manifest_is_rejected_without_query(self):
        manifest = self.manifest([
            {"key": "left", "task_id": 11, "depends_on": ["right"]},
            {"key": "right", "task_id": 12, "depends_on": ["left"]},
        ])
        with mock_rpc(self.token, rpc_task(TASK_ID, "FINISHED")) as (port, requests):
            output = self.run_wait(port, 5, manifest=manifest)
            self.assert_queries(requests)
        self.assertEqual(output["error"], {"code": "invalid_manifest", "task_id": None})
        self.assertEqual(output["tasks"], [])

    def test_proxy_and_redirect_cannot_redirect_the_bearer(self):
        with mock_rpc(self.token, rpc_task(TASK_ID, "FINISHED")) as (trap, trapped):
            trap_url = f"http://127.0.0.1:{trap}"
            environment = {**os.environ, "HTTP_PROXY": trap_url, "http_proxy": trap_url,
                           "HTTPS_PROXY": trap_url, "https_proxy": trap_url, "ALL_PROXY": trap_url,
                           "all_proxy": trap_url, "NO_PROXY": "", "no_proxy": ""}
            redirect = Reply({}, http_status=307, location=trap_url + "/rpc")
            with mock_rpc(self.token, redirect) as (port, requests):
                output = self.run_wait(port, 4, env=environment)
                self.assert_queries(requests, TASK_ID)
            self.assert_queries(trapped)
        self.assertEqual(output["error"], {"code": "unexpected_http_status", "task_id": TASK_ID})


if __name__ == "__main__":
    unittest.main()
