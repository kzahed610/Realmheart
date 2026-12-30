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

    def test_assemble_and_fire_packet(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            received: list = []
            sock, thread = self._serve_once(root, received, "delivered:home")
            r = self._with_sock(sock, lambda: bb.run_briefing(root, now=lambda: NOW))
            thread.join(timeout=5)
            self.assertEqual(r["action"], "fired")
            self.assertEqual(r["envelope"]["pending_count"], 2)
            self.assertEqual(r["envelope"]["rate_limit_notes"], 1)
            self.assertEqual(r["delivery"], "delivered")
            self.assertEqual(r["target"], "home")
            self.assertEqual(len(received), 1)
            self.assertEqual(received[0]["tool"], "boot_briefing")
            self.assertIn("Boot briefing", received[0]["brief"])
            self.assertIn("pending_count", received[0]["ledger"])
            # second run same day: already delivered, no re-send
            r2 = bb.run_briefing(root, now=lambda: NOW + 60)
            self.assertEqual(r2["action"], "already_done")
            self.assertEqual(len(received), 1)

    def test_quiet_skips_briefing_without_marker_h01(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            (root / "state" / "context.json").write_text(
                json.dumps({"quiet": {"active": True, "reason": "fullscreen"}}),
                encoding="utf-8")
            r = bb.run_briefing(root, now=lambda: NOW, env_file=root / "missing.sock")
            self.assertEqual(r["action"], "skipped")
            self.assertEqual(r["reason"], "quiet")
            import datetime as _dt
            today = _dt.datetime.utcfromtimestamp(NOW).strftime("%Y-%m-%d")
            self.assertFalse((root / "state" / f"briefing-{today}.json").exists())

    def test_delivery_failure_retries_next_run(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            # socket down at boot: delivery unreachable, marker lacks
            # `delivered` so the next run retries the same day.
            missing = root / "nope.sock"
            r = self._with_sock(missing, lambda: bb.run_briefing(root, now=lambda: NOW))
            self.assertEqual(r["action"], "fired")
            self.assertTrue(r["delivery"].startswith("unreachable:"))
            today = bb.time.strftime("%Y-%m-%d", bb.time.localtime(NOW))
            marker = json.loads((root / "state" / f"briefing-{today}.json").read_text())
            self.assertNotIn("delivered", marker)
            received: list = []
            sock, thread = self._serve_once(root, received, "delivered:live")
            r2 = self._with_sock(sock, lambda: bb.run_briefing(root, now=lambda: NOW + 120))
            thread.join(timeout=5)
            self.assertEqual(r2["delivery"], "delivered")
            self.assertEqual(r2["target"], "live")
            marker = json.loads((root / "state" / f"briefing-{today}.json").read_text())
            self.assertTrue(marker["delivered"])
            self.assertEqual(marker["target"], "live")
            self.assertEqual(len(received), 1)

    def test_corrupt_context_shapes_never_crash(self) -> None:
        # Round-40 MAJOR regression: non-dict context.json shapes
        # must degrade to empty context, never crash the briefing.
        for blob in ("null", "[]", '"text"', "42", '{"focused": "str"}',
                     '{"focused": [1,2]}', '{"workspace": {"x": 1}}'):
            with tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                seed_state(root)
                (root / "state" / "context.json").write_text(blob, encoding="utf-8")
                # Missing-socket env: delivery is unreachable by design;
                # the point is only that corrupt context never crashes.
                r = self._with_sock(root / "nope.sock",
                                    lambda: bb.run_briefing(root, now=lambda: NOW))
                self.assertEqual(r["action"], "fired", blob)

    def test_marker_write_failure_surfaced(self) -> None:
        # Round-40 MINOR fold-in: marker write failure must be
        # visible in the result, not silently swallowed.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            today = bb.time.strftime("%Y-%m-%d", bb.time.localtime(NOW))
            marker_dir = root / "state" / f"briefing-{today}.json"
            marker_dir.mkdir(parents=True)  # a directory where the file goes
            r = self._with_sock(root / "nope.sock",
                                lambda: bb.run_briefing(root, now=lambda: NOW))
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
            self.assertIn("Boot briefing", r["brief_text"])
            self.assertGreater(r["ledger_len"], 0)
            self.assertFalse(list((root / "state").glob("briefing-*.json")))

    def test_envelope_open_loops_consult_yesterday_provenance_l25(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            (root / "state" / "agenda.json").write_text(json.dumps([
                {"id": "1", "title": "Ask about the trip", "status": "open",
                 "safety": "consult"},
                {"id": "2", "title": "Renew passport soon", "status": "open",
                 "safety": "consult"},
                {"id": "3", "title": "Water the plants", "status": "open",
                 "safety": "auto"},
                {"id": "4", "title": "Old done thing", "status": "done",
                 "safety": "consult"},
            ]), encoding="utf-8")
            # Yesterday noon local + one today + one ancient entry.
            lt = bb.time.localtime(NOW)
            yesterday_noon = int(bb.time.mktime(
                (lt.tm_year, lt.tm_mon, lt.tm_mday, 12, 0, 0, 0, 0, -1))) - 86400
            with (root / "logs" / "audit.jsonl").open("a", encoding="utf-8") as fh:
                fh.write(json.dumps({"ts": yesterday_noon, "verdict": "PASS"}) + "\n")
                fh.write(json.dumps({"ts": yesterday_noon, "verdict": "SILENT"}) + "\n")
                fh.write(json.dumps({"ts": NOW, "verdict": "PASS"}) + "\n")
            (root / "state" / "reminder-outcomes.jsonl").write_text(
                json.dumps({"ts": yesterday_noon, "outcome": "done"}) + "\n"
                + json.dumps({"ts": NOW, "outcome": "absent"}) + "\n",
                encoding="utf-8")
            env = bb.assemble_envelope(root, now=lambda: NOW)
            self.assertEqual(env["consult_count"], 2)
            self.assertEqual(env["open_loop_count"], 3)
            self.assertIn("Ask about the trip", env["consult_titles"])
            self.assertEqual(env["yesterday_gate_verdicts"],
                             {"PASS": 1, "SILENT": 1})
            self.assertEqual(env["yesterday_reminder_outcomes"], {"done": 1})
            self.assertEqual(env["provenance"]["trigger"], "boot-briefing")
            card = bb.envelope_card_text(env)
            self.assertIn("2 consult agenda(s) waiting", card)
            self.assertIn("yesterday: gate PASS×1", card)
            self.assertIn("[trigger: boot-briefing · rule: first-activity-of-day ·", card)

    def test_onboarding_resume_line_in_brief(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            (root / "state" / "onboarding-state.json").write_text(
                json.dumps({"status": "in_progress", "step": "denylist"}),
                encoding="utf-8")
            env = bb.assemble_envelope(root, now=lambda: NOW)
            self.assertEqual(env["onboarding_status"], "in_progress")
            self.assertIn("onboarding in progress (denylist)",
                          bb.brief_text(env))

    def test_invalid_utf8_logs_do_not_crash_l25(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            seed_state(root)
            (root / "state" / "rate-limit-notes.jsonl").write_bytes(
                b"\xff\xfe broken\n{\"ts\": 1}\n")
            with (root / "logs" / "audit.jsonl").open("ab") as fh:
                fh.write(b"\xff\xfe broken\n")
                fh.write(b'{"ts": 1, "verdict": "PASS"}\n')
            env = bb.assemble_envelope(root, now=lambda: NOW)
            self.assertEqual(env["rate_limit_notes"], 2)
            self.assertGreaterEqual(env["audit_verdicts_recent"].get("PASS", 0), 1)


if __name__ == "__main__":
    unittest.main()
