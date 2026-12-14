"""Run the real Coordinator destructor against a disposable database and Qoder stand-in."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


SCENARIOS = ("running-and-pending", "delayed-claim-only", "ready-claim")
UNITS = (
    "task_coordinator", "task_scheduler", "task_database", "task_database_executor",
    "task_repository", "task_batch", "task", "agent", "agent_repository", "agent_session",
    "agent_session_repository", "sqlite", "agent_hub_error", "cli_worker_pool",
    "task_execution", "cli_adapter", "codex_cli", "qoder_cli", "workbuddy_cli",
    "find_execute", "cli_process_windows",
    "cli_runtime_process_windows", "cli_runtime_jsonrpc", "cli_runtime_http_client_windows",
    "codex_app_server_runtime", "opencode_session_runtime", "task_cli_runtime_windows",
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--compiler", default="g++")
    parser.add_argument("--scratch-root", type=Path, help="existing directory for temporary fixtures")
    args = parser.parse_args()

    compiler_path = shutil.which(args.compiler)
    if os.name != "nt" or not compiler_path:
        parser.error("Run on Windows with MinGW available")
    compiler = Path(compiler_path).resolve()
    tests = Path(__file__).resolve().parent
    worktree = tests.parent

    with tempfile.TemporaryDirectory(dir=args.scratch_root, prefix="coordinator-shutdown-") as directory:
        stage = Path(directory).resolve()
        harness = stage / "task_coordinator_shutdown_test.exe"
        stub = stage / "qoderclicn.exe"
        subprocess.run(
            [compiler, "-std=c++17", "-static", tests / "qoder_http_stub.cpp", "-o", stub],
            check=True, cwd=worktree, timeout=60,
        )
        subprocess.run(
            [compiler, "-std=c++17", "-pthread", "-Iinclude", "-Ithird_party/nlohmann_json/include",
             tests / "task_coordinator_shutdown_test.cpp", *(f"src/{unit}.cpp" for unit in UNITS),
             "-lsqlite3", "-lws2_32", "-liphlpapi", "-o", harness],
            check=True, cwd=worktree, timeout=90,
        )

        environment = {
            name: os.environ[name]
            for name in ("SystemRoot", "WINDIR", "SystemDrive", "ComSpec")
            if name in os.environ
        }
        environment["PATH"] = os.pathsep.join((str(stage), str(compiler.parent)))
        for scenario in SCENARIOS:
            fixture = stage / scenario
            fixture.mkdir()
            environment.update(AGENT_HUB_HTTP_TEST_CONTROL=str(fixture),
                               TMP=str(fixture), TEMP=str(fixture))
            try:
                subprocess.run(
                    [harness, scenario, fixture / "fixture.sqlite3",
                     worktree / "database/schema.sql", fixture],
                    check=True, cwd=fixture, env=environment, timeout=12,
                )
            finally:
                (fixture / "abort").touch()


if __name__ == "__main__":
    main()
