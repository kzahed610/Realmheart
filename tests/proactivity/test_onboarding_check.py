"""Onboarding launcher tests (owner direction 2026-12-31).

Deterministic temp roots + fake companion socket (never the live
widget): 5-minute idle trigger, first send, 30-minute nudge,
session-change resume, completion silence, pause silence.
"""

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
SCRIPT = REPO / "assets/proactivity/scripts/gate/onboarding_check.py"
spec = importlib.util.spec_from_file_location("onboarding_check", SCRIPT)
oc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(oc)

NOW = 1_700_000_000


class OnboardingCheckTests(unittest.TestCase):
    def _setup(self, root: Path, state_home: Path, stamp_ts: int,
               session_id: str = "sess-home-1") -> None:
        (root / "state").mkdir(parents=True, exist_ok=True)
        (root / "state" / "activity-stamp.json").write_text(
            json.dumps({"ts": stamp_ts}), encoding="utf-8")
        comp = state_home / "realmheart" / "companion"
        comp.mkdir(parents=True, exist_ok=True)
        (comp / "voice.json").write_text(
            json.dumps({"live": {"mode": "standard"}}), encoding="utf-8")
        (comp / "session-pin.json").write_text(json.dumps({
            "session_id": "stored-1", "live_session_id": session_id,
            "title": "HOME", "counter": 0}), encoding="utf-8")

    def _serve_once(self, root: Path, received: list, result: str):
        sock = root / "fake.sock"
        def serve() -> None:
            srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            srv.bind(str(sock)); srv.listen(1); srv.settimeout(5)
            try:
                conn, _ = srv.accept()
            except OSError:
                srv.close()
                return
            data = b""
            while not data.endswith(b"\n"):
                chunk = conn.recv(65536)
                if not chunk:
                    break
                data += chunk
            received.append(json.loads(data.decode()))
            conn.sendall((json.dumps({"result": result}) + "\n").encode())
            conn.close(); srv.close()
        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        return sock, thread

    def _with_sock(self, sock: Path, fn):
        old = os.environ.get("REALMHEART_COMPANION_SOCK")
        os.environ["REALMHEART_COMPANION_SOCK"] = str(sock)
        try:
            return fn()
        finally:
            if old is None:
                os.environ.pop("REALMHEART_COMPANION_SOCK", None)
            else:
                os.environ["REALMHEART_COMPANION_SOCK"] = old

    def test_not_idle_enough_silent(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root, home = Path(temp) / "root", Path(temp) / "state-home"
            self._setup(root, home, NOW)
            r = oc.run_check(root, now=lambda: NOW + 299, state_home=home)
            self.assertEqual((r["action"], r["reason"]), ("silent", "not_idle_enough"))

    def test_first_send_after_five_idle_minutes(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root, home = Path(temp) / "root", Path(temp) / "state-home"
            self._setup(root, home, NOW)
            received: list = []
            sock, thread = self._serve_once(root, received, "delivered:home")
            r = self._with_sock(sock, lambda: oc.run_check(
                root, now=lambda: NOW + 300, state_home=home))
            thread.join(timeout=5)
            self.assertEqual(r["action"], "sent")
            self.assertEqual(r["reason"], "first_send")
            self.assertEqual(len(received), 1)
            self.assertEqual(received[0]["tool"], "onboarding")
            self.assertIn("Denylist", received[0]["wizard"])
            self.assertFalse(received[0]["resume"])
            launch = json.loads((root / "state" / "onboarding-launch.json").read_text())
            self.assertEqual(launch["last_session_id"], "sess-home-1")
            self.assertEqual(launch["last_target"], "home")

    def test_nudge_after_thirty_minutes_resumes(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root, home = Path(temp) / "root", Path(temp) / "state-home"
            self._setup(root, home, NOW)
            (root / "state" / "onboarding-state.json").write_text(json.dumps({
                "status": "in_progress", "step": "denylist"}), encoding="utf-8")
            (root / "state" / "onboarding-launch.json").write_text(json.dumps({
                "last_sent_ts": NOW - 3600, "last_session_id": "sess-home-1",
                "last_target": "home"}), encoding="utf-8")
            received: list = []
            sock, thread = self._serve_once(root, received, "delivered:home")
            r = self._with_sock(sock, lambda: oc.run_check(
                root, now=lambda: NOW + 300, state_home=home))
            thread.join(timeout=5)
            self.assertEqual(r["action"], "sent")
            self.assertEqual(r["reason"], "nudge_30m")
            self.assertTrue(received[0]["resume"])

    def test_session_change_resumes_immediately(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root, home = Path(temp) / "root", Path(temp) / "state-home"
            self._setup(root, home, NOW, session_id="sess-home-2")
            (root / "state" / "onboarding-launch.json").write_text(json.dumps({
                "last_sent_ts": NOW + 290, "last_session_id": "sess-home-1",
                "last_target": "home"}), encoding="utf-8")
            received: list = []
            sock, thread = self._serve_once(root, received, "delivered:home")
            r = self._with_sock(sock, lambda: oc.run_check(
                root, now=lambda: NOW + 300, state_home=home))
            thread.join(timeout=5)
            self.assertEqual(r["action"], "sent")
            self.assertEqual(r["reason"], "session_changed")
            self.assertTrue(received[0]["resume"])

    def test_complete_and_paused_silent(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root, home = Path(temp) / "root", Path(temp) / "state-home"
            self._setup(root, home, NOW)
            (root / "state" / "onboarding-state.json").write_text(
                json.dumps({"status": "complete"}), encoding="utf-8")
            r = oc.run_check(root, now=lambda: NOW + 9999, state_home=home)
            self.assertEqual((r["action"], r["reason"]), ("silent", "complete"))
            (root / "pause").touch()
            r = oc.run_check(root, now=lambda: NOW + 9999, state_home=home)
            self.assertEqual((r["action"], r["reason"]), ("silent", "paused"))

    def test_simulate_writes_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root, home = Path(temp) / "root", Path(temp) / "state-home"
            self._setup(root, home, NOW)
            r = oc.run_check(root, simulate=True, now=lambda: NOW + 300,
                             state_home=home)
            self.assertEqual(r["action"], "would_send")
            self.assertFalse((root / "state" / "onboarding-launch.json").exists())


if __name__ == "__main__":
    unittest.main()
