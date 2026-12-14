"""Offline Quickstart acceptance. Run: python -B tests/hub_init_test.py -v"""

from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch


HUB = Path(__file__).resolve().parents[1] / "tools" / "hub"
sys.path.insert(0, str(HUB))
import init_db


class HubInitTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.state = self.root / "private state"
        self.config = self.root / "agents.json"
        self.example = HUB / "agents.example.json"

    def command(self, *args, config=None, success=True):
        result = subprocess.run(
            [sys.executable, "-B", HUB / "init_db.py", "--agents", config or self.example,
             "--output-dir", self.state, *args],
            cwd=self.root, capture_output=True, timeout=15,
        )
        self.assertEqual(result.returncode == 0, success)
        return result.stdout + result.stderr

    def test_example_and_separate_credentials(self):
        log = self.command("--enable-dag")
        self.assertEqual({p.name for p in self.state.iterdir()}, {"agent_hub.sqlite3", "admin.token", "task-reader.token"})
        with closing(sqlite3.connect(self.state / "agent_hub.sqlite3")) as db:
            self.assertEqual(db.execute("PRAGMA integrity_check").fetchone(), ("ok",))
            self.assertEqual(db.execute("PRAGMA foreign_key_check").fetchall(), [])
            self.assertEqual(db.execute("SELECT submit_enabled FROM hub_dag_settings").fetchall(), [(1,)])
            self.assertEqual(db.execute("SELECT agent_id,platform,invoke_type,endpoint,enabled FROM agents").fetchall(),
                             [(1, "qoder", "cli", "", 1)])
            records = db.execute(
                "SELECT role, token_sha256, expires_at - created_at FROM auth_principals "
                "JOIN auth_credentials USING (principal_id) ORDER BY principal_id"
            ).fetchall()
        self.assertEqual([r[0] for r in records], ["admin", "task_reader"])
        self.assertNotEqual(records[0][1], records[1][1])
        if os.name != "nt":
            self.assertEqual(self.state.stat().st_mode & 0o077, 0)
        for (_, digest, duration), name in zip(records, ("admin.token", "task-reader.token")):
            path = self.state / name
            token = path.read_bytes()
            self.assertTrue(len(token) >= 32 and token not in log)
            self.assertTrue(hashlib.sha256(token).digest() == digest)
            self.assertEqual(duration, 30 * 86400)
            if os.name != "nt":
                self.assertEqual(path.stat().st_mode & 0o077, 0)

    def test_explicit_agents_dag_off_and_no_platform_registry(self):
        data = [
            dict(agent_id=3, name="Alpha's", platform="custom", invoke_type="future"),
            dict(agent_id=7, name="Beta", platform="codex", invoke_type="cli", enabled=False, endpoint="test"),
        ]
        self.config.write_text(json.dumps(data), encoding="utf-8-sig")
        self.command(config=self.config)
        with closing(sqlite3.connect(self.state / "agent_hub.sqlite3")) as db:
            self.assertEqual(db.execute("SELECT submit_enabled FROM hub_dag_settings").fetchone(), (0,))
            self.assertEqual(db.execute("SELECT agent_id,name,endpoint,enabled FROM agents ORDER BY agent_id").fetchall(),
                             [(3, "Alpha's", "", 1), (7, "Beta", "test", 0)])

    def test_reject_invalid_config_before_output(self):
        item = json.loads(self.example.read_text(encoding="utf-8"))[0]
        bad = [[], {}, [item, item], [None], [dict(item, enabled=False)]]
        for key, value in (("agent_id", True), ("agent_id", 0), ("agent_id", 2147483648),
                           ("enabled", 1), ("name", " "), ("platform", ""), ("invoke_type", None), ("endpoint", [])):
            bad.append([{**item, key: value}])
        for text in [json.dumps(value) for value in bad] + ['[{"agent_id":1,"agent_id":2}]', '[']:
            self.config.write_text(text, encoding="utf-8")
            with self.assertRaises(ValueError):
                init_db.load_agents(self.config)
        self.config.write_text(json.dumps([dict(item, token="synthetic-only")]), encoding="utf-8")
        self.assertTrue(b"synthetic-only" not in self.command(config=self.config, success=False))
        self.assertFalse(self.state.exists())

    def test_existing_empty_directory_and_existing_database_untouched(self):
        self.state.mkdir()
        identity = self.state.stat()
        self.command(success=False)
        self.assertTrue(os.path.samestat(identity, self.state.stat()))
        self.assertEqual(list(self.state.iterdir()), [])
        old = self.state / "agent_hub.sqlite3"
        old.write_bytes(b"existing database")
        self.command("--enable-dag", success=False)
        self.assertEqual(list(self.state.iterdir()), [old])
        self.assertEqual(old.read_bytes(), b"existing database")

    def test_credential_failure_rolls_back_seed_and_cleans_new_directory(self):
        agents = init_db.load_agents(self.example)
        with patch.object(init_db.secrets, "token_urlsafe", return_value="synthetic-duplicate"):
            with self.assertRaises(sqlite3.IntegrityError):
                init_db.initialize(self.state, agents, True)
            self.assertFalse(self.state.exists())
            with self.assertRaises(sqlite3.IntegrityError):
                init_db.seed(self.root, agents, True)
        with closing(sqlite3.connect(self.root / "agent_hub.sqlite3")) as db:
            for table in ("agents", "auth_principals", "auth_credentials"):
                self.assertEqual(db.execute(f"SELECT count(*) FROM {table}").fetchone(), (0,))
            self.assertEqual(db.execute("SELECT submit_enabled FROM hub_dag_settings").fetchone(), (0,))

    def test_publication_failure_removes_only_own_output(self):
        operation = "rename" if os.name == "nt" else "link"
        publish = getattr(os, operation)

        def stop_before_database(source, target):
            if Path(target).name == "agent_hub.sqlite3":
                raise OSError("synthetic publication failure")
            return publish(source, target)

        with patch.object(os, operation, stop_before_database), self.assertRaisesRegex(OSError, "synthetic"):
            init_db.initialize(self.state, init_db.load_agents(self.example), True)
        self.assertFalse(self.state.exists())


if __name__ == "__main__":
    unittest.main()
