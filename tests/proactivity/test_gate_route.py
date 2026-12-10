"""Slice 3: gate route rules-tier tests (deterministic, no model calls).

Exit contract (ARCHITECTURE ss16 step 3): dropped payloads create
ZERO pending records/cards; passed payloads land in
pending-approvals + audit + a card delivery attempt.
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
SCRIPT = REPO / "assets" / "proactivity" / "scripts" / "gate" / "gate_route.py"

spec = importlib.util.spec_from_file_location("gate_route", SCRIPT)
gate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gate)


def write_rules(root: Path, text: str) -> None:
    (root / "config").mkdir(parents=True, exist_ok=True)
    (root / "config" / "gate-rules.yaml").write_text(text, encoding="utf-8")


DEFAULT_RULES = (
    "dedupe_hours: 12\n"
    "drop_patterns:\n"
    '  - "backup.*(completed successfully|success)"\n'
    '  - "health.?check.*ok"\n'
    "pass_routes: []\n"
)


class GateTests(unittest.TestCase):
    def _audit(self, root: Path) -> list[dict]:
        path = root / "logs" / "audit.jsonl"
        if not path.is_file():
            return []
        return [json.loads(l) for l in path.read_text(encoding="utf-8").splitlines() if l.strip()]

    def test_drop_rule_silent_no_pending(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            r = gate.process(
                {"route": "backup-sync", "title": "Daily backup completed successfully", "body": ""},
                root, now=lambda: 1_700_000_000,
            )
            self.assertEqual(r["verdict"], "SILENT")
            self.assertEqual(r["reason"], "rule:0")
            self.assertFalse((root / "state" / "pending-approvals.json").exists())
            self.assertEqual(len(self._audit(root)), 1)

    def test_pass_writes_pending_and_audit(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            payload = {"route": "backup-sync", "title": "Backup FAILED on /home", "body": "rsync exit 23"}
            r = gate.process(payload, root, now=lambda: 1_700_000_000)
            self.assertEqual(r["verdict"], "PASS")
            self.assertTrue(r["card"].startswith("unreachable:"))  # no widget in tests
            pending = json.loads((root / "state" / "pending-approvals.json").read_text())
            self.assertEqual(len(pending), 1)
            self.assertEqual(pending[0]["title"], "Backup FAILED on /home")
            self.assertEqual(pending[0]["verdict"], "PASS")

    def test_dedupe_window(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            payload = {"route": "manual-test", "title": "Disk at 97%", "body": ""}
            t0 = 1_700_000_000
            self.assertEqual(gate.process(payload, root, now=lambda: t0)["verdict"], "PASS")
            # within 12h -> duplicate
            r = gate.process(payload, root, now=lambda: t0 + 3600)
            self.assertEqual((r["verdict"], r["reason"]), ("SILENT", "duplicate"))
            # after 12h -> passes again
            r = gate.process(payload, root, now=lambda: t0 + 12 * 3600 + 1)
            self.assertEqual(r["verdict"], "PASS")

    def test_paused_silences_without_ledger_poison(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            (root / "pause").touch()
            payload = {"route": "manual-test", "title": "Disk at 97%", "body": ""}
            r = gate.process(payload, root, now=lambda: 1_700_000_000)
            self.assertEqual((r["verdict"], r["reason"]), ("SILENT", "paused"))
            self.assertFalse((root / "state" / "ledger.json").exists())
            # unpause: same payload passes (paused drop was not deduped)
            (root / "pause").unlink()
            r = gate.process(payload, root, now=lambda: 1_700_000_100)
            self.assertEqual(r["verdict"], "PASS")

    def test_pass_route_bypasses_drop_rules(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, (
                "dedupe_hours: 12\n"
                'drop_patterns:\n  - "backup.*success"\n'
                "pass_routes:\n  - backup-sync\n"
            ))
            r = gate.process(
                {"route": "backup-sync", "title": "backup success report", "body": ""},
                root, now=lambda: 1_700_000_000,
            )
            self.assertEqual(r["verdict"], "PASS")

    def test_simulate_writes_only_audit(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            r = gate.process(
                {"route": "manual-test", "title": "Disk at 97%", "body": ""},
                root, simulate=True, now=lambda: 1_700_000_000,
            )
            self.assertEqual(r["verdict"], "PASS")
            self.assertFalse((root / "state" / "pending-approvals.json").exists())
            self.assertFalse((root / "state" / "ledger.json").exists())
            audit = self._audit(root)
            self.assertEqual(len(audit), 1)
            self.assertTrue(audit[0]["simulate"])

    def test_card_wire_format_to_fake_widget(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            sock_file = Path(temp) / "fake.sock"
            received: list[dict] = []

            def serve() -> None:
                srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                srv.bind(str(sock_file))
                srv.listen(1)
                srv.settimeout(5)
                conn, _ = srv.accept()
                data = b""
                while not data.endswith(b"\n"):
                    chunk = conn.recv(65536)
                    if not chunk:
                        break
                    data += chunk
                received.append(json.loads(data.decode()))
                conn.sendall(b'{"result": "card presented"}\n')
                conn.close()
                srv.close()

            thread = threading.Thread(target=serve, daemon=True)
            thread.start()
            old = os.environ.get("REALMHEART_COMPANION_SOCK")
            os.environ["REALMHEART_COMPANION_SOCK"] = str(sock_file)
            try:
                r = gate.process(
                    {"route": "manual-test", "title": "Disk at 97%", "body": "rootfs full", "urgency": "urgent"},
                    root, now=lambda: 1_700_000_000,
                )
            finally:
                if old is None:
                    os.environ.pop("REALMHEART_COMPANION_SOCK", None)
                else:
                    os.environ["REALMHEART_COMPANION_SOCK"] = old
            thread.join(timeout=5)
            self.assertEqual(r["card"], "delivered")
            self.assertEqual(len(received), 1)
            self.assertEqual(received[0]["tool"], "inbox_card")
            self.assertEqual(received[0]["urgency"], "urgent")
            self.assertTrue(received[0]["summary"].startswith("Disk at 97%"))

    def test_unhealthy_alert_not_dropped(self) -> None:
        # Round-33 L33-01: 'healthy' must not match inside 'unhealthy'.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES.replace(
                '"health.?check.*ok"', r'"\bhealth.?check\b.*\b(ok|passed|healthy)\b"'))
            r = gate.process(
                {"route": "monitor", "title": "health check: node-3 unhealthy", "body": ""},
                root, now=lambda: 1_700_000_000,
            )
            self.assertEqual(r["verdict"], "PASS")
            # and the genuine ok case still drops
            r = gate.process(
                {"route": "monitor", "title": "health check ok", "body": ""},
                root, now=lambda: 1_700_000_100,
            )
            self.assertEqual(r["verdict"], "SILENT")

    def test_failure_language_never_dropped(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            r = gate.process(
                {"route": "backup-sync",
                 "title": "Backup FAILED; last success yesterday", "body": ""},
                root, now=lambda: 1_700_000_000,
            )
            self.assertEqual(r["verdict"], "PASS")

    def test_pending_write_failure_is_retryable(self) -> None:
        # Round-33 L33-02: failed pending write must not poison
        # dedupe; retry after fixing storage passes again.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            state = root / "state"
            state.mkdir(parents=True)
            (state / "pending-approvals.json").mkdir()  # unwritable target
            payload = {"route": "manual-test", "title": "Disk at 97%", "body": ""}
            r = gate.process(payload, root, now=lambda: 1_700_000_000)
            self.assertEqual(r["verdict"], "PASS")
            self.assertTrue(str(r.get("state_error", "")).startswith("pending:"))
            ledger_path = state / "ledger.json"
            ledger = json.loads(ledger_path.read_text()) if ledger_path.exists() else []
            self.assertEqual(ledger, [])  # not poisoned
            (state / "pending-approvals.json").rmdir()
            r = gate.process(payload, root, now=lambda: 1_700_000_100)
            self.assertEqual(r["verdict"], "PASS")
            self.assertNotIn("state_error", r)

    def test_corrupt_ledger_ts_survives(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            state = root / "state"
            state.mkdir(parents=True)
            (state / "ledger.json").write_text(
                json.dumps([{"hash": "x", "ts": "soon", "route": "r"}]), encoding="utf-8")
            r = gate.process(
                {"route": "manual-test", "title": "Disk at 97%", "body": ""},
                root, now=lambda: 1_700_000_000,
            )
            self.assertEqual(r["verdict"], "PASS")

    def test_main_crash_fails_visible(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            payload = root / "p.json"
            payload.write_text(json.dumps(
                {"route": "manual-test", "title": "Disk at 97%", "body": ""}), encoding="utf-8")
            original = gate.process
            def boom(*a, **k):
                raise RuntimeError("boom")
            gate.process = boom
            try:
                rc = gate.main(["--root", str(root), "--payload-file", str(payload)])
            finally:
                gate.process = original
            self.assertEqual(rc, 0)  # webhook contract: exit 0
            audit = self._audit(root)
            self.assertTrue(any(a.get("verdict") == "ERROR" for a in audit))

    def test_main_malformed_payload_exit_2(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            bad = root / "bad.json"
            bad.write_text("not json", encoding="utf-8")
            rc = gate.main(["--root", str(root), "--payload-file", str(bad)])
            self.assertEqual(rc, 2)


if __name__ == "__main__":
    unittest.main()
