"""Run Windows V2 Runtime and appendMessage acceptance with local fake CLIs."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

from cli_runtime_append import JSON_INCLUDE
from hub_authorization_http import persisted
from windows_scheduler_http import MODEL, PENDING, RUNNING, SESSION, Fixture, wait_for
from windows_task_rpc import check_error, get_request, wire
from windows_task_submit_dag import configure_sqlite_admin


OPENCODE, OPENCODE_RUNTIME, CODEX_RUNTIME, QODER_RUNTIME, WORKBUDDY_RUNTIME = range(3, 8)
CODEX_CLI, WORKBUDDY_CLI = 8, 9
APPEND, QUEUE = "append_current_turn", "queue_for_next_turn"


def configure(fixture):
    _, reader = configure_sqlite_admin(fixture)
    for agent, platform, invocation, endpoint in (
        (OPENCODE, "opencode", "cli", "fixture-provider/fixture-model"),
        (OPENCODE_RUNTIME, "opencode", "cli_runtime", "fixture-provider/fixture-model"),
        (CODEX_RUNTIME, "codex", "cli_runtime", MODEL),
        (QODER_RUNTIME, "qoder", "cli_runtime", MODEL),
        (WORKBUDDY_RUNTIME, "workbuddy", "cli_runtime", MODEL),
        (CODEX_CLI, "codex", "cli", MODEL),
        (WORKBUDDY_CLI, "workbuddy", "cli", MODEL),
    ):
        fixture.sql("""INSERT INTO agents (agent_id,name,platform,invoke_type,endpoint,capabilities,enabled)
                       VALUES (?,?,?,?,?,'{}',1)""", (agent, platform, platform, invocation, endpoint))
    fixture.sql("INSERT INTO agent_sessions (session_id, agent_id, external_session_id, workspace) VALUES (?,?,?,?)",
                (SESSION + 1, OPENCODE, "ses_old", str(fixture.workdir)))
    fixture.env.update(FAKE_CLI_LOG=str(fixture.control / "runtime.jsonl"),
                       FAKE_OPENCODE_MODE="hub-wait",
                       FAKE_OPENCODE_FIRST_RELEASE=str(fixture.control / "opencode-first-release"),
                       FAKE_OPENCODE_QUEUE_RELEASE=str(fixture.control / "opencode-queue-release"),
                       FAKE_OPENCODE_FAIL=str(fixture.control / "opencode-fail"),
                       FAKE_CODEX_MODE="hub-completed")
    return reader


def records(fixture):
    try:
        body = Path(fixture.env["FAKE_CLI_LOG"]).read_bytes().rpartition(b"\n")[0]
    except FileNotFoundError:
        return []
    return [json.loads(line) for line in body.splitlines() if line.strip()]


def opencode_requests(fixture, suffix):
    return [record for record in records(fixture) if record.get("dir") == "request" and
            record["path"].split("?", 1)[0].endswith(suffix)]


def opencode_prompts(fixture):
    return [json.loads(record["body"]) for record in opencode_requests(fixture, "/prompt")]


def codex_requests(fixture, method):
    return [record["msg"] for record in records(fixture) if record.get("dir") == "in" and
            record["msg"].get("method") == method]


def append_request(task_id, intent, *, message="synthetic append text", request_id="append"):
    return {"jsonrpc": "2.0", "method": "task.appendMessage", "id": request_id,
            "params": {"task_id": task_id, "intent": intent, "message": message}}


def append_outcome(fixture, task_id, intent, expected, *, message="synthetic append text", request_id="append"):
    result = wire(fixture, append_request(task_id, intent, message=message, request_id=request_id))
    assert result == {"jsonrpc": "2.0", "id": request_id, "result": {"outcome": expected}}, result


def terminal_task(fixture, task_id, status, *, summary=None):
    def terminal():
        view = fixture.get(task_id)
        return view if view["status"] in ("FINISHED", "FAILED") else None

    view = wait_for(terminal, f"task {task_id} terminal receipt")
    assert view["status"] == status and view["settlement_error"] is None, view
    if status == "FINISHED":
        assert view["result_summary"] == summary and view["error_summary"] == "", view
    else:
        assert view["result_summary"] is None and view["error_summary"], view
    reply = wire(fixture, get_request(task_id, "terminal"))
    assert reply == {"jsonrpc": "2.0", "id": "terminal", "result": view}, reply


def running_opencode(fixture, task_id, title):
    def wait_request():
        requests = opencode_requests(fixture, "/wait")
        if not requests:
            view = fixture.get(task_id)
            assert view["status"] != "FAILED", view
        return requests

    wait_for(wait_request, "OpenCode idle wait request")
    assert fixture.task(task_id)[0] == RUNNING and fixture.get(task_id)["status"] == "RUNNING"
    starts = [record for record in records(fixture) if record.get("dir") == "start"]
    assert len(starts) == 1 and starts[0]["requested_port"] == 0 and starts[0]["port"] > 0, starts
    assert Path(starts[0]["workspace"]) == fixture.workdir and starts[0]["port"] != fixture.port, starts
    assert starts[0]["env"] == {"AGENT_HUB_TOKEN": False, "AGENT_HUB_CALLER_CONFIG": False}, starts
    creates = [json.loads(record["body"]) for record in opencode_requests(fixture, "/api/session")]
    assert len(creates) == 1 and Path(creates[0]["location"]["directory"]) == fixture.workdir, creates
    assert creates[0]["model"] == {"id": "fixture-model", "providerID": "fixture-provider"}, creates
    prompts = opencode_prompts(fixture)
    assert len(prompts) == 1 and "delivery" not in prompts[0], prompts
    assert prompts[0]["text"].startswith(f"Task title\n{title}\n"), prompts


def check_ordinary(fixture):
    before = persisted(fixture)
    fixture.request("POST", "/tasks", 422, {"assigned_to": OPENCODE, "title": "bound-opencode",
                                            "instruction": "Reject binding", "agent_session_id": SESSION + 1})
    assert persisted(fixture) == before and records(fixture) == []
    task_id = fixture.post("opencode-ordinary", agent=OPENCODE, bound=False)
    running_opencode(fixture, task_id, "opencode-ordinary")
    Path(fixture.env["FAKE_OPENCODE_FIRST_RELEASE"]).touch()
    terminal_task(fixture, task_id, "FINISHED", summary="OpenCode first answer")
    check_error(wire(fixture, append_request(task_id, QUEUE)), -32004, "append")
    assert len(opencode_prompts(fixture)) == 1
    assert all(record["authorized"] and "permission" not in record["path"]
               for record in records(fixture) if record["dir"] == "request")
    print("PASS OpenCode cli starts once and settles the ordinary task from its complete assistant message", flush=True)


def check_append_invalid(fixture, reader, task_id, waiting_id):
    payload = append_request(task_id, QUEUE)
    check_error(wire(fixture, payload, authorization=reader), -32003, "append")
    notice = {name: value for name, value in payload.items() if name != "id"}
    wire(fixture, notice, 204)
    wire(fixture, [notice], 204)
    batch = wire(fixture, [payload])
    assert len(batch) == 1, batch
    check_error(batch[0], -32600, "append")
    for fields in ({"task_id": True}, {"task_id": 0}, {"intent": "invalid"},
                   {"message": " \t"}, {"message": 1}, {"extra": 0}):
        invalid = {**payload, "params": {**payload["params"], **fields}}
        check_error(wire(fixture, invalid), -32602, "append")
    raw = json.dumps(payload).encode("ascii")
    check_error(wire(fixture, raw[:-2] + br',"messag\u0065":"second"}}'), -32602, "append")
    check_error(wire(fixture, raw[:-1] + br',"p\u0061rams":{}}'), -32600, "append")
    for absent in (waiting_id, 2147483647):
        check_error(wire(fixture, append_request(absent, QUEUE)), -32004, "append")
    assert fixture.task(waiting_id)[0] == PENDING and len(opencode_prompts(fixture)) == 1


def check_queue(fixture, reader):
    task_id = fixture.post("opencode-queue", agent=OPENCODE_RUNTIME, bound=False)
    running_opencode(fixture, task_id, "opencode-queue")
    waiting = fixture.post("waiting-qoder", bound=False)
    check_append_invalid(fixture, reader, task_id, waiting)
    append_outcome(fixture, task_id, APPEND, "unsupported")
    assert len(opencode_prompts(fixture)) == 1
    marker = "OpenCode queued answer"
    append_outcome(fixture, task_id, QUEUE, "accepted", message=marker, request_id=None)
    prompts = opencode_prompts(fixture)
    assert len(prompts) == 2 and prompts[1]["text"] == marker and prompts[1]["delivery"] == "queue", prompts
    assert prompts[1]["id"].startswith("msg_") and fixture.task(task_id)[0] == RUNNING
    Path(fixture.env["FAKE_OPENCODE_FIRST_RELEASE"]).touch()
    wait_for(lambda: any(record["dir"] == "waiting-queued-turn" for record in records(fixture)),
             "OpenCode first turn finish while the queued turn is gated")
    assert fixture.get(task_id)["status"] == "RUNNING" and fixture.calls("waiting-qoder") == []
    Path(fixture.env["FAKE_OPENCODE_QUEUE_RELEASE"]).touch()
    terminal_task(fixture, task_id, "FINISHED", summary=marker)
    check_error(wire(fixture, append_request(task_id, QUEUE)), -32004, "append")
    execution = fixture.check_started(waiting, "waiting-qoder", bound=False)
    fixture.release("waiting-qoder")
    fixture.check_finished(waiting, "waiting-qoder", execution)
    assert len(opencode_prompts(fixture)) == 2
    print("PASS OpenCode queues once during wait, rejects other targets, and settles after the queue drains", flush=True)


def check_opencode_failure(fixture):
    task_id = fixture.post("opencode-failure", agent=OPENCODE_RUNTIME, bound=False)
    running_opencode(fixture, task_id, "opencode-failure")
    Path(fixture.env["FAKE_OPENCODE_FAIL"]).touch()
    Path(fixture.env["FAKE_OPENCODE_FIRST_RELEASE"]).touch()
    terminal_task(fixture, task_id, "FAILED")
    assert len(opencode_prompts(fixture)) == 1
    print("PASS OpenCode failed session does not settle assistant text as success or resend", flush=True)


def start_codex(fixture):
    task_id = fixture.post("codex-runtime", agent=CODEX_RUNTIME, bound=False)
    wait_for(lambda: codex_requests(fixture, "turn/start"), "Codex first turn")
    wait_codex_active(fixture, task_id)
    assert codex_requests(fixture, "turn/steer") == []
    return task_id


def wait_codex_active(fixture, task_id):
    def active():
        reply = wire(fixture, append_request(task_id, QUEUE))
        if "error" in reply:
            check_error(reply, -32004, "append")
            return False
        assert reply["result"] == {"outcome": "unsupported"}, reply
        return True

    wait_for(active, "Codex active binding")
    assert fixture.task(task_id)[0] == RUNNING


def check_codex_delivery(fixture, task_id, *markers):
    attempted = codex_requests(fixture, "turn/steer")
    assert len(attempted) == len(markers) and len(codex_requests(fixture, "turn/start")) == len(markers), attempted
    for request, marker in zip(attempted, markers):
        params = request["params"]
        assert params["threadId"] == "thr_fake" and params["expectedTurnId"] == "turn_fake", params
        assert params["input"][0]["text"] == marker, params
    check_error(wire(fixture, append_request(task_id, APPEND)), -32004, "append")


def check_codex(fixture):
    task_id = start_codex(fixture)
    marker = "Codex same-turn answer"
    append_outcome(fixture, task_id, APPEND, "accepted", message=marker)
    if fixture.env["FAKE_CODEX_MODE"] == "hub-failed":
        terminal_task(fixture, task_id, "FAILED")
    else:
        terminal_task(fixture, task_id, "FINISHED", summary="1\n2\n" + marker)
    check_codex_delivery(fixture, task_id, marker)
    print(f"PASS Codex sends one steer to the same turn and honors {fixture.env['FAKE_CODEX_MODE']} completion",
          flush=True)


def check_slow_append(fixture):
    independent = fixture.post("before-slow-append", bound=False)
    execution = fixture.check_started(independent, "before-slow-append", bound=False)
    fixture.release("before-slow-append")
    fixture.check_finished(independent, "before-slow-append", execution)
    expected = fixture.get(independent)

    task_id = start_codex(fixture)
    release = Path(fixture.env["FAKE_CODEX_STEER_RELEASE"])
    marker = "Codex delayed receipt"

    def query_and_submit():
        reply = wire(fixture, get_request(independent, "independent"))
        assert reply == {"jsonrpc": "2.0", "id": "independent", "result": expected}, reply
        return fixture.post("during-slow-append", agent=CODEX_RUNTIME, bound=False)

    with ThreadPoolExecutor(max_workers=2) as executor:
        append = executor.submit(append_outcome, fixture, task_id, APPEND, "accepted", message=marker)
        try:
            wait_for(lambda: codex_requests(fixture, "turn/steer"), "Codex to receive steer", timeout=3)
            assert not append.done() and not release.exists()
            traffic = executor.submit(query_and_submit)
            try:
                pending = traffic.result(timeout=2)
            except TimeoutError as error:
                raise AssertionError("independent query or submission blocked while steer receipt was withheld") from error
            assert not append.done() and not release.exists()
            assert fixture.task(pending)[0] == PENDING
            pending_request = append_request(pending, APPEND, message="Pending append must never be sent",
                                             request_id="pending-target")
            rejected = executor.submit(wire, fixture, pending_request)
            try:
                reply = rejected.result(timeout=2)
            except TimeoutError as error:
                raise AssertionError("pending append waited behind a held receipt instead of returning -32004") from error
            check_error(reply, -32004, "pending-target")
            assert not append.done() and not release.exists()
            assert fixture.task(pending)[0] == PENDING and len(codex_requests(fixture, "turn/steer")) == 1
        finally:
            release.touch()
        append.result(timeout=5)

    terminal_task(fixture, task_id, "FINISHED", summary="1\n2\n" + marker)
    wait_for(lambda: len(codex_requests(fixture, "turn/start")) == 2, "formerly pending Codex turn")
    wait_codex_active(fixture, pending)
    assert len(codex_requests(fixture, "turn/steer")) == 1
    fresh = "Fresh append to the newly active Codex task"
    append_outcome(fixture, pending, APPEND, "accepted", message=fresh)
    terminal_task(fixture, pending, "FINISHED", summary="1\n2\n" + fresh)
    check_codex_delivery(fixture, pending, marker, fresh)
    print("PASS independent task.get and POST /tasks return before the single delayed steer receipt", flush=True)
    print("PASS pending task append returns -32004 during the delay and no stale text reaches its later turn",
          flush=True)


def check_one_shot(fixture):
    before = persisted(fixture)
    for agent in (QODER_RUNTIME, WORKBUDDY_RUNTIME):
        fixture.post("unsupported-opt-in", expected=422, bound=False, agent=agent)
    assert persisted(fixture) == before and list(fixture.control.glob("*.started")) == []

    text_flags = ["--print", "--input-format", "text", "--output-format", "text"]
    for title, agent, flags in (
        ("qoder-one-shot", 1, text_flags + ["--model", MODEL]),
        ("workbuddy-one-shot", WORKBUDDY_CLI, text_flags + ["--permission-mode", "dontAsk", "--model", MODEL]),
        ("codex-one-shot", CODEX_CLI, ["exec", "--color", "never", "--model", MODEL, "-"]),
    ):
        (fixture.control / f"{title}.capture-prompt").touch()
        task_id = fixture.post(title, agent=agent, bound=False)
        calls = wait_for(lambda: fixture.calls(title), f"{title} CLI startup")
        assert len(calls) == 1, calls
        cwd, *arguments = calls[0].read_text(encoding="utf-8").splitlines()
        assert Path(cwd) == fixture.workdir and arguments == flags, arguments
        state, execution, *_ = fixture.task(task_id)
        assert state == RUNNING
        for intent in (APPEND, QUEUE):
            append_outcome(fixture, task_id, intent, "unsupported", message="NOT-SENT")
        assert b"NOT-SENT" not in calls[0].with_suffix(".prompt").read_bytes()
        fixture.release(title)
        fixture.check_finished(task_id, title, execution)
    assert records(fixture) == []
    print("PASS Codex, Qoder and WorkBuddy one-shot CLI remain unchanged and active appends send nothing", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("agent_hub", type=Path)
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--scratch-root", type=Path, help="existing directory for disposable fixtures")
    args = parser.parse_args()
    compiler_name = shutil.which(args.compiler)
    if os.name != "nt" or not __debug__ or compiler_name is None:
        parser.error("Run on Windows with MinGW and without -O")
    compiler = Path(compiler_name).resolve(strict=True)
    executable = args.agent_hub.resolve(strict=True)
    tests = Path(__file__).resolve().parent
    schema = (tests.parent / "database/schema.sql").read_text(encoding="utf-8-sig")

    with tempfile.TemporaryDirectory(dir=args.scratch_root, prefix="runtime-rpc-") as temp:
        directory = Path(temp).resolve()
        runtime_bin, one_shot_bin = directory / "runtime", directory / "one-shot"
        runtime_bin.mkdir()
        one_shot_bin.mkdir()
        env = {**os.environ, "TMP": str(directory), "TEMP": str(directory)}
        stub = runtime_bin / "qoderclicn.exe"
        for source, target, flags in (
            ("qoder_http_stub.cpp", stub, []),
            ("cli_runtime_fake_opencode.cpp", runtime_bin / "opencode.exe", [f"-I{JSON_INCLUDE}", "-lws2_32"]),
            ("cli_runtime_fake_codex.cpp", runtime_bin / "codex.exe", [f"-I{JSON_INCLUDE}"]),
        ):
            subprocess.run([compiler, "-std=c++17", "-static", "-pthread", tests / source, *flags, "-o", target],
                           check=True, cwd=directory, env=env, timeout=60)
        shutil.copyfile(stub, one_shot_bin / "codex.exe")
        shutil.copyfile(stub, runtime_bin / "codebuddy.exe")

        for name, scenario in (
            ("opencode-ordinary", check_ordinary), ("opencode-queue", check_queue),
            ("opencode-failed", check_opencode_failure), ("codex-completed", check_codex),
            ("codex-failed", check_codex), ("slow-append", check_slow_append), ("one-shot", check_one_shot),
        ):
            fixture = Fixture(directory / name, schema, stub, [compiler.parent])
            reader = configure(fixture)
            if name == "codex-failed":
                fixture.env["FAKE_CODEX_MODE"] = "hub-failed"
            if name == "slow-append":
                fixture.env["FAKE_CODEX_STEER_RELEASE"] = str(fixture.control / "release-steer")
            if name == "one-shot":
                fixture.env["PATH"] = str(one_shot_bin) + os.pathsep + fixture.env["PATH"]
            with fixture.running(executable):
                if name == "opencode-queue":
                    check_queue(fixture, reader)
                else:
                    scenario(fixture)


if __name__ == "__main__":
    main()
