"""Slice 6: boot briefing tests (deterministic, temp roots)."""

from __future__ import annotations

import importlib.util
import json
import os
import socket
import tempfile
import threading
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "assets" / "proactivity" / "scripts" / "gate" / "boot_briefing.py"
spec = importlib.util.spec_from_file_location("boot_briefing", SCRIPT)
bb = importlib.util.module_from_spec(spec)
spec.loader.exec_module(bb)

NOW = 1_700_000_000  # 2023-11-14T22:13:20Z


def seed_state(root: Path) -> None:
    (root / "state").mkdir(parents=True, exist_ok=True)
    (root / "state" / "pending-approvals.json").write_text(json.dumps([
        {"id": "a1", "title": "Backup FAILED", "verdict": "PASS"},
        {"id": "b2", "title": "Disk at 97%", "verdict": "APPROVAL"},
    ]), encoding="utf-8")
    (root / "state" / "rate-limit-notes.jsonl").write_text(
        '{"ts": 1, "route": "manual-test", "status": 429}\n', encoding="utf-8")
    (root / "logs").mkdir(parents=True, exist_ok=True)
    (root / "logs" / "audit.jsonl").write_text(
        '{"ts": 1, "verdict": "PASS"}\n{"ts": 2, "verdict": "SILENT"}\n', encoding="utf-8")


class FakeResponse:
    status = 202
    def __enter__(self):
        return self
    def __exit__(self, *a):
        return False


class BriefingTests(unittest.TestCase):
    def test_assemble_and_fire_both_halves(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            env = root / "companion.env"
            env.write_text("PROACTIVITY_WEBHOOK_SECRET=sekret\n", encoding="utf-8")
            posts: list = []
            def opener(req, timeout=None):
                posts.append(req)
                return FakeResponse()
            r = bb.run_briefing(root, now=lambda: NOW, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            self.assertEqual(r["envelope"]["pending_count"], 2)
            self.assertEqual(r["envelope"]["rate_limit_notes"], 1)
            self.assertEqual(r["wake"], "wake_posted")
            self.assertEqual(len(posts), 1)
            # second run same day: wake half done (not re-posted);
            # card half retries (no widget socket in this test)
            r2 = bb.run_briefing(root, now=lambda: NOW + 60, env_file=env, opener=opener)
            self.assertNotIn("wake", r2)
            self.assertEqual(len(posts), 1)

    def test_quiet_skips_briefing_without_marker_h01(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            (root / "state" / "context.json").write_text(
                json.dumps({"quiet": {"active": True, "reason": "fullscreen"}}),
                encoding="utf-8")
            env = root / "companion.env"
            env.write_text("PROACTIVITY_WEBHOOK_SECRET=sekret\n", encoding="utf-8")
            posts: list = []

            def opener(req, timeout=None):
                posts.append(req)
                return FakeResponse()

            r = bb.run_briefing(root, now=lambda: NOW, env_file=env, opener=opener)
            self.assertEqual(r["action"], "skipped")
            self.assertEqual(r["reason"], "quiet")
            self.assertEqual(posts, [])
            import datetime as _dt
            today = _dt.datetime.utcfromtimestamp(NOW).strftime("%Y-%m-%d")
            self.assertFalse((root / "state" / f"briefing-{today}.json").exists())

    def test_wake_failure_retries_wake_only(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            env = root / "companion.env"
            env.write_text("PROACTIVITY_WEBHOOK_SECRET=sekret\n", encoding="utf-8")
            sock = root / "fake.sock"
            received: list[dict] = []

            def serve() -> None:
                srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                srv.bind(str(sock)); srv.listen(1); srv.settimeout(5)
                conn, _ = srv.accept()
                data = b""
                while not data.endswith(b"\n"):
                    chunk = conn.recv(65536)
                    if not chunk:
                        break
                    data += chunk
                received.append(json.loads(data.decode()))
                conn.sendall(b'{"result": "card presented"}\n')
                conn.close(); srv.close()

            thread = threading.Thread(target=serve, daemon=True)
            thread.start()
            old = os.environ.get("REALMHEART_COMPANION_SOCK")
            os.environ["REALMHEART_COMPANION_SOCK"] = str(sock)
            def failing_opener(req, timeout=None):
                raise ConnectionError("gateway down")
            try:
                r = bb.run_briefing(root, now=lambda: NOW, env_file=env, opener=failing_opener)
            finally:
                if old is None:
                    os.environ.pop("REALMHEART_COMPANION_SOCK", None)
                else:
                    os.environ["REALMHEART_COMPANION_SOCK"] = old
            thread.join(timeout=5)
            self.assertEqual(r["card"], "delivered")
            self.assertTrue(r["wake"].startswith("wake_error:"))
            # retry: wake succeeds now, card NOT re-sent (marker halves)
            posts: list = []
            def ok_opener(req, timeout=None):
                posts.append(req)
                return FakeResponse()
            today = bb.time.strftime("%Y-%m-%d", bb.time.localtime(NOW))
            marker = json.loads((root / "state" / f"briefing-{today}.json").read_text())
            self.assertTrue(marker["card"])
            self.assertNotIn("wake", marker)
            r2 = bb.run_briefing(root, now=lambda: NOW + 120, env_file=env, opener=ok_opener)
            self.assertEqual(r2["wake"], "wake_posted")
            self.assertNotIn("card", r2)  # card half not repeated
            self.assertEqual(len(posts), 1)

    def test_corrupt_context_shapes_never_crash(self) -> None:
        # Round-40 MAJOR regression: non-dict context.json shapes
        # must degrade to empty context, never crash the briefing.
        for blob in ("null", "[]", '"text"', "42", '{"focused": "str"}',
                     '{"focused": [1,2]}', '{"workspace": {"x": 1}}'):
            with tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                seed_state(root)
                (root / "state" / "context.json").write_text(blob, encoding="utf-8")
                env = root / "companion.env"
                env.write_text("PROACTIVITY_WEBHOOK_SECRET=sekret\n", encoding="utf-8")
                def opener(req, timeout=None):
                    return FakeResponse()
                r = bb.run_briefing(root, now=lambda: NOW, env_file=env, opener=opener)
                self.assertEqual(r["wake"], "wake_posted", blob)

    def test_marker_write_failure_surfaced(self) -> None:
        # Round-40 MINOR fold-in: marker write failure must be
        # visible in the result, not silently swallowed.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            env = root / "companion.env"
            env.write_text("PROACTIVITY_WEBHOOK_SECRET=sekret\n", encoding="utf-8")
            today = bb.time.strftime("%Y-%m-%d", bb.time.localtime(NOW))
            marker_dir = root / "state" / f"briefing-{today}.json"
            marker_dir.mkdir(parents=True)  # a directory where the file goes
            def opener(req, timeout=None):
                return FakeResponse()
            r = bb.run_briefing(root, now=lambda: NOW, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            self.assertIn("marker_error", r)

    def test_pause_skips_everything(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            (root / "pause").touch()
            r = bb.run_briefing(root, now=lambda: NOW)
            self.assertEqual((r["action"], r["reason"]), ("skipped", "paused"))

    def test_simulate_writes_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            r = bb.run_briefing(root, simulate=True, now=lambda: NOW)
            self.assertEqual(r["action"], "would_fire")
            self.assertIn("Boot briefing", r["card_text"])
            self.assertFalse(list((root / "state").glob("briefing-*.json")))


if __name__ == "__main__":
    unittest.main()
