"""Measure Qoder CLI session recall and per-request cache usage with synthetic data."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
from time import monotonic
from uuid import uuid4


MODEL = "Qwen3.8-Flash"
SESSION_ROW = re.compile(r"^\s*\d+\. .*\[([0-9a-f-]{36})\]\s*$", re.I)
REQUEST_FIELDS = (
    "input_tokens",
    "output_tokens",
    "cache_read_input_tokens",
    "cache_creation_input_tokens",
    "credits",
    "original_credits",
)
MODEL_FIELDS = (
    "inputTokens",
    "outputTokens",
    "cacheReadInputTokens",
    "cacheCreationInputTokens",
    "credits",
)


def find_cli():
    for executable in ("qoderclicn", "qodercn"):
        location = shutil.which(executable)
        if location:
            return Path(location)
    return Path.home() / ".qoder-cn" / "bin" / "qoderclicn" / "qoderclicn.exe"


def run_cli(cli, cwd, options, environment, prompt=""):
    return subprocess.run(
        [str(cli), *options], cwd=cwd, env=environment, input=prompt,
        capture_output=True, encoding="utf-8", errors="replace", timeout=120,
        check=False,
    )


def list_sessions(cli, cwd, environment, session_id):
    process = run_cli(cli, cwd, ["--list-sessions"], environment)
    sessions = []
    for line in process.stdout.splitlines():
        match = SESSION_ROW.fullmatch(line)
        if match:
            sessions.append(match[1])
    return {"exit_code": process.returncode, "count": len(sessions), "seed_visible": session_id in sessions}


def events_from_output(output):
    for line in output.splitlines():
        try:
            event = json.loads(line)
        except json.JSONDecodeError:
            continue
        if isinstance(event, dict):
            yield event


def select_fields(usage, fields):
    return {key: usage[key] for key in fields if isinstance(usage.get(key), (int, float))}


def run_turn(cli, cwd, environment, label, prompt, expected, *session_options):
    options = ["--print", "--model", MODEL, "--input-format", "text", "--output-format", "stream-json",
               "--tools", "", "--permission-mode", "dont_ask", *session_options]
    start = monotonic()
    process = run_cli(cli, cwd, options, environment, prompt)
    elapsed = round(monotonic() - start, 3)
    events = list(events_from_output(process.stdout))
    result = next((event for event in reversed(events) if event.get("type") == "result"), {})
    startup = next((event for event in events if event.get("type") == "system" and event.get("subtype") == "init"), {})

    # 同一请求可能输出多条 assistant 事件。跳过没有请求 ID 的全零占位，按请求 ID 合并。
    requests = {}
    for event in events:
        if event.get("type") != "assistant":
            continue
        message = event.get("message") or {}
        usage = message.get("usage") or {}
        fields = select_fields(usage, REQUEST_FIELDS)
        request_id = usage.get("request_id")
        if not fields or (not request_id and not any(fields.values())):
            continue
        key = request_id or message.get("id") or str(len(requests))
        requests[key] = {"request_id": request_id, "model": message.get("model"), "usage": fields}

    answer = result.get("result")
    success = process.returncode == 0 and result.get("subtype") == "success" and not result.get("is_error")
    errors = result.get("errors") or []
    if not success and not errors:
        diagnostic = process.stderr.strip() or process.stdout.strip()
        errors = [line for line in diagnostic.splitlines() if line.strip()][:4]

    record = {
        "label": label,
        "workspace": str(cwd),
        "exit_code": process.returncode,
        "success": success,
        "session_id": result.get("session_id") or startup.get("session_id"),
        "startup_model": startup.get("model"),
        "answer": answer,
        "answer_matches": success and isinstance(answer, str) and answer.strip() == expected,
        "errors": errors,
        "elapsed_seconds": elapsed,
        "duration_api_ms": result.get("duration_api_ms"),
        "turn_usage": select_fields(result.get("usage") or {}, REQUEST_FIELDS),
        "assistant_requests": list(requests.values()),
        "session_model_usage": {model: select_fields(usage, MODEL_FIELDS)
                                for model, usage in (result.get("modelUsage") or {}).items()},
    }
    print(label, record["exit_code"], record["session_id"], f"match={record['answer_matches']}",
          "usage=" + json.dumps(record["turn_usage"], ensure_ascii=False), flush=True)
    return record


def seed_prompt(state):
    # 人工填充一个较长、固定的历史前缀，供两条分支使用相同的上下文做缓存对照。
    filler = "\n".join(
        f"Archive note {index:03d}: the sample inventory item is synthetic. "
        "Its category is reference material and no operation is pending for it."
        for index in range(128)
    )
    marker, checkpoint, pending = state
    return (
        "This is a synthetic conversation-recovery experiment. Use no tools and do not write files "
        "or cross-session memory. Keep this temporary workflow state in this conversation only.\n\n"
        f"{filler}\n\n"
        f"Run marker: {marker}\nCheckpoint: {checkpoint}\nPending step: {pending}\n"
        "Acknowledge these three values with exactly READY."
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, default=find_cli(), help="Path to an installed Qoder CN CLI")
    parser.add_argument("--report", type=Path, required=True, help="Path for the JSON result")
    args = parser.parse_args()
    cli = args.cli.resolve(strict=True)
    report_path = args.report.resolve()
    if report_path.exists():
        parser.error("report path already exists")

    # 独立临时目录避免从相同 Git 项目继承会话查找范围。保留目录便于用报告中的 ID 再次恢复。
    root = Path(tempfile.mkdtemp(prefix="agenthub-qoder-resume-"))
    project, other = root / "original", root / "other"
    project.mkdir()
    other.mkdir()
    environment = os.environ.copy()
    for name in ("QODERCN_MEMORY", "QODERCN_MEMORY_USER"):
        environment.pop(name, None)
    # 本机 CLI 1.1.104 内置的 token 显示开关，只在实验子进程生效。
    environment["QODERCN_EXPOSE_TOKEN_USAGE"] = "1"

    marker = uuid4().hex[:16]
    state = (f"probe-{marker}", f"checkpoint-{uuid4().hex[:8]}", f"next-{uuid4().hex[:8]}")
    expected = "|".join(state)
    recall = ("Recall the temporary run marker, checkpoint, and pending step previously given in this "
              "conversation. Use no tools. If any value is absent, reply with exactly UNKNOWN. "
              "Otherwise reply as a single plain line in the order marker|checkpoint|pending_step.")
    report = {"requested_model": MODEL, "qoder_cli": str(cli), "workspace_root": str(root),
              "expected_recall": expected, "turns": []}

    def save_report():
        report_path.parent.mkdir(parents=True, exist_ok=True)
        report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    def measure(cwd, label, prompt, expected_reply, *options):
        record = run_turn(cli, cwd, environment, label, prompt, expected_reply, *options)
        report["turns"].append(record)
        save_report()
        return record

    seed = measure(project, "seed", seed_prompt(state), "READY", "--name", f"Agent Hub resume probe {marker}")
    session_id = seed["session_id"]
    if not seed["answer_matches"] or not session_id:
        raise SystemExit(f"Seed session failed. Inspect {report_path}")

    report["seed_session_id"] = session_id
    report["list_sessions"] = {
        "original": list_sessions(cli, project, environment, session_id),
        "other": list_sessions(cli, other, environment, session_id),
    }
    measure(project, "fresh_same_project", recall, "UNKNOWN")
    # 先从同一原始历史分出两条会话，保证两次续问的初始历史和输入相同。
    measure(project, "fork_first", recall, expected, "--resume", session_id, "--fork-session")
    measure(project, "fork_second", recall, expected, "--resume", session_id, "--fork-session")
    measure(project, "resume_original", recall, expected, "--resume", session_id)
    measure(project, "resume_original_again", recall, expected, "--resume", session_id)
    measure(other, "resume_other_project", recall, expected, "--resume", session_id)
    print(f"Report: {report_path}")


if __name__ == "__main__":
    main()
