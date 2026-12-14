"""Verify one local artifact against a caller-owned plan and a Hub receipt."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import sys

from hub import unique_object, valid_execution_id, valid_task_id


EXIT_CODES = {"passed": 0, "failed": 1, "not_verified": 2}


def load_json(path):
    with path.open(encoding="utf-8-sig") as stream:
        return json.load(stream, object_pairs_hook=unique_object)


def read_plan(path):
    plan = load_json(path)
    if (not isinstance(plan, dict) or set(plan) != {"task_id", "execution_id", "path", "sha256"}
            or not valid_task_id(plan["task_id"]) or not valid_execution_id(plan["execution_id"])
            or not isinstance(plan["path"], str) or not plan["path"] or "\0" in plan["path"]
            or not isinstance(plan["sha256"], str) or re.fullmatch(r"[0-9a-fA-F]{64}", plan["sha256"]) is None):
        raise ValueError("invalid artifact plan")
    return plan


def receipt_task(receipt, task_id):
    if not isinstance(receipt, dict):
        return None
    if "tasks" in receipt:
        tasks = receipt["tasks"]
        if not isinstance(tasks, list):
            return None
        matches = [task for task in tasks if isinstance(task, dict) and valid_task_id(task.get("task_id"))
                   and task["task_id"] == task_id]
        return matches[0] if len(matches) == 1 and matches[0].get("current") is True else None
    if "jsonrpc" in receipt:
        if receipt["jsonrpc"] != "2.0" or "error" in receipt:
            return None
        receipt = receipt.get("result")
    if (isinstance(receipt, dict) and receipt.get("current", True) is True
            and valid_task_id(receipt.get("task_id")) and receipt["task_id"] == task_id):
        return receipt
    return None


def hash_artifact(path):
    if not stat.S_ISREG(path.lstat().st_mode):
        raise OSError("artifact must be a regular file")
    flags = (os.O_RDONLY | getattr(os, "O_BINARY", 0) | getattr(os, "O_NOFOLLOW", 0)
             | getattr(os, "O_NONBLOCK", 0))
    digest = hashlib.sha256()
    with os.fdopen(os.open(path, flags), "rb") as stream:
        if not stat.S_ISREG(os.fstat(stream.fileno()).st_mode):
            raise OSError("artifact must be a regular file")
        for chunk in iter(lambda: stream.read(65536), b""):
            digest.update(chunk)
    return digest.hexdigest()


def verify(plan_path, receipt_path):
    try:
        plan = read_plan(plan_path)
    except (OSError, ValueError, RecursionError):
        return {"outcome": "not_verified", "reason": "invalid_plan"}

    result = {"task_id": plan["task_id"], "execution_id": plan["execution_id"]}
    try:
        task = receipt_task(load_json(receipt_path), plan["task_id"])
    except (OSError, ValueError, RecursionError):
        return {**result, "outcome": "not_verified", "reason": "invalid_receipt"}
    execution = task.get("execution") if task is not None else None
    if not isinstance(execution, dict) or not valid_execution_id(execution.get("execution_id")):
        return {**result, "outcome": "not_verified", "reason": "no_execution_evidence"}
    if execution["execution_id"] != plan["execution_id"]:
        return {**result, "outcome": "not_verified", "reason": "execution_mismatch"}
    if execution.get("settlement") != "settled" or task.get("status") != "FINISHED":
        return {**result, "outcome": "not_verified", "reason": "execution_not_finished_and_settled"}

    if execution.get("adapter_outcome") != "succeeded":
        return {**result, "outcome": "not_verified", "reason": "adapter_not_succeeded"}

    try:
        actual = hash_artifact(plan_path.parent / plan["path"])
    except FileNotFoundError:
        return {**result, "outcome": "failed", "reason": "artifact_missing"}
    except (OSError, ValueError):
        return {**result, "outcome": "failed", "reason": "artifact_unreadable"}
    if actual != plan["sha256"].lower():
        return {**result, "outcome": "failed", "reason": "sha256_mismatch", "actual_sha256": actual}
    return {**result, "outcome": "passed", "reason": None, "actual_sha256": actual}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("plan", type=Path)
    parser.add_argument("receipt", type=Path)
    args = parser.parse_args(argv)
    result = verify(args.plan, args.receipt)
    print(json.dumps(result, ensure_ascii=True))
    return EXIT_CODES[result["outcome"]]


if __name__ == "__main__":
    sys.exit(main())
