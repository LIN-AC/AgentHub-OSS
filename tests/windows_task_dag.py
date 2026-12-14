"""Run DAG acceptance with the real TaskCoordinator and a gated Qoder stand-in."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


PHASE_TWO = ("admission-blocked", "admission-rollback")
PHASE_THREE = (
    "parallel-success", "parallel-failed", "permanent-claim-failure",
    "settlement-write-lock", "settlement-delete-rollback", "stale-execution-and-receipt",
)
UNITS = (
    "task_coordinator", "task_scheduler", "task_database", "task_database_executor",
    "task_repository", "task_batch", "task", "agent", "agent_repository", "agent_session",
    "agent_session_repository", "sqlite", "agent_hub_error", "cli_worker_pool",
    "task_execution", "cli_adapter", "codex_cli", "qoder_cli", "workbuddy_cli",
    "find_execute", "cli_process_windows",
    "cli_runtime_process_windows", "cli_runtime_jsonrpc", "cli_runtime_http_client_windows",
    "codex_app_server_runtime", "opencode_session_runtime", "task_cli_runtime_windows",
)
ENQUEUE_SYMBOL = "_ZN13TaskScheduler7enqueueE13ScheduledTask"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--phase", choices=("2", "3", "all"), default="all")
    parser.add_argument("--scratch-root", type=Path, help="existing directory for temporary fixtures")
    args = parser.parse_args()
    compiler_name = shutil.which(args.compiler)
    if os.name != "nt" or not compiler_name:
        parser.error("Run on Windows with MinGW available")
    compiler = Path(compiler_name).resolve(strict=True)
    if (compiler.parent / "qoderclicn.exe").exists():
        parser.error("Compiler runtime directory contains a real Qoder executable")
    tests = Path(__file__).resolve().parent
    worktree = args.repo.resolve(strict=True)
    schema = worktree / "database/schema.sql"
    scenarios = {"2": PHASE_TWO, "3": PHASE_THREE, "all": PHASE_TWO + PHASE_THREE}[args.phase]

    with tempfile.TemporaryDirectory(dir=args.scratch_root, prefix="task-dag-") as directory:
        stage = Path(directory).resolve()
        stub = stage / "qoderclicn.exe"
        harness = stage / "task_dag_test.exe"
        build_env = {**os.environ, "TMP": str(stage), "TEMP": str(stage)}
        subprocess.run([compiler, "-std=c++17", "-static", tests / "qoder_http_stub.cpp", "-o", stub],
                       check=True, cwd=worktree, env=build_env, timeout=60)
        subprocess.run([compiler, "-std=c++17", "-pthread", "-Iinclude", "-Ithird_party/nlohmann_json/include",
                        tests / "task_dag_test.cpp",
                        *(f"src/{unit}.cpp" for unit in UNITS), f"-Wl,--wrap={ENQUEUE_SYMBOL}",
                        "-lsqlite3", "-lws2_32", "-liphlpapi", "-o", harness],
                       check=True, cwd=worktree, env=build_env, timeout=150)

        environment = {
            name: os.environ[name]
            for name in ("SystemRoot", "WINDIR", "SystemDrive", "ComSpec")
            if name in os.environ
        }
        environment["PATH"] = os.pathsep.join((str(stage), str(compiler.parent)))
        for scenario in scenarios:
            fixture = stage / scenario
            fixture.mkdir()
            environment.update(AGENT_HUB_HTTP_TEST_CONTROL=str(fixture), TMP=str(fixture), TEMP=str(fixture))
            log_path = fixture / "harness.log"
            try:
                with log_path.open("wb") as log:
                    subprocess.run([harness, scenario, fixture / "fixture.sqlite3", schema, fixture],
                                   check=True, cwd=fixture, env=environment, stdout=log, stderr=subprocess.STDOUT,
                                   timeout=30)
            finally:
                (fixture / "abort").touch()
                print(log_path.read_text(encoding="utf-8", errors="replace"), end="", flush=True)


if __name__ == "__main__":
    main()
