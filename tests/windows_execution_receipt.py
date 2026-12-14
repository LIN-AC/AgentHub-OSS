"""Validate opt-in execution evidence with a temporary Windows Hub and gated fake Qoder."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from hub_authorization_http import request
from windows_hub_submit_wait import client_process, prepare_submission, read_manifest, read_result, relay_requests
from windows_scheduler_http import FINISHED, RUNNING, Fixture, reject_terminal_update, wait_for
from windows_task_rpc import check_error, get_request, wire
from windows_task_submit_dag import configure_sqlite_admin, enable_submission, task


SUMMARY_FIELDS = {"task_id", "status", "result_summary", "error_summary", "settlement_error"}
ARTIFACT = b"expected independently verified bytes\n"


def evidence(execution_id, settlement, adapter_outcome=None):
    return {"execution_id": execution_id, "settlement": settlement, "adapter_outcome": adapter_outcome, "exit_code": None}


def get_evidence(fixture, reader, task_id, expected):
    call = get_request(task_id, "with-execution")
    call["params"]["include_execution"] = True
    reply = wire(fixture, call, authorization=reader)
    view = {**fixture.get(task_id), "execution": expected}
    assert reply == {"jsonrpc": "2.0", "id": "with-execution", "result": view}, reply
    if expected["execution_id"] is not None:
        assert type(reply["result"]["execution"]["execution_id"]) is int
    return reply["result"]


def check_envelope(fixture, reader, task_id):
    legacy = fixture.get(task_id)
    assert set(legacy) == SUMMARY_FIELDS, legacy
    for flag in (None, False):
        call = get_request(task_id, "legacy-shape")
        if flag is not None:
            call["params"]["include_execution"] = flag
        assert wire(fixture, call, authorization=reader) == {
            "jsonrpc": "2.0", "id": "legacy-shape", "result": legacy
        }
    for invalid in (None, 0, 1, "true", [], {}):
        call = get_request(task_id, "bad-flag")
        call["params"]["include_execution"] = invalid
        check_error(wire(fixture, call, authorization=reader), -32602, "bad-flag")
    request(fixture, reader, "GET", f"/tasks/{task_id}", 403)


def wait_for_start(fixture, task_id, title):
    wait_for(lambda: fixture.calls(title), f"{title} CLI start")
    status, execution_id, *_ = fixture.task(task_id)
    assert status == RUNNING and type(execution_id) is int and execution_id > 0
    return execution_id


def make_plan(fixture, task_id, execution_id, title, content=ARTIFACT):
    directory = fixture.database.parent
    artifact = directory / f"{title}.bin"
    if content is not None:
        artifact.write_bytes(content)
    plan = {"task_id": task_id, "execution_id": execution_id, "path": artifact.name,
            "sha256": hashlib.sha256(ARTIFACT).hexdigest()}
    return plan


def verify(verifier, fixture, plan, receipt, expected_exit, outcome, *, reason=None):
    plan_file = fixture.database.parent / "plan.json"
    receipt_file = fixture.database.parent / "receipt.json"
    plan_file.write_text(json.dumps(plan), encoding="ascii")
    receipt_file.write_text(json.dumps(receipt), encoding="ascii")
    process = subprocess.run([sys.executable, "-B", verifier, plan_file, receipt_file], cwd=fixture.workdir,
                             capture_output=True, timeout=8)
    assert process.returncode == expected_exit, (process.returncode, process.stdout, process.stderr)
    result = json.loads(process.stdout)
    assert result["outcome"] == outcome, result
    assert (result["task_id"], result["execution_id"]) == (plan["task_id"], plan["execution_id"]), result
    if reason is not None:
        assert result["reason"] == reason, result
    if outcome == "passed":
        assert result["actual_sha256"] == plan["sha256"], result


def check_artifacts(fixture, reader, client, verifier):
    for title, content, reason in (("missing-artifact", None, "artifact_missing"),
                                   ("wrong-artifact", b"incorrect fixture bytes", "sha256_mismatch")):
        task_id = fixture.post(title, bound=False)
        execution_id = wait_for_start(fixture, task_id, title)
        # Seal a caller-owned plan while the CLI is still running. The fixture stages the file, if any.
        plan = make_plan(fixture, task_id, execution_id, title, content)
        running = get_evidence(fixture, reader, task_id, evidence(execution_id, "no_evidence"))
        assert running["status"] == "RUNNING", running
        fixture.release(title)
        fixture.check_finished(task_id, title, execution_id)
        result = get_evidence(fixture, reader, task_id, evidence(execution_id, "settled", "succeeded"))
        assert result["status"] == "FINISHED", result
        verify(verifier, fixture, plan, result, 1, "failed", reason=reason)

    title = "correct-artifact"
    params = json.dumps({"tasks": [task("artifact", title)]}).encode("ascii")
    manifest, reader_file, args = prepare_submission(fixture, reader, params)
    with relay_requests(fixture, reader, manifest) as relay:
        with client_process(client, fixture, relay, *args, "--include-execution") as process:
            rows = read_manifest(manifest, process)
            task_id = rows[0]["task_id"]
            execution_id = wait_for_start(fixture, task_id, title)
            plan = make_plan(fixture, task_id, execution_id, title)
            fixture.release(title)
            submitted = read_result(process, 0, "success")
        with client_process(client, fixture, relay, "wait", "--manifest", manifest, "--token-file", reader_file,
                            "--include-execution") as process:
            waited = read_result(process, 0, "success")
        assert waited == submitted, (waited, submitted)

    fixture.check_finished(task_id, title, execution_id)
    result = get_evidence(fixture, reader, task_id, evidence(execution_id, "settled", "succeeded"))
    assert submitted["tasks"] == [{"key": "artifact", **result, "blocked": False, "current": True}], submitted
    check_envelope(fixture, reader, task_id)
    verify(verifier, fixture, plan, result, 0, "passed")
    verify(verifier, fixture, plan, waited, 0, "passed")
    for outcome in ("failed", None):
        inconsistent = {**result, "execution": {**result["execution"], "adapter_outcome": outcome}}
        verify(verifier, fixture, plan, inconsistent, 2, "not_verified", reason="adapter_not_succeeded")
    missing_outcome = {key: value for key, value in result["execution"].items() if key != "adapter_outcome"}
    verify(verifier, fixture, plan, {**result, "execution": missing_outcome}, 2, "not_verified",
           reason="adapter_not_succeeded")
    verify(verifier, fixture, {**plan, "execution_id": execution_id + 1}, result, 2, "not_verified",
           reason="execution_mismatch")
    stale = {**waited, "tasks": [{**waited["tasks"][0], "current": False}]}
    verify(verifier, fixture, plan, stale, 2, "not_verified")
    print("PASS all three fake CLI calls finished; only the correct artifact and current generation pass verification", flush=True)
    print("PASS opt-in submit and wait report execution; default RPC and REST keep five fields and the reader remains read-only",
          flush=True)


def check_unsettled(fixture, reader, verifier):
    title = "receipt-unsettled"
    task_id = fixture.post(title, bound=False)
    execution_id = wait_for_start(fixture, task_id, title)
    plan = make_plan(fixture, task_id, execution_id, title)
    reject_terminal_update(fixture, task_id)
    fixture.release(title)
    wait_for(lambda: fixture.runs(task_id) == [(execution_id, 1)], "matching unsettled receipt")
    result = get_evidence(fixture, reader, task_id, evidence(execution_id, "unsettled", "succeeded"))
    assert result["status"] == "RUNNING" and result["settlement_error"] == "执行结束，未结算", result
    verify(verifier, fixture, plan, result, 2, "not_verified")

    # Remove the matching receipt and leave successful evidence for a different execution only.
    old_execution_id = execution_id - 1 if execution_id > 1 else execution_id + 1
    fixture.sql("DELETE FROM task_runs WHERE task_id=? AND execution_id=?", (task_id, execution_id))
    fixture.sql("INSERT INTO task_runs(task_id,execution_id,outcome) VALUES (?,?,1)", (task_id, old_execution_id))
    result = get_evidence(fixture, reader, task_id, evidence(execution_id, "no_evidence"))
    assert result["status"] == "RUNNING" and result["settlement_error"] is None, result
    verify(verifier, fixture, plan, result, 2, "not_verified")
    assert len(fixture.calls(title)) == 1
    print("PASS adapter success without settlement and receipt for an old execution cannot pass verification", flush=True)


def check_unknown(fixture, reader, verifier):
    title = "receipt-unknown"
    task_id = fixture.post(title, bound=False)
    execution_id = wait_for_start(fixture, task_id, title)
    plan = make_plan(fixture, task_id, execution_id, title)
    reject_terminal_update(fixture, task_id)
    fixture.sql(f"""CREATE TRIGGER reject_receipt BEFORE INSERT ON task_runs WHEN NEW.task_id={task_id}
                    BEGIN SELECT RAISE(IGNORE); END""")
    fixture.release(title)
    wait_for(lambda: fixture.get(task_id)["settlement_error"] == "结果未知", "process-local result-unknown signal")
    result = get_evidence(fixture, reader, task_id, evidence(execution_id, "unknown"))
    assert result["status"] == "RUNNING" and fixture.runs(task_id) == [] and len(fixture.calls(title)) == 1, result
    verify(verifier, fixture, plan, result, 2, "not_verified")
    print("PASS zero-row receipt leaves the execution unknown and ineligible for artifact verification", flush=True)


def check_pending(fixture, reader):
    fixture.sql("""INSERT INTO tasks(task_id,title,instruction,assigned_to,task_status,input_json,created_at)
                   VALUES (1,'historical-pending','fixture',1,0,'{}',1)""")
    fixture.sql("INSERT INTO task_runs(task_id,execution_id,outcome) VALUES (1,99,1)")
    result = get_evidence(fixture, reader, 1, evidence(None, "no_evidence"))
    assert result["status"] == "PENDING" and fixture.calls("historical-pending") == [], result
    print("PASS a pending row with no execution generation reports no evidence even with an old persisted receipt", flush=True)


def check_v1_rerun(executable, fixture, reader, verifier):
    title = "receipt-vone-rerun"
    fail = fixture.control / f"{title}.fail"
    with fixture.running(executable):
        task_id = fixture.post(title, bound=False)
        execution_id = wait_for_start(fixture, task_id, title)
        plan = make_plan(fixture, task_id, execution_id, title)
        fail.touch()
        fixture.release(title)
        wait_for(lambda: fixture.get(task_id)["status"] == "FAILED", "V2 adapter failure settlement")
        failed = get_evidence(fixture, reader, task_id, evidence(execution_id, "settled", "failed"))
        verify(verifier, fixture, plan, failed, 2, "not_verified")

    fixture.sql("INSERT INTO task_runs(task_id,execution_id,outcome) VALUES (?,?,1)", (task_id, execution_id))
    fail.unlink()
    (fixture.control / f"{title}.release").unlink()
    (fixture.control / "abort").unlink()
    for previous_call in fixture.calls(title):
        previous_call.unlink()

    command = [executable, fixture.database, str(task_id)]
    with subprocess.Popen(command, env=fixture.env, cwd=fixture.workdir, stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as process:
        try:
            wait_for(lambda: fixture.calls(title), "V1 CLI to rerun the prior V2 task")
            assert fixture.task(task_id)[:2] == (RUNNING, None), fixture.task(task_id)
            fixture.release(title)
            stdout, stderr = process.communicate(timeout=10)
            assert process.returncode == 0, (process.returncode, stdout, stderr)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait(timeout=5)
    assert fixture.task(task_id)[:2] == (FINISHED, None), fixture.task(task_id)
    assert fixture.runs(task_id) == [(execution_id, 1)] and len(fixture.calls(title)) == 1

    with fixture.running(executable):
        result = get_evidence(fixture, reader, task_id, evidence(None, "no_evidence"))
        assert result["status"] == "FINISHED", result
        verify(verifier, fixture, plan, result, 2, "not_verified")
    print("PASS V1 clears the previous V2 execution ID before launch; its FINISHED row cannot reuse old evidence", flush=True)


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
    client = tests.parent / "tools/hub/hub.py"
    verifier = tests.parent / "tools/hub/verify_artifact.py"
    schema = (tests.parent / "database/schema.sql").read_text(encoding="utf-8-sig")

    with tempfile.TemporaryDirectory(dir=args.scratch_root, prefix="execution-receipt-") as temporary:
        directory = Path(temporary).resolve()
        stub = directory / "qoderclicn.exe"
        env = {**os.environ, "TMP": str(directory), "TEMP": str(directory)}
        subprocess.run([compiler, "-std=c++17", "-static", tests / "qoder_http_stub.cpp", "-o", stub],
                       check=True, cwd=directory, env=env, timeout=60)

        def make_fixture(name):
            fixture = Fixture(directory / name, schema, stub, [compiler.parent])
            _, reader = configure_sqlite_admin(fixture)
            return fixture, reader

        fixture, reader = make_fixture("artifacts")
        enable_submission(fixture)
        with fixture.running(executable):
            check_artifacts(fixture, reader, client, verifier)
        for scenario in (check_unsettled, check_unknown):
            fixture, reader = make_fixture(scenario.__name__)
            with fixture.running(executable):
                scenario(fixture, reader, verifier)
        fixture, reader = make_fixture("pending")
        with fixture.running(executable):
            check_pending(fixture, reader)
        fixture, reader = make_fixture("vone-rerun")
        check_v1_rerun(executable, fixture, reader, verifier)


if __name__ == "__main__":
    main()
