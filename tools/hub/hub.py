"""Submit and wait for local Agent Hub tasks."""

import argparse
import base64
from collections import deque
from contextlib import closing, contextmanager, suppress
import http.client
import json
import math
import os
from pathlib import Path
import re
import secrets
import socket
import stat
import sys
import tempfile
import time
from typing import NamedTuple, Optional, Tuple


SUMMARY_FIELDS = ("result_summary", "error_summary", "settlement_error")
TASK_STATUSES = ("PENDING", "RUNNING", "FINISHED", "FAILED")
EXECUTION_FIELDS = ("execution_id", "settlement", "adapter_outcome", "exit_code")
UNPERSISTED_START_FAILURE = "启动失败，CLI 尚未执行，失败状态未持久化"
MAX_TOKEN_BYTES = 4096
SUBMIT_TIMEOUT = 30.0
SUBMIT_ATTEMPT_TIMEOUT = 10.0
SUBMIT_ATTEMPTS = 3
SUBMIT_REQUEST_ID = "hub-submit"
EXIT_CODES = {"success": 0, "failed": 1, "unknown": 2, "timeout": 3, "query_error": 4, "input_error": 5,
              "submission_rejected": 6, "submission_unknown": 7, "manifest_save_error": 8}


class TaskRef(NamedTuple):
    key: Optional[str]
    task_id: int
    depends_on: Tuple[str, ...]


class PendingSubmission(NamedTuple):
    key: str
    source: bytes
    scope: Optional[str] = None
    body: Optional[bytes] = None


class InputError(Exception):
    pass


class SubmissionError(Exception):
    pass


class RetryableSubmission(Exception):
    pass


class QueryError(Exception):
    pass


class RetryableRead(Exception):
    pass


class HubParser(argparse.ArgumentParser):
    def error(self, message):
        raise InputError("invalid_arguments")


def unique_object(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError("duplicate member")
    return obj


def valid_task_id(value):
    return type(value) is int and 1 <= value <= 2147483647


def valid_execution_id(value):
    return type(value) is int and 1 <= value <= 2**63 - 1


def read_manifest(path):
    try:
        with path.open(encoding="utf-8-sig") as stream:
            data = json.load(stream, object_pairs_hook=unique_object)
    except (OSError, ValueError, RecursionError):
        raise InputError("invalid_manifest") from None
    return parse_manifest(data)


def parse_manifest(data):
    if not isinstance(data, list) or not data:
        raise InputError("invalid_manifest")

    tasks = []
    keyed = {}
    ids = set()
    for entry in data:
        if not isinstance(entry, dict) or set(entry) != {"key", "task_id", "depends_on"}:
            raise InputError("invalid_manifest")
        key, task_id, dependencies = entry["key"], entry["task_id"], entry["depends_on"]
        if (not isinstance(key, str) or not key or key in keyed or not valid_task_id(task_id)
                or task_id in ids or not isinstance(dependencies, list)
                or any(not isinstance(dep, str) or not dep for dep in dependencies)):
            raise InputError("invalid_manifest")
        task = TaskRef(key, task_id, tuple(dict.fromkeys(dependencies)))
        tasks.append(task)
        keyed[key] = task
        ids.add(task_id)

    downstream = {key: [] for key in keyed}
    remaining = {task.key: len(task.depends_on) for task in tasks}
    for task in tasks:
        for prerequisite in task.depends_on:
            if prerequisite not in keyed:
                raise InputError("invalid_manifest")
            downstream[prerequisite].append(task.key)
    ready = deque(key for key, count in remaining.items() if count == 0)
    ordered = []
    while ready:
        key = ready.popleft()
        ordered.append(keyed[key])
        for child in downstream[key]:
            remaining[child] -= 1
            if remaining[child] == 0:
                ready.append(child)
    if len(ordered) != len(tasks):
        raise InputError("invalid_manifest")
    return tasks, ordered


def reject_non_json_number(value):
    raise ValueError("invalid JSON number")


def parse_submission(source):
    try:
        raw = source.decode("utf-8-sig")
        # Inspect key/dependency fields and detect duplicate members throughout
        # the document. The RPC body uses the original number tokens.
        obj = json.loads(raw, object_pairs_hook=unique_object, parse_int=lambda _: None,
                         parse_float=lambda _: None, parse_constant=reject_non_json_number)
    except (ValueError, RecursionError):
        raise InputError("invalid_submission") from None
    if (not isinstance(obj, dict) or set(obj) != {"tasks"} or
            not isinstance(obj["tasks"], list) or not obj["tasks"]):
        raise InputError("invalid_submission")

    dependencies = {}
    for task in obj["tasks"]:
        if not isinstance(task, dict):
            raise InputError("invalid_submission")
        key = task.get("key")
        depends_on = task.get("depends_on", [])
        if (not isinstance(key, str) or not key or key in dependencies or
                not isinstance(depends_on, list) or
                any(not isinstance(dep, str) or not dep for dep in depends_on)):
            raise InputError("invalid_submission")
        dependencies[key] = depends_on
    return raw.encode("utf-8"), dependencies


def read_token(path):
    try:
        flags = os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NONBLOCK", 0)
        with os.fdopen(os.open(path, flags), "rb") as stream:
            mode = os.fstat(stream.fileno()).st_mode
            if not stat.S_ISREG(mode) or (os.name == "posix" and mode & 0o077):
                raise InputError("invalid_token_file")
            raw = stream.read(MAX_TOKEN_BYTES + 3)
    except OSError:
        raise InputError("invalid_token_file") from None
    if raw.endswith(b"\r\n"):
        raw = raw[:-2]
    elif raw.endswith(b"\n"):
        raw = raw[:-1]
    if not raw or len(raw) > MAX_TOKEN_BYTES or any(byte < 33 or byte > 126 for byte in raw):
        raise InputError("invalid_token_file")
    return raw.decode("ascii")


def remaining_time(deadline):
    seconds = deadline - time.monotonic()
    if seconds <= 0:
        raise TimeoutError
    return seconds


class DeadlineSocket(socket.socket):
    def __init__(self, deadline):
        super().__init__(socket.AF_INET, socket.SOCK_STREAM)
        self.deadline = deadline

    def sendall(self, data, flags=0):
        self.settimeout(remaining_time(self.deadline))
        return super().sendall(data, flags)

    def recv_into(self, buffer, nbytes=0, flags=0):
        # http.client reads through socket.makefile(). Each receive shares
        # the same deadline, including when a peer sends a slow response.
        self.settimeout(remaining_time(self.deadline))
        return super().recv_into(buffer, nbytes, flags)


class LoopbackConnection(http.client.HTTPConnection):
    def __init__(self, port, deadline):
        super().__init__("127.0.0.1", port)
        self.deadline = deadline

    def connect(self):
        self.sock = DeadlineSocket(self.deadline)
        self.sock.settimeout(remaining_time(self.deadline))
        self.sock.connect(("127.0.0.1", self.port))


def submission_body(params, key, scope):
    prefix = json.dumps({"jsonrpc": "2.0", "method": "task.submitDag", "id": SUBMIT_REQUEST_ID,
                         "params": {"idempotency_key": key, "idempotency_scope": scope}},
                        separators=(",", ":")).encode("ascii")
    return prefix[:-2] + b"," + params[params.index(b"{") + 1:] + b"}"


def valid_scope(scope):
    return isinstance(scope, str) and re.fullmatch(r"[0-9a-f]{32}:[1-9][0-9]{0,18}", scope) is not None


@contextmanager
def locked_recovery(manifest):
    directory = manifest.with_name(manifest.name + ".submit.recovery")
    try:
        directory.mkdir(mode=0o700, exist_ok=True)
        info = directory.lstat()
        if (not stat.S_ISDIR(info.st_mode) or
                (os.name == "posix" and (info.st_uid != os.getuid() or info.st_mode & 0o077))):
            raise InputError("invalid_recovery_directory")
        flags = os.O_CREAT | os.O_RDWR | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOFOLLOW", 0)
        guard = os.open(directory / "guard", flags, 0o600)
    except OSError:
        raise InputError("recovery_unavailable") from None
    try:
        # Use a lock released by the OS on process exit. Keep the guard file
        # in place so concurrent clients always lock the same filesystem object.
        try:
            if os.name == "nt":
                import msvcrt

                msvcrt.locking(guard, msvcrt.LK_NBLCK, 1)
            else:
                import fcntl

                fcntl.flock(guard, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            raise InputError("manifest_in_use") from None
        yield directory / "request.json"
    finally:
        os.close(guard)


def load_recovery(path):
    flags = (os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NONBLOCK", 0)
             | getattr(os, "O_NOFOLLOW", 0))
    try:
        with os.fdopen(os.open(path, flags), "r", encoding="ascii") as stream:
            info = os.fstat(stream.fileno())
            if (not stat.S_ISREG(info.st_mode) or
                    (os.name == "posix" and (info.st_uid != os.getuid() or info.st_mode & 0o077))):
                raise ValueError("invalid recovery file")
            saved = json.load(stream, object_pairs_hook=unique_object)
        if not isinstance(saved, dict) or set(saved) != {"key", "source_b64", "scope", "body_b64"}:
            raise ValueError("invalid recovery fields")
        key, scope = saved["key"], saved["scope"]
        if (not isinstance(key, str) or re.fullmatch(r"[!-~]{1,128}", key) is None or
                (scope is not None and not valid_scope(scope)) or
                (scope is None) != (saved["body_b64"] is None)):
            raise ValueError("invalid recovery scope")
        body = None if scope is None else base64.b64decode(saved["body_b64"], validate=True)
        return PendingSubmission(key, base64.b64decode(saved["source_b64"], validate=True), scope, body)
    except FileNotFoundError:
        if not os.path.lexists(path):
            return None
        raise InputError("invalid_recovery") from None
    except (OSError, TypeError, ValueError, RecursionError):
        raise InputError("invalid_recovery") from None


@contextmanager
def staged_json(path, data):
    staged = None
    try:
        with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=path.parent,
                                         prefix=".hub-", delete=False) as stream:
            staged = Path(stream.name)
            json.dump(data, stream, ensure_ascii=True, indent=2)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        yield staged
    finally:
        if staged is not None:
            with suppress(OSError):
                staged.unlink()


def save_recovery(path, pending):
    saved = {"key": pending.key, "source_b64": base64.b64encode(pending.source).decode("ascii"),
             "scope": pending.scope,
             "body_b64": None if pending.body is None else base64.b64encode(pending.body).decode("ascii")}
    try:
        with staged_json(path, saved) as staged:
            os.replace(staged, path)
    except OSError:
        raise InputError("recovery_unavailable") from None


def request_submission(port, token, body, deadline):
    try:
        with closing(LoopbackConnection(port, deadline)) as connection:
            connection.request("POST", "/rpc", body, {"Authorization": f"Bearer {token}",
                                                      "Content-Type": "application/json",
                                                      "Connection": "close"})
            with connection.getresponse() as response:
                if response.status in (401, 403):
                    raise SubmissionError("submission_rejected", "authentication")
                if response.status in (400, 404, 405, 411, 413, 415, 417, 431):
                    raise SubmissionError("submission_rejected", response.status)
                if response.status in (408, 429, 500, 502, 503, 504):
                    raise RetryableSubmission("unexpected_http_status")
                if response.status != 200:
                    raise SubmissionError("submission_unknown", "unexpected_http_status")
                raw = response.read()
    except (OSError, http.client.IncompleteRead):
        raise RetryableSubmission("receipt_unavailable") from None
    except (http.client.HTTPException, KeyboardInterrupt):
        raise SubmissionError("submission_unknown", "receipt_unavailable") from None

    try:
        reply = json.loads(raw.decode("utf-8"), object_pairs_hook=unique_object,
                           parse_constant=reject_non_json_number)
        if (not isinstance(reply, dict) or reply.get("jsonrpc") != "2.0" or
                reply.get("id") != SUBMIT_REQUEST_ID or ("result" in reply) == ("error" in reply)):
            raise ValueError("invalid envelope")
        if "error" in reply:
            error = reply["error"]
            if (not isinstance(error, dict) or type(error.get("code")) is not int or
                    not isinstance(error.get("message"), str)):
                raise ValueError("invalid error receipt")
            raise SubmissionError("submission_rejected", error["code"])

        return reply["result"]
    except (ValueError, RecursionError):
        raise SubmissionError("submission_unknown", "invalid_receipt") from None


def submit_rpc(port, token, body, deadline, *, mutating=False, recovering=False):
    code = "receipt_unavailable"
    may_have_committed = recovering
    for attempt in range(SUBMIT_ATTEMPTS):
        now = time.monotonic()
        if now >= deadline:
            break
        try:
            return request_submission(port, token, body, min(deadline, now + SUBMIT_ATTEMPT_TIMEOUT))
        except RetryableSubmission as error:
            code = error.args[0]
            may_have_committed = may_have_committed or mutating
            if attempt + 1 < SUBMIT_ATTEMPTS:
                time.sleep(max(0, min(0.1 * 2 ** attempt, deadline - time.monotonic())))
        except SubmissionError as error:
            outcome, error_code = error.args
            # An internal error can occur while building the receipt after commit.
            if outcome == "submission_rejected" and (may_have_committed or (mutating and error_code == -32603)):
                raise SubmissionError("submission_unknown", error_code) from None
            raise
    raise SubmissionError("submission_unknown", code)


def parse_receipt(result, dependencies):
    try:
        if (not isinstance(result, dict) or type(result.get("replayed")) is not bool or
                not isinstance(result.get("tasks"), list)):
            raise ValueError("invalid task list")
        ids = {}
        for task in result["tasks"]:
            if (not isinstance(task, dict) or not isinstance(task.get("key"), str) or
                    task["key"] in ids or not valid_task_id(task.get("task_id"))):
                raise ValueError("invalid task receipt")
            ids[task["key"]] = task["task_id"]
        if ids.keys() != dependencies.keys():
            raise ValueError("receipt keys differ from submission")
        manifest = [{"key": key, "task_id": ids[key], "depends_on": depends_on}
                    for key, depends_on in dependencies.items()]
        tasks, ordered = parse_manifest(manifest)
    except (InputError, ValueError, RecursionError):
        raise SubmissionError("submission_unknown", "invalid_receipt") from None
    return manifest, tasks, ordered


def submit_and_wait(args):
    admin_token = read_token(args.admin_token_file)
    reader_token = read_token(args.reader_token_file)
    if admin_token == reader_token:
        raise InputError("invalid_token_file")

    path = args.manifest
    if os.path.lexists(path):
        raise InputError("manifest_exists")
    with locked_recovery(path) as recovery:
        if os.path.lexists(path):
            raise InputError("manifest_exists")
        pending = load_recovery(recovery)
        if pending is None and os.path.lexists(path.with_name(path.name + ".submit.lock")):
            raise SubmissionError("submission_unknown", "legacy_recovery_unavailable")
        try:
            source = args.request.read_bytes()
        except FileNotFoundError:
            if pending is None:
                raise InputError("invalid_submission") from None
            source = pending.source
        except OSError:
            raise InputError("invalid_submission") from None
        if pending is not None and source != pending.source:
            raise InputError("recovery_request_mismatch")
        params, dependencies = parse_submission(source)
        if pending is None:
            pending = PendingSubmission(secrets.token_hex(32), source)
            save_recovery(recovery, pending)

        deadline = time.monotonic() + SUBMIT_TIMEOUT
        recovering = pending.scope is not None
        try:
            if pending.scope is None:
                probe = submission_body(params, pending.key, None)
                discovered = submit_rpc(args.port, admin_token, probe, deadline)
                scope = discovered.get("idempotency_scope") if isinstance(discovered, dict) else None
                if not valid_scope(scope):
                    raise SubmissionError("submission_unknown", "invalid_receipt")
                pending = pending._replace(scope=scope, body=submission_body(params, pending.key, scope))
                save_recovery(recovery, pending)
            elif pending.body != submission_body(params, pending.key, pending.scope):
                raise InputError("invalid_recovery")

            result = submit_rpc(args.port, admin_token, pending.body, deadline, mutating=True, recovering=recovering)
        except SubmissionError as error:
            # submit_rpc keeps the outcome unknown if any write may have committed.
            if error.args[0] == "submission_rejected":
                try:
                    recovery.unlink(missing_ok=True)
                except OSError:
                    raise InputError("recovery_unavailable") from None
            raise

        manifest, tasks, ordered = parse_receipt(result, dependencies)
        try:
            # Publish without replacing a destination created during submission.
            with staged_json(path, manifest) as staged:
                if os.name == "nt":
                    os.rename(staged, path)
                else:
                    os.link(staged, path)
        except OSError:
            for row in manifest:
                row["key"] = public_text(row["key"], admin_token, reader_token)
                row["depends_on"] = [public_text(key, admin_token, reader_token) for key in row["depends_on"]]
            return {"outcome": "manifest_save_error", "tasks": manifest,
                    "error": {"code": "manifest_unavailable", "task_id": None}}
        with suppress(OSError):
            recovery.unlink()

    return wait_for_tasks(tasks, ordered, args.port, reader_token, args.timeout, admin_token=admin_token,
                          include_execution=args.include_execution)


def read_execution(execution):
    if not isinstance(execution, dict) or any(field not in execution for field in EXECUTION_FIELDS):
        raise QueryError("invalid_response")
    execution_id = execution["execution_id"]
    exit_code = execution["exit_code"]
    if ((execution_id is not None and not valid_execution_id(execution_id))
            or execution["settlement"] not in ("settled", "unsettled", "unknown", "no_evidence")
            or execution["adapter_outcome"] not in (None, "succeeded", "failed")
            or (exit_code is not None and type(exit_code) is not int)):
        raise QueryError("invalid_response")
    return {field: execution[field] for field in EXECUTION_FIELDS}


def get_task(port, token, task_id, deadline, *, include_execution=False):
    request_id = f"hub-wait-{task_id}"
    params = {"task_id": task_id}
    if include_execution:
        params["include_execution"] = True
    body = json.dumps({"jsonrpc": "2.0", "id": request_id, "method": "task.get", "params": params})
    attempt_deadline = min(deadline, time.monotonic() + 2)
    try:
        with closing(LoopbackConnection(port, attempt_deadline)) as connection:
            connection.request("POST", "/rpc", body, {"Authorization": f"Bearer {token}",
                                                      "Content-Type": "application/json",
                                                      "Connection": "close"})
            with connection.getresponse() as response:
                if response.status in (401, 403):
                    raise QueryError("authentication")
                if response.status in (408, 429, 500, 502, 503, 504):
                    raise RetryableRead
                if response.status != 200:
                    raise QueryError("unexpected_http_status")
                raw = response.read()
    except (OSError, http.client.IncompleteRead):
        raise RetryableRead from None
    except http.client.HTTPException:
        raise QueryError("invalid_response") from None

    try:
        reply = json.loads(raw.decode("utf-8"), object_pairs_hook=unique_object)
    except (ValueError, RecursionError):
        raise QueryError("invalid_response") from None
    if (not isinstance(reply, dict) or reply.get("jsonrpc") != "2.0" or reply.get("id") != request_id
            or ("result" in reply) == ("error" in reply)):
        raise QueryError("invalid_response")
    if "error" in reply:
        error = reply["error"]
        if not isinstance(error, dict) or type(error.get("code")) is not int:
            raise QueryError("invalid_response")
        if error["code"] == -32004:
            raise QueryError("task_not_found")
        if error["code"] == -32603:
            raise RetryableRead
        raise QueryError("rpc_error")

    task = reply["result"]
    if (not isinstance(task, dict) or not valid_task_id(task.get("task_id")) or task["task_id"] != task_id
            or task.get("status") not in TASK_STATUSES
            or any(field not in task or (task[field] is not None and not isinstance(task[field], str))
                   for field in SUMMARY_FIELDS)):
        raise QueryError("invalid_response")
    if include_execution:
        task["execution"] = read_execution(task.get("execution"))
    if time.monotonic() >= deadline:
        raise RetryableRead
    return task


def has_failed(task):
    if task["status"] == "FAILED":
        return True
    error = task["error_summary"] or ""
    return (task["status"] == "PENDING" and
            (error == UNPERSISTED_START_FAILURE or error.startswith(UNPERSISTED_START_FAILURE + "：")))


def blocked_ids(ordered, current):
    failed_paths = set()
    blocked = set()
    for task in ordered:
        observed = current.get(task.task_id)
        if observed is None:
            continue
        if has_failed(observed):
            failed_paths.add(task.key)
        elif observed["status"] == "PENDING" and any(key in failed_paths for key in task.depends_on):
            failed_paths.add(task.key)
            blocked.add(task.task_id)
    return blocked


def public_text(value, *tokens):
    if value is None:
        return value
    for token in tokens:
        if token:
            value = value.replace(token, "[redacted]")
    return "" if any(token and token in value for token in tokens) else value


def report(outcome, tasks=(), ordered=(), latest=None, current=None, tokens=(), error=None, *,
           include_execution=False):
    latest = {} if latest is None else latest
    current = {} if current is None else current
    blocked = blocked_ids(ordered, current)
    rows = []
    for task in tasks:
        view = latest.get(task.task_id, {})
        row = {"key": public_text(task.key, *tokens), "task_id": task.task_id, "status": view.get("status"),
               "blocked": task.task_id in blocked, "current": task.task_id in current}
        for field in SUMMARY_FIELDS:
            row[field] = public_text(view.get(field), *tokens)
        if include_execution:
            row["execution"] = view.get("execution")
        rows.append(row)
    return {"outcome": outcome, "tasks": rows, "error": error}


def wait_for_tasks(tasks, ordered, port, token, timeout, *, admin_token="", include_execution=False):
    deadline = time.monotonic() + timeout
    tokens = token, admin_token
    backoff = 0.1
    latest = {}
    current = {}
    while time.monotonic() < deadline:
        current = {}
        for task in tasks:
            if time.monotonic() >= deadline:
                break
            try:
                view = get_task(port, token, task.task_id, deadline, include_execution=include_execution)
            except RetryableRead:
                continue
            except QueryError as error:
                return report("query_error", tasks, ordered, latest, current, tokens,
                              {"code": error.args[0], "task_id": task.task_id}, include_execution=include_execution)
            latest[task.task_id] = current[task.task_id] = view

        if any(has_failed(view) for view in current.values()):
            return report("failed", tasks, ordered, latest, current, tokens, include_execution=include_execution)
        if any(view["status"] == "RUNNING" and view["settlement_error"] == "结果未知"
               for view in current.values()):
            return report("unknown", tasks, ordered, latest, current, tokens, include_execution=include_execution)
        if len(current) == len(tasks) and all(view["status"] == "FINISHED" for view in current.values()):
            return report("success", tasks, ordered, latest, current, tokens, include_execution=include_execution)

        remaining = deadline - time.monotonic()
        if remaining > 0:
            time.sleep(min(backoff, remaining))
            backoff = min(backoff * 2, 1.0)
    return report("timeout", tasks, ordered, latest, current, tokens, include_execution=include_execution)


def main(argv=None):
    parser = HubParser(prog="hub", description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    wait = commands.add_parser("wait")
    target = wait.add_mutually_exclusive_group(required=True)
    target.add_argument("task_id", nargs="?", type=int)
    target.add_argument("--manifest", type=Path)
    wait.add_argument("--token-file", type=Path, required=True)
    submit = commands.add_parser("submit")
    submit.add_argument("request", type=Path)
    submit.add_argument("--wait", action="store_true", required=True)
    submit.add_argument("--manifest", type=Path, required=True)
    submit.add_argument("--admin-token-file", type=Path, required=True)
    submit.add_argument("--reader-token-file", type=Path, required=True)
    for command in (wait, submit):
        command.add_argument("--port", type=int, default=8765)
        command.add_argument("--timeout", type=float, default=60.0, metavar="SECONDS")
        command.add_argument("--include-execution", action="store_true", help="include execution receipts in queries")
    try:
        args = parser.parse_args(argv)
        if not 1 <= args.port <= 65535 or not math.isfinite(args.timeout) or args.timeout <= 0:
            raise InputError("invalid_arguments")
        if args.command == "submit":
            result = submit_and_wait(args)
        else:
            if args.manifest is None:
                if not valid_task_id(args.task_id):
                    raise InputError("invalid_arguments")
                tasks = ordered = [TaskRef(None, args.task_id, ())]
            else:
                tasks, ordered = read_manifest(args.manifest)
            result = wait_for_tasks(tasks, ordered, args.port, read_token(args.token_file), args.timeout,
                                    include_execution=args.include_execution)
    except InputError as error:
        result = report("input_error", error={"code": error.args[0], "task_id": None})
    except SubmissionError as error:
        outcome, code = error.args
        result = report(outcome, error={"code": code, "task_id": None})
    print(json.dumps(result, ensure_ascii=True))
    return EXIT_CODES[result["outcome"]]


if __name__ == "__main__":
    sys.exit(main())
