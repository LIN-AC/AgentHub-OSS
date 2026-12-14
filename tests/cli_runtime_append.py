"""CLI Runtime 消息追加回归。

假 CLI 覆盖拒绝、超时、进程退出、凭证过滤和不批准权限请求；加 --real-* 参数时再跑真实 CLI 验收。
本脚本只调用新增的独立工具 cli_runtime_append_tool，不启动 agent_hub，也不接触数据库。
"""

import argparse
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
INCLUDE = ROOT / "include"
JSON_INCLUDE = ROOT / "third_party" / "nlohmann_json" / "include"

RUNTIME_SOURCES = (
    "src/cli_runtime.cpp",
    "src/cli_runtime_process_windows.cpp",
    "src/cli_runtime_jsonrpc.cpp",
    "src/cli_runtime_http_client_windows.cpp",
    "src/codex_app_server_runtime.cpp",
    "src/qoder_acp_runtime.cpp",
    "src/opencode_session_runtime.cpp",
    "src/agent_hub_error.cpp",
    "src/find_execute.cpp",
    "tests/cli_runtime_append_tool.cpp",
)

FAKE_SOURCES = {
    "codex": "tests/cli_runtime_fake_codex.cpp",
    "qoder": "tests/cli_runtime_fake_qoder.cpp",
    "opencode": "tests/cli_runtime_fake_opencode.cpp",
}

HUB_CREDENTIALS = ("AGENT_HUB_TOKEN", "AGENT_HUB_CALLER_CONFIG")


def build(stage: Path, compiler: str):
    tool = stage / "cli_runtime_append_tool.exe"
    command = [compiler, "-std=c++17", "-pthread", f"-I{INCLUDE}", f"-I{JSON_INCLUDE}"]
    command += [str(ROOT / source) for source in RUNTIME_SOURCES]
    command += ["-lws2_32", "-liphlpapi", "-o", str(tool)]
    subprocess.run(command, check=True)

    fakes = {}
    for name, source in FAKE_SOURCES.items():
        target = stage / f"cli_runtime_fake_{name}.exe"
        subprocess.run(
            [compiler, "-std=c++17", "-pthread", f"-I{JSON_INCLUDE}", str(ROOT / source),
             "-lws2_32", "-o", str(target)],
            check=True,
        )
        fakes[name] = target
    return tool, fakes


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


def run_tool(tool: Path, platform: str, mode: str, workspace: Path, cli: Path, environment: dict,
             extra=()):
    command = [str(tool), platform, mode, "--workspace", str(workspace), "--cli", str(cli), *extra]
    completed = subprocess.run(command, capture_output=True, text=True, encoding="utf-8",
                               env=environment, timeout=600)
    lines = [line for line in completed.stdout.splitlines() if line.strip()]
    if not lines:
        raise RuntimeError(f"tool produced no output (exit {completed.returncode}): {completed.stderr}")
    return completed.returncode, json.loads(lines[-1])


def read_log(path: Path):
    if not path.exists():
        return []
    return [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines() if line.strip()]


def fake_environment(log_path: Path, mode_variable: str = "", mode: str = ""):
    environment = os.environ.copy()
    for name in HUB_CREDENTIALS:
        environment[name] = f"hub-fixture-bearer-{name.lower()}"
    environment["FAKE_CLI_LOG"] = str(log_path)
    if mode_variable and mode:
        environment[mode_variable] = mode
    return environment


def start_record(records):
    for record in records:
        if record.get("dir") == "start":
            return record
    return {}


def count_requests(records, predicate):
    return sum(1 for record in records if predicate(record))


class Checker:
    def __init__(self):
        self.failures = []

    def expect(self, condition, message):
        if not condition:
            self.failures.append(message)
        return condition


def codex_scenario(tool, fake, stage, mode, intent_mode, checker):
    workspace = Path(tempfile.mkdtemp(prefix="agenthub-fake-codex-"))
    log_path = stage / f"codex-{mode}-{intent_mode}.jsonl"
    if log_path.exists():
        log_path.unlink()
    environment = fake_environment(log_path, "FAKE_CODEX_MODE", mode)
    exit_code, report = run_tool(tool, "codex", intent_mode, workspace, fake, environment,
                                 ("--timeout-ms", "3000", "--wait-ms", "3000"))
    records = read_log(log_path)
    start = start_record(records)
    steers = count_requests(records, lambda record: record.get("dir") == "in"
                            and record.get("msg", {}).get("method") == "turn/steer")
    label = f"codex/{mode}/{intent_mode}"

    checker.expect(exit_code == 0, f"{label}: tool exit {exit_code}: {report}")
    checker.expect(start.get("env", {}).get("AGENT_HUB_TOKEN") is False,
                   f"{label}: AGENT_HUB_TOKEN leaked into the CLI environment")
    checker.expect(start.get("env", {}).get("AGENT_HUB_CALLER_CONFIG") is False,
                   f"{label}: AGENT_HUB_CALLER_CONFIG leaked into the CLI environment")

    outcome = report.get("append", {}).get("outcome")
    if intent_mode == "append-next-turn":
        checker.expect(outcome == "unsupported", f"{label}: expected unsupported, got {outcome}")
        checker.expect(steers == 0, f"{label}: nothing may be sent, saw {steers} turn/steer requests")
        return label, report

    if mode == "accept":
        checker.expect(outcome == "accepted", f"{label}: expected accepted, got {outcome}")
        checker.expect(steers == 1, f"{label}: expected exactly one turn/steer, saw {steers}")
        checker.expect(report.get("execution", {}).get("marker_in_agent_text") is True,
                       f"{label}: marker missing from the current turn output")
    elif mode == "reject":
        checker.expect(outcome == "rejected", f"{label}: expected rejected, got {outcome}")
        checker.expect("no active turn" in report.get("append", {}).get("evidence", ""),
                       f"{label}: rejection evidence lost the CLI error")
        checker.expect(steers == 1, f"{label}: expected exactly one turn/steer, saw {steers}")
    elif mode == "hang":
        checker.expect(outcome == "delivery-unknown", f"{label}: expected delivery-unknown, got {outcome}")
        checker.expect(steers == 1, f"{label}: timeout must not resend, saw {steers} turn/steer requests")
    elif mode == "exit":
        checker.expect(outcome == "delivery-unknown", f"{label}: expected delivery-unknown, got {outcome}")
        checker.expect(steers == 1, f"{label}: expected exactly one turn/steer, saw {steers}")
    elif mode == "approval":
        checker.expect(outcome == "accepted", f"{label}: expected accepted, got {outcome}")
        decisions = [record for record in records if record.get("dir") == "approval-decision"]
        checker.expect(len(decisions) == 1, f"{label}: expected one approval decision, saw {len(decisions)}")
        if decisions:
            decision = decisions[0]["msg"].get("result", {}).get("decision")
            checker.expect(decision == "decline", f"{label}: approval must be declined, got {decision}")
    elif mode in ("malformed", "no-turn-id", "wrong-turn-id", "error-not-object",
                  "error-no-code", "error-and-result"):
        checker.expect(outcome == "delivery-unknown",
                       f"{label}: a reply without a verifiable turn id must be delivery-unknown, got {outcome}")
        checker.expect(steers == 1, f"{label}: expected exactly one turn/steer, saw {steers}")
    elif mode == "completed-first":
        checker.expect(outcome == "rejected", f"{label}: expected rejected, got {outcome}")
        execution = report.get("execution", {})
        checker.expect(execution.get("active_turn_id_after") == "",
                       f"{label}: a finished turn must not be marked active again")
        checker.expect(execution.get("turn_completed_observed") is True,
                       f"{label}: the finished turn must be observed without waiting")
    return label, report


def init_failure_scenario(tool, fake, stage, platform, mode_variable, checker):
    workspace = Path(tempfile.mkdtemp(prefix=f"agenthub-fake-{platform}-init-"))
    log_path = stage / f"{platform}-init-fail.jsonl"
    if log_path.exists():
        log_path.unlink()
    environment = fake_environment(log_path, mode_variable, "init-fail")
    started = time.monotonic()
    exit_code, report = run_tool(tool, platform, "bind-only", workspace, fake, environment,
                                 ("--timeout-ms", "3000", "--wait-ms", "3000"))
    elapsed = time.monotonic() - started
    label = f"{platform}/init-fail"
    checker.expect(exit_code == 3, f"{label}: expected a clean failure (exit 3), got {exit_code}: {report}")
    checker.expect(bool(report.get("error")), f"{label}: expected an error report, got {report}")
    checker.expect(elapsed < 20, f"{label}: teardown must not hang, took {elapsed:.1f}s")
    return label, report


def terminate_logged_processes(records):
    for record in records:
        if record.get("dir") != "squatter-start":
            continue
        pid = record.get("pid")
        if not pid:
            continue
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            pass


def opencode_boundary_scenario(tool, fake, stage, url_mode, checker):
    workspace = Path(tempfile.mkdtemp(prefix="agenthub-fake-opencode-boundary-"))
    log_path = stage / f"opencode-boundary-{url_mode}.jsonl"
    if log_path.exists():
        log_path.unlink()
    port = str(free_port())
    for suffix in (".squatter-ready",):
        stale = Path(str(log_path) + suffix)
        if stale.exists():
            stale.unlink()
    environment = fake_environment(log_path)
    environment["FAKE_OPENCODE_URL_MODE"] = url_mode
    exit_code, report = run_tool(tool, "opencode", "bind-only", workspace, fake, environment,
                                 ("--port", port, "--timeout-ms", "3000", "--wait-ms", "3000"))
    records = read_log(log_path)
    requests = [record for record in records if record.get("dir") == "request"]
    squatter_requests = [record for record in records if record.get("dir") == "squatter-request"]
    squatter_started = [record for record in records if record.get("dir") == "squatter-start"]

    terminate_logged_processes(records)
    label = f"opencode/boundary/{url_mode}"
    checker.expect(exit_code == 3, f"{label}: expected a clean failure (exit 3), got {exit_code}: {report}")
    checker.expect(bool(report.get("error")), f"{label}: expected an error report, got {report}")
    if url_mode == "hand-over":
        # 交接前由本次启动的服务处理的首个请求是合法的；交接之后不得再有请求。
        checker.expect(len(requests) == 1,
                       f"{label}: only the pre-handover request may exist, saw {len(requests)}")
    else:
        checker.expect(not requests, f"{label}: no credential may be sent, saw {len(requests)} requests")
    checker.expect(not squatter_requests,
                   f"{label}: the process that took over the port must receive nothing, "
                   f"saw {len(squatter_requests)} requests")
    if url_mode == "hand-over":
        checker.expect(squatter_started,
                       f"{label}: the replacement process must already be listening")
        checker.expect("not owned by the started process" in str(report.get("error", "")),
                       f"{label}: expected an ownership failure, got {report.get('error')}")
    return label, report


def opencode_identity_scenario(tool, fake, stage, checker):
    workspace = Path(tempfile.mkdtemp(prefix="agenthub-fake-opencode-identity-"))
    log_path = stage / "opencode-info-wrong-pid.jsonl"
    if log_path.exists():
        log_path.unlink()
    port = str(free_port())
    environment = fake_environment(log_path, "FAKE_OPENCODE_MODE", "info-wrong-pid")
    exit_code, report = run_tool(tool, "opencode", "bind-only", workspace, fake, environment,
                                 ("--port", port, "--timeout-ms", "3000", "--wait-ms", "3000"))
    records = read_log(log_path)
    requests = [record for record in records if record.get("dir") == "request"]
    label = "opencode/identity/info-wrong-pid"
    checker.expect(exit_code == 3, f"{label}: expected a clean failure (exit 3), got {exit_code}: {report}")
    checker.expect("pid does not match the started process" in str(report.get("error", "")),
                   f"{label}: expected a service identity failure, got {report.get('error')}")
    checker.expect(all(record.get("path") == "/api/info" for record in requests),
                   f"{label}: only the info probe may be sent, saw {[r.get('path') for r in requests]}")
    return label, report


def opencode_scenario(tool, fake, stage, mode, intent_mode, checker):
    workspace = Path(tempfile.mkdtemp(prefix="agenthub-fake-opencode-"))
    log_path = stage / f"opencode-{mode}-{intent_mode}.jsonl"
    if log_path.exists():
        log_path.unlink()
    port = str(free_port())
    environment = fake_environment(log_path, "FAKE_OPENCODE_MODE", mode)
    exit_code, report = run_tool(tool, "opencode", intent_mode, workspace, fake, environment,
                                 ("--port", port, "--timeout-ms", "3000", "--wait-ms", "4000"))
    records = read_log(log_path)
    start = start_record(records)
    requests = [record for record in records if record.get("dir") == "request"]
    queue_prompts = count_requests(
        requests,
        lambda record: record.get("path", "").endswith("/prompt")
        and '"delivery":"queue"' in record.get("body", "").replace(" ", ""))
    permission_calls = count_requests(requests, lambda record: "permission" in record.get("path", ""))
    label = f"opencode/{mode}/{intent_mode}"

    checker.expect(exit_code == 0, f"{label}: tool exit {exit_code}: {report}")
    checker.expect(start.get("env", {}).get("AGENT_HUB_TOKEN") is False,
                   f"{label}: AGENT_HUB_TOKEN leaked into the CLI environment")
    checker.expect(start.get("env", {}).get("AGENT_HUB_CALLER_CONFIG") is False,
                   f"{label}: AGENT_HUB_CALLER_CONFIG leaked into the CLI environment")
    checker.expect(all(record.get("authorized") for record in requests),
                   f"{label}: every request must carry the runtime password")
    checker.expect(permission_calls == 0, f"{label}: runtime must not answer permission requests")

    outcome = report.get("append", {}).get("outcome")
    if intent_mode == "append-current-turn":
        checker.expect(outcome == "unsupported", f"{label}: expected unsupported, got {outcome}")
        checker.expect(queue_prompts == 0,
                       f"{label}: nothing may be sent, saw {queue_prompts} queued prompts")
        return label, report

    if mode == "accept":
        checker.expect(outcome == "accepted", f"{label}: expected accepted, got {outcome}")
        checker.expect(queue_prompts == 1, f"{label}: expected one queued prompt, saw {queue_prompts}")
        execution = report.get("execution", {})
        checker.expect(bool(execution.get("inbox_ids_after_append")),
                       f"{label}: queued item missing from the inbox")
        checker.expect(execution.get("marker_seen") is True, f"{label}: marker never executed")
        checker.expect(execution.get("marker_message_index") == 1,
                       f"{label}: marker must run in the next turn, got index "
                       f"{execution.get('marker_message_index')}")
        checker.expect(execution.get("turn1_done_in_first_message") is True,
                       f"{label}: the in-flight turn must finish undisturbed")
    elif mode == "reject":
        checker.expect(outcome == "rejected", f"{label}: expected rejected, got {outcome}")
        checker.expect("409" in report.get("append", {}).get("evidence", ""),
                       f"{label}: rejection evidence lost the HTTP status")
        checker.expect(queue_prompts == 1, f"{label}: expected one queued prompt, saw {queue_prompts}")
    elif mode == "hang":
        checker.expect(outcome == "delivery-unknown", f"{label}: expected delivery-unknown, got {outcome}")
        checker.expect(queue_prompts == 1,
                       f"{label}: timeout must not resend, saw {queue_prompts} queued prompts")
    elif mode == "exit":
        checker.expect(outcome == "delivery-unknown", f"{label}: expected delivery-unknown, got {outcome}")
        checker.expect(queue_prompts == 1, f"{label}: expected one queued prompt, saw {queue_prompts}")
    elif mode in ("accept-no-id", "accept-wrong-delivery", "accept-wrong-id", "accept-wrong-session"):
        checker.expect(outcome == "delivery-unknown",
                       f"{label}: a 200 without a verifiable queue receipt must be delivery-unknown, got {outcome}")
        checker.expect(queue_prompts == 1, f"{label}: expected one queued prompt, saw {queue_prompts}")
    return label, report


def qoder_scenario(tool, fake, stage, intent_mode, checker):
    workspace = Path(tempfile.mkdtemp(prefix="agenthub-fake-qoder-"))
    log_path = stage / f"qoder-{intent_mode}.jsonl"
    if log_path.exists():
        log_path.unlink()
    environment = fake_environment(log_path)
    exit_code, report = run_tool(tool, "qoder", intent_mode, workspace, fake, environment,
                                 ("--timeout-ms", "3000", "--wait-ms", "3000"))
    records = read_log(log_path)
    start = start_record(records)
    prompts = count_requests(records, lambda record: record.get("dir") == "in"
                             and record.get("msg", {}).get("method") == "session/prompt")
    decisions = [record for record in records if record.get("dir") == "permission-decision"]
    label = f"qoder/{intent_mode}"

    checker.expect(exit_code == 0, f"{label}: tool exit {exit_code}: {report}")
    checker.expect(start.get("env", {}).get("AGENT_HUB_TOKEN") is False,
                   f"{label}: AGENT_HUB_TOKEN leaked into the CLI environment")
    checker.expect(start.get("env", {}).get("AGENT_HUB_CALLER_CONFIG") is False,
                   f"{label}: AGENT_HUB_CALLER_CONFIG leaked into the CLI environment")
    checker.expect(report.get("append", {}).get("outcome") == "unsupported",
                   f"{label}: expected unsupported, got {report.get('append', {}).get('outcome')}")
    checker.expect(prompts == 1, f"{label}: append must not send, saw {prompts} session/prompt requests")
    checker.expect(len(decisions) == 1, f"{label}: expected one permission decision")
    if decisions:
        outcome = decisions[0]["msg"].get("result", {}).get("outcome", {}).get("outcome")
        checker.expect(outcome == "cancelled", f"{label}: permission must be cancelled, got {outcome}")
    return label, report


def real_environment(platform):
    environment = os.environ.copy()
    for name in HUB_CREDENTIALS:
        environment.pop(name, None)
    if platform == "qoder":
        # README 要求：桌面端注入的 SDK 变量会让 Qoder CLI 走已下线的 worker 会话。
        for name in list(environment):
            if name.startswith("QODER_AGENT_SDK_") or name.startswith("CODEBUDDY_"):
                environment.pop(name)
    return environment


def real_scenario(tool, platform, mode, cli, workspace, extra, checker, expectations):
    environment = real_environment(platform)
    exit_code, report = run_tool(tool, platform, mode, workspace, cli, environment, extra)
    label = f"real/{platform}/{mode}"
    checker.expect(exit_code == 0, f"{label}: tool exit {exit_code}: {report}")
    for description, predicate in expectations:
        checker.expect(predicate(report), f"{label}: {description} failed: {report}")
    return label, report


def codex_expectations(report):
    """真实 CLI 的断言按契约走：轮次在途就必须受理，不在途就不得受理。"""
    if report.get("in_flight", {}).get("observed"):
        return (("append must be accepted",
                 lambda item: item.get("append", {}).get("outcome") == "accepted"),
                ("steer must stay in the current turn",
                 lambda item: item.get("execution", {}).get("turn_started_count") == 1
                 and item.get("execution", {}).get("turn_completed_count") == 1),
                ("marker must appear in the current turn",
                 lambda item: item.get("execution", {}).get("marker_in_agent_text") is True))
    return (("append must not be accepted without an in-flight turn",
             lambda item: item.get("append", {}).get("outcome") in ("rejected", "delivery-unknown")),
            ("nothing may be appended",
             lambda item: item.get("execution", {}).get("marker_in_agent_text") is False))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--stage", type=Path, default=None)
    parser.add_argument("--real-codex", type=Path)
    parser.add_argument("--real-opencode", type=Path)
    parser.add_argument("--real-qoder", type=Path)
    parser.add_argument("--real-model", default="", help="OpenCode model id")
    parser.add_argument("--real-provider", default="", help="OpenCode provider id")
    parser.add_argument("--real-codex-model", default="", help="Codex model id; empty uses the CLI default")
    parser.add_argument("--real-qoder-model", default="")
    parser.add_argument("--real-count", type=int, default=120)
    args = parser.parse_args()

    if os.name != "nt":
        parser.error("this regression only runs on Windows")

    stage = (args.stage or Path(tempfile.mkdtemp(prefix="agenthub-cli-runtime-stage-"))).resolve()
    stage.mkdir(parents=True, exist_ok=True)
    tool, fakes = build(stage, args.compiler)

    checker = Checker()
    results = []

    for mode in ("accept", "reject", "hang", "exit", "approval", "malformed", "no-turn-id",
                 "wrong-turn-id", "error-not-object", "error-no-code", "error-and-result",
                 "completed-first"):
        results.append(codex_scenario(tool, fakes["codex"], stage, mode, "append-current-turn", checker))
    results.append(codex_scenario(tool, fakes["codex"], stage, "accept", "append-next-turn", checker))

    for mode in ("accept", "reject", "hang", "exit", "accept-no-id", "accept-wrong-delivery",
                 "accept-wrong-id", "accept-wrong-session"):
        results.append(opencode_scenario(tool, fakes["opencode"], stage, mode, "append-next-turn", checker))
    results.append(opencode_scenario(tool, fakes["opencode"], stage, "accept", "append-current-turn", checker))

    for intent_mode in ("append-current-turn", "append-next-turn"):
        results.append(qoder_scenario(tool, fakes["qoder"], stage, intent_mode, checker))

    results.append(init_failure_scenario(tool, fakes["codex"], stage, "codex", "FAKE_CODEX_MODE", checker))
    results.append(init_failure_scenario(tool, fakes["qoder"], stage, "qoder", "FAKE_QODER_MODE", checker))
    for url_mode in ("wrong-port", "remote-host", "no-listen", "hand-over"):
        results.append(opencode_boundary_scenario(tool, fakes["opencode"], stage, url_mode, checker))
    results.append(opencode_identity_scenario(tool, fakes["opencode"], stage, checker))

    if args.real_codex:
        workspace = Path(tempfile.mkdtemp(prefix="agenthub-real-codex-"))
        extra = ("--count", str(args.real_count), "--timeout-ms", "60000", "--wait-ms", "240000")
        if args.real_codex_model:
            extra += ("--model", args.real_codex_model)
        exit_code, codex_report = run_tool(tool, "codex", "append-current-turn", workspace,
                                           args.real_codex, real_environment("codex"), extra)
        checker.expect(exit_code == 0, f"real/codex: tool exit {exit_code}: {codex_report}")
        for description, predicate in codex_expectations(codex_report):
            checker.expect(predicate(codex_report), f"real/codex: {description} failed: {codex_report}")
        results.append(("real/codex/append-current-turn", codex_report))

    if args.real_opencode:
        workspace = Path(tempfile.mkdtemp(prefix="agenthub-real-opencode-"))
        extra = ("--count", str(args.real_count), "--port", str(free_port()),
                 "--timeout-ms", "60000", "--wait-ms", "240000")
        if args.real_model and args.real_provider:
            extra += ("--model", args.real_model, "--provider", args.real_provider)
        results.append(real_scenario(
            tool, "opencode", "append-next-turn", args.real_opencode, workspace, extra, checker,
            (("append must be accepted",
              lambda report: report.get("append", {}).get("outcome") == "accepted"),
             ("queued item must sit in the inbox",
              lambda report: bool(report.get("execution", {}).get("inbox_ids_after_append"))),
             ("the queued message must not enter the current turn",
              lambda report: report.get("execution", {}).get("marker_in_first_message") is False),
             ("marker must run in a later turn",
              lambda report: report.get("execution", {}).get("marker_seen") is True
              and report.get("execution", {}).get("marker_message_index", 0) >= 1))))

    if args.real_qoder:
        workspace = Path(tempfile.mkdtemp(prefix="agenthub-real-qoder-"))
        extra = ("--count", str(args.real_count), "--timeout-ms", "60000", "--wait-ms", "180000")
        if args.real_qoder_model:
            extra += ("--model", args.real_qoder_model)
        for intent_mode in ("append-current-turn", "append-next-turn"):
            results.append(real_scenario(
                tool, "qoder", intent_mode, args.real_qoder, workspace, extra, checker,
                (("append must stay unsupported",
                  lambda report: report.get("append", {}).get("outcome") == "unsupported"),
                 ("nothing may be appended",
                  lambda report: report.get("execution", {}).get("marker_in_agent_text") is False),
                 ("the first turn must still return a result",
                  lambda report: bool(report.get("execution", {}).get("first_turn_stop_reason"))))))

    print(json.dumps({"stage": str(stage), "scenarios": [label for label, _ in results]},
                     ensure_ascii=False, indent=2))
    for label, report in results:
        print(f"--- {label} ---")
        print(json.dumps(report, ensure_ascii=False, indent=2))

    if checker.failures:
        print("FAILURES:")
        for failure in checker.failures:
            print(" -", failure)
        return 1
    print(f"OK: {len(results)} scenarios, no failures")
    return 0


if __name__ == "__main__":
    sys.exit(main())
