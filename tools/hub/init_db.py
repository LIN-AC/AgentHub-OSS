"""Bootstrap a new, private Agent Hub directory offline. Never open an existing DB."""

import argparse
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import secrets
import sqlite3
import tempfile
import time


SCHEMA = Path(__file__).resolve().parents[2] / "database" / "schema.sql"
DATABASE = "agent_hub.sqlite3"
ROLES = ((1, "admin", "admin.token"), (2, "task_reader", "task-reader.token"))


def unique_fields(pairs):
    fields = dict(pairs)
    if len(fields) != len(pairs):
        raise ValueError("duplicate field in agent config")
    return fields


def load_agents(path):
    agents = json.loads(path.read_text(encoding="utf-8-sig"), object_pairs_hook=unique_fields)
    if not isinstance(agents, list) or not agents:
        raise ValueError("expected a non-empty JSON array of agents")

    rows = []
    seen = set()
    for index, agent in enumerate(agents, 1):
        label = f"agent #{index}"
        if not isinstance(agent, dict) or agent.keys() - {
            "agent_id", "name", "platform", "invoke_type", "endpoint", "enabled"
        }:
            raise ValueError(f"{label}: expected an agent object with known fields only")
        agent_id = agent.get("agent_id")
        if type(agent_id) is not int or not 1 <= agent_id <= 2147483647 or agent_id in seen:
            raise ValueError(f"{label}: expected a unique positive 32-bit agent_id")
        seen.add(agent_id)
        name = agent.get("name")
        platform = agent.get("platform")
        invoke_type = agent.get("invoke_type")
        endpoint = agent.get("endpoint", "")
        enabled = agent.get("enabled", True)
        if not all(isinstance(s, str) and "\0" not in s for s in (name, platform, invoke_type, endpoint)):
            raise ValueError(f"{label}: expected text name, platform, invoke_type and optional endpoint")
        if not all(s.strip() for s in (name, platform, invoke_type)) or (endpoint and not endpoint.strip()):
            raise ValueError(f"{label}: missing name, platform, invoke_type or blank model")
        if type(enabled) is not bool:
            raise ValueError(f"{label}: enabled must be a boolean")
        rows.append((agent_id, name, platform, invoke_type, endpoint, enabled))
    if not any(row[-1] for row in rows):
        raise ValueError("enable at least one agent")
    return rows


def seed(directory, agents, enable_dag):
    with closing(sqlite3.connect(directory / DATABASE)) as db, db:
        db.executescript(SCHEMA.read_text(encoding="utf-8"))
        db.execute("BEGIN")
        db.executemany(
            "INSERT INTO agents (agent_id, name, platform, invoke_type, endpoint, enabled, capabilities) "
            "VALUES (?, ?, ?, ?, ?, ?, '{}')", agents
        )
        if enable_dag:
            db.execute("UPDATE hub_dag_settings SET submit_enabled = 1 WHERE id = 1")

        now = int(time.time())
        for principal_id, role, filename in ROLES:
            token = secrets.token_urlsafe(32).encode("ascii")
            with open(directory / filename, "xb", opener=lambda p, f: os.open(p, f, 0o600)) as output:
                output.write(token)
            db.execute("INSERT INTO auth_principals (principal_id, role) VALUES (?, ?)", (principal_id, role))
            db.execute(
                "INSERT INTO auth_credentials (principal_id, token_sha256, created_at, expires_at) "
                "VALUES (?, ?, ?, ?)",
                (principal_id, hashlib.sha256(token).digest(), now, now + 30 * 86400),
            )


def initialize(directory, agents, enable_dag):
    # Reserve a new directory exclusively; never replace an existing directory, even an empty one.
    directory.mkdir(mode=0o700)
    published = []
    try:
        with tempfile.TemporaryDirectory(dir=directory) as staging:
            stage = Path(staging)
            seed(stage, agents, enable_dag)
            # Publish the closed database last. Windows rename and POSIX link both refuse clobbering.
            for name in [role[2] for role in ROLES] + [DATABASE]:
                target = directory / name
                if os.name == "nt":
                    (stage / name).rename(target)
                else:
                    os.link(stage / name, target)
                published.append(target)
    except BaseException:
        for target in reversed(published):
            target.unlink()
        directory.rmdir()
        raise


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--agents", required=True, type=Path, help="explicit JSON file, no secrets")
    parser.add_argument("--output-dir", required=True, type=Path, help="new directory under a private parent")
    parser.add_argument("--enable-dag", action="store_true", help="enable task.submitDag in this new DB")
    args = parser.parse_args()
    try:
        agents = load_agents(args.agents)
        initialize(args.output_dir, agents, args.enable_dag)
    except (OSError, ValueError, sqlite3.Error) as exc:
        parser.error(str(exc))
    print(f"Initialized {len(agents)} agent(s); DAG {'enabled' if args.enable_dag else 'disabled'}.")
    print(f"Created {DATABASE}, admin.token and task-reader.token. Keep the directory private.")


if __name__ == "__main__":
    main()
