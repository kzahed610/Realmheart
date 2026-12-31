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
from unittest import mock
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "assets" / "proactivity" / "scripts" / "gate" / "gate_route.py"

spec = importlib.util.spec_from_file_location("gate_route", SCRIPT)
gate = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gate)

# Test isolation (2026-12-31): PASS/reminder process() calls attempt a
# REAL card delivery to the companion socket. Without this, the
# reminder-route tests queued live reminder pills on the owner's
# widget (gate-…/rem-x fixtures, journal 21:43 + 22:54 on 2026-12-30).
# Tests that verify the wire format override the env to a fake socket.
os.environ.setdefault("REALMHEART_COMPANION_SOCK",
                      "/tmp/realmheart-test-no-such.sock")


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
            # Stub the widget socket: a live widget must not make
            # this test environment-dependent (post-restart flake).
            with mock.patch.object(gate, "deliver_card",
                                   return_value="unreachable:FileNotFoundError"):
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

    def test_reminder_id_from_dedupe(self) -> None:
        self.assertEqual(gate._reminder_id_from_dedupe("reminder:rem-abc:1700000000"), "rem-abc")
        self.assertEqual(gate._reminder_id_from_dedupe("reminder:rem-abc:pre:1700000000"), "rem-abc")
        self.assertEqual(gate._reminder_id_from_dedupe("other:x"), "")
        self.assertEqual(gate._reminder_id_from_dedupe(""), "")

    def test_reminder_route_bypasses_pause(self) -> None:
        # Owner 2026-12-29: user-created reminders are commitments, not
        # agent-initiated proactivity — the sentinel must not hold them.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            (root / "pause").touch()
            payload = {"route": "reminder", "title": "Timer done", "body": "",
                       "urgency": "urgent", "dedupe_key": "reminder:rem-x:1700000000"}
            r = gate.process(payload, root, now=lambda: 1_700_000_000)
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

    def test_corrupt_rejected_fails_closed_l14(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            state = root / "state"
            state.mkdir(parents=True)
            (state / "rejected.json").write_text("{not json", encoding="utf-8")
            payload = {"route": "manual-test", "title": "Disk at 97%", "body": ""}
            r = gate.process(payload, root, now=lambda: 1_700_000_000)
            self.assertEqual((r["verdict"], r["reason"]),
                             ("SILENT", "rejected_unreadable"))
            self.assertFalse((state / "pending-approvals.json").exists())
            self.assertTrue(any(a.get("reason") == "rejected_unreadable"
                                for a in self._audit(root)))
            # Healing the file restores flow on the next event.
            (state / "rejected.json").write_text("[]", encoding="utf-8")
            r = gate.process(payload, root, now=lambda: 1_700_000_100)
            self.assertEqual(r["verdict"], "PASS")

    def test_corrupt_ledger_audited_once_per_content_l14(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            state = root / "state"
            state.mkdir(parents=True)
            ledger = state / "ledger.json"
            payload = {"route": "manual-test", "title": "Disk at 97%", "body": ""}
            ledger.write_text("{corrupt-a", encoding="utf-8")
            r1 = gate.process(payload, root, now=lambda: 1_700_000_000)
            self.assertEqual(r1["verdict"], "PASS")
            self.assertIn("ledger_corrupt", r1)
            resets = [a for a in self._audit(root)
                      if a.get("event") == "ledger_corrupt_reset"]
            self.assertEqual(len(resets), 1)
            # Same corrupt bytes again: flagged, but not re-audited.
            ledger.write_text("{corrupt-a", encoding="utf-8")
            r2 = gate.process(payload, root, now=lambda: 1_700_100_000)
            self.assertIn("ledger_corrupt", r2)
            resets = [a for a in self._audit(root)
                      if a.get("event") == "ledger_corrupt_reset"]
            self.assertEqual(len(resets), 1)
            # Different corrupt bytes: audited again.
            ledger.write_text("{corrupt-b-different", encoding="utf-8")
            gate.process(payload, root, now=lambda: 1_700_200_000)
            resets = [a for a in self._audit(root)
                      if a.get("event") == "ledger_corrupt_reset"]
            self.assertEqual(len(resets), 2)

    def test_invalid_never_drop_regex_falls_back_l14(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES + (
                "never_drop_patterns:\n"
                '  - "(unclosed"\n'))
            r = gate.process(
                {"route": "backup-sync",
                 "title": "Backup FAILED; last success yesterday", "body": ""},
                root, now=lambda: 1_700_000_000,
            )
            # Built-in guard restored: failure language still protected.
            self.assertEqual(r["verdict"], "PASS")
            self.assertTrue(r.get("never_drop_config_error"))

    def test_malformed_payload_audited_l14(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            bad = root / "bad.json"
            bad.write_text('{"route": SECRET_CANARY not-json', encoding="utf-8")
            rc = gate.main(["--root", str(root), "--payload-file", str(bad)])
            self.assertEqual(rc, 2)
            audit_text = (root / "logs" / "audit.jsonl").read_text(
                encoding="utf-8")
            self.assertIn("MALFORMED", audit_text)
            self.assertNotIn("SECRET_CANARY", audit_text)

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

TIER_RULES = DEFAULT_RULES + (
    "decision_tier:\n"
    "  enabled: true\n"
    "  model: test-model\n"
    "  api_key_env: GATE_TEST_KEY\n"
    "  daily_limit: 20\n"
    "  max_retries: 5\n"
    "  allow_paid_override: true\n"
)


CIRCUIT_RULES = DEFAULT_RULES + (
    "decision_tier:\n"
    "  enabled: true\n"
    "  model: test-model\n"
    "  api_key_env: GATE_TEST_KEY\n"
    "  daily_limit: 100\n"
    "  max_retries: 0\n"
    "  circuit_threshold: 5\n"
    "  circuit_cooldown_hours: 24\n"
    "  allow_paid_override: true\n"
)


def fake_transport(script):
    """script: list of (status, reply). Returns (fn, calls list)."""
    calls = []
    def fn(prompt, model, api_key):
        calls.append({"prompt": prompt, "model": model, "key": api_key})
        idx = min(len(calls) - 1, len(script) - 1)
        return script[idx]
    return fn, calls


class DeciderTests(unittest.TestCase):
    def _setup(self, root: Path, rules: str = TIER_RULES) -> Path:
        write_rules(root, rules)
        env = root / "companion.env"
        env.write_text("GATE_TEST_KEY=testkey123\n", encoding="utf-8")
        return env

    def test_model_inbox(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            fn, calls = fake_transport([(200, "VERDICT: INBOX\nREASON: glanceable\nCONFIDENCE: 0.9")])
            r = gate.process({"route": "manual-test", "title": "Disk at 97%", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env)
            self.assertEqual(r["verdict"], "PASS")
            self.assertEqual(r["model_verdict"], "INBOX")
            pending = json.loads((root / "state/pending-approvals.json").read_text())
            self.assertEqual(pending[0]["verdict"], "INBOX")
            self.assertEqual(len(calls), 1)

    def test_decider_prompt_carries_rejected_digest_m31(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            state = root / "state"
            state.mkdir(parents=True)
            (state / "rejected.json").write_text(json.dumps([
                {"hash": "old1", "title": "Nightly noise\nreport",
                 "route": "cron", "ts": 1, "reason": "too noisy"},
                {"hash": "old2", "title": "Mention of secret-thing here",
                 "route": "cron", "ts": 2, "reason": "denied topic"},
            ]), encoding="utf-8")
            (root / "config" / "denylist.yaml").write_text(
                'deny_path_patterns:\n  - "secret-thing"\n', encoding="utf-8")
            fn, calls = fake_transport([(200, "VERDICT: INBOX\nREASON: glanceable\nCONFIDENCE: 0.9")])
            r = gate.process({"route": "manual-test", "title": "Fresh different thing", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env)
            self.assertEqual(r["verdict"], "PASS")
            prompt = calls[0]["prompt"]
            self.assertIn("Previously rejected ideas", prompt)
            self.assertIn("count=2", prompt)
            self.assertIn("Nightly noise report (too noisy)", prompt)
            # Denylist scrub: the denied entry never reaches the prompt.
            self.assertNotIn("secret-thing", prompt)
            self.assertNotIn("{rejected_digest}", prompt)

    def test_rejected_digest_caps_fields_m31(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            state = root / "state"
            state.mkdir(parents=True)
            (state / "rejected.json").write_text(json.dumps([
                {"title": "T" * 300, "reason": "R" * 300},
            ]), encoding="utf-8")
            text = gate.rejected_digest_text(root)
            self.assertLessEqual(len(text), 1200)
            self.assertNotIn("T" * 100, text)

    def test_model_silent_drops_without_pending(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            fn, _ = fake_transport([(200, "VERDICT: SILENT\nREASON: routine\nCONFIDENCE: 0.95")])
            r = gate.process({"route": "manual-test", "title": "Weekly report ready", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env)
            self.assertEqual(r["verdict"], "SILENT")
            self.assertFalse((root / "state/pending-approvals.json").exists())

    def test_low_confidence_and_garbage_become_approval(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            fn, _ = fake_transport([(200, "VERDICT: SILENT\nREASON: x\nCONFIDENCE: 0.1")])
            r = gate.process({"route": "manual-test", "title": "Odd event one", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env)
            self.assertEqual(r["model_verdict"], "APPROVAL")
            fn2, _ = fake_transport([(200, "I dunno, maybe.")])
            r = gate.process({"route": "manual-test", "title": "Odd event two", "body": ""},
                             root, now=lambda: 1_700_000_100, transport=fn2,
                             sleep_fn=lambda s: None, env_file=env)
            self.assertEqual(r["model_verdict"], "APPROVAL")

    def test_503_retries_with_backoff_then_succeeds(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            fn, calls = fake_transport([
                (503, ""), (500, ""), (200, "VERDICT: INBOX\nREASON: r\nCONFIDENCE: 0.8"),
            ])
            sleeps: list[float] = []
            r = gate.process({"route": "manual-test", "title": "Retry event", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=sleeps.append, env_file=env)
            self.assertEqual(r["model_verdict"], "INBOX")
            self.assertEqual(len(calls), 3)
            self.assertEqual(sleeps, [1, 2])

    def test_503_exhaustion_falls_back_to_rules(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            fn, calls = fake_transport([(503, "")])
            sleeps: list[float] = []
            r = gate.process({"route": "manual-test", "title": "Retry event", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=sleeps.append, env_file=env)
            self.assertEqual(r["verdict"], "PASS")  # rules verdict stands
            self.assertNotIn("model_verdict", r)
            self.assertTrue(r["decider_error"].startswith("tier_unavailable:http_503"))
            self.assertEqual(len(calls), 6)  # 1 + 5 retries
            self.assertEqual(sleeps, [1, 2, 4, 8, 16])

    def test_429_noted_no_retry_fallback(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            fn, calls = fake_transport([(429, "")])
            r = gate.process({"route": "manual-test", "title": "Limited event", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env)
            self.assertEqual(r["verdict"], "PASS")
            self.assertEqual(r["decider_error"], "rate_limited")
            self.assertEqual(len(calls), 1)
            notes = (root / "state/rate-limit-notes.jsonl").read_text()
            self.assertIn('"status": 429', notes)

    def test_circuit_trips_after_threshold_and_resumes(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root, CIRCUIT_RULES)
            fn, calls = fake_transport([(503, "")])
            results = []
            for i in range(5):
                results.append(gate.process(
                    {"route": "manual-test", "title": f"Fail event {i}", "body": ""},
                    root, now=lambda: 1_700_000_000 + i * 10, transport=fn,
                    sleep_fn=lambda s: None, env_file=env))
            # 5 events x (1 try + max_retries=0 in TIER_RULES?) -> each consult failed once
            tripped_state = json.loads(
                (root / "state/tier-circuit.json").read_text())
            self.assertGreater(tripped_state["decider"]["paused_until"], 0)
            pending = json.loads((root / "state/pending-approvals.json").read_text())
            trips = [e for e in pending if e.get("route") == "circuit-breaker"]
            self.assertEqual(len(trips), 1)
            calls_before = len(calls)
            r = gate.process({"route": "manual-test", "title": "During pause", "body": ""},
                             root, now=lambda: 1_700_000_100, transport=fn,
                             sleep_fn=lambda s: None, env_file=env)
            self.assertEqual(r.get("decider_error"), "circuit_open")
            self.assertEqual(len(calls), calls_before)  # zero calls while open
            # after cooldown (24h): consults resume; success resets
            fn_ok, _ = fake_transport(
                [(200, "VERDICT: INBOX\nREASON: back\nCONFIDENCE: 0.9")])
            r = gate.process({"route": "manual-test", "title": "After cooldown", "body": ""},
                             root, now=lambda: 1_700_000_000 + 25 * 3600,
                             transport=fn_ok, sleep_fn=lambda s: None, env_file=env)
            self.assertEqual(r.get("model_verdict"), "INBOX")
            state = json.loads((root / "state/tier-circuit.json").read_text())
            self.assertEqual(state["decider"]["failures"], 0)
            self.assertEqual(state["decider"]["paused_until"], 0)

    def test_circuit_success_resets_streak(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root, CIRCUIT_RULES)

            def run(i, script):
                fn, _ = fake_transport(script)
                return gate.process(
                    {"route": "manual-test", "title": f"Streak {i}", "body": ""},
                    root, now=lambda: 1_700_000_000 + i * 10, transport=fn,
                    sleep_fn=lambda s: None, env_file=env)

            for i in range(4):
                run(i, [(503, "")])
            run(10, [(200, "VERDICT: INBOX\nREASON: ok\nCONFIDENCE: 0.9")])
            for i in range(4):
                run(20 + i, [(503, "")])
            state = json.loads((root / "state/tier-circuit.json").read_text())
            self.assertEqual(state["decider"]["paused_until"], 0)
            self.assertEqual(state["decider"]["failures"], 4)

    def test_paid_model_blocked_without_override(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            rules = DEFAULT_RULES + (
                "decision_tier:\n  enabled: true\n  model: some-paid-model\n"
                "  api_key_env: GATE_TEST_KEY\n  daily_limit: 20\n"
                "  max_retries: 0\n")
            env = self._setup(root, rules)
            fn, calls = fake_transport(
                [(200, "VERDICT: INBOX\nREASON: r\nCONFIDENCE: 0.9")])
            r = gate.process({"route": "manual-test", "title": "Guard event", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env)
            self.assertEqual(r.get("decider_error"), "paid_model_blocked")
            self.assertEqual(calls, [])  # zero dispatches

    def test_free_suffix_model_passes_guard(self) -> None:
        # H-08: :free passes only with cost:0 metadata verification.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            rules = DEFAULT_RULES + (
                "decision_tier:\n  enabled: true\n  model: some/model:free\n"
                "  api_key_env: GATE_TEST_KEY\n  daily_limit: 20\n"
                "  max_retries: 0\n")
            env = self._setup(root, rules)
            fn, calls = fake_transport(
                [(200, "VERDICT: INBOX\nREASON: r\nCONFIDENCE: 0.9")])
            fetches = []

            def fetcher():
                fetches.append(1)
                return [{"id": "some/model:free",
                         "pricing": {"prompt": "0", "completion": "0"}}]

            r = gate.process({"route": "manual-test", "title": "Free event", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env,
                             models_fetcher=fetcher)
            self.assertEqual(r.get("model_verdict"), "INBOX")
            self.assertEqual(len(calls), 1)
            self.assertEqual(len(fetches), 1)  # metadata verified, cached

    def test_free_suffix_unverified_blocked_h08(self) -> None:
        # H-08 regressions: :free with nonzero/absent metadata, and a
        # merely allowlisted paid model, never dispatch.
        cases = [
            ("unverified :free (fetch fails)", "some/model:free", None, []),
            ("unverified :free (nonzero pricing)", "some/model:free",
             [{"id": "some/model:free",
               "pricing": {"prompt": "0.0000001", "completion": "0"}}], []),
            ("allowlisted paid model", "some-paid-model", None,
             ["some-paid-model"]),
        ]
        for label, model, models, allowed in cases:
            with self.subTest(label=label), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                allowed_yaml = ""
                if allowed:
                    allowed_yaml = ("  allowed_models:\n"
                                    "    - some-paid-model\n")
                rules = DEFAULT_RULES + (
                    "decision_tier:\n  enabled: true\n"
                    f"  model: {model}\n"
                    "  api_key_env: GATE_TEST_KEY\n  daily_limit: 20\n"
                    "  max_retries: 0\n" + allowed_yaml)
                env = self._setup(root, rules)
                fn, calls = fake_transport(
                    [(200, "VERDICT: INBOX\nREASON: r\nCONFIDENCE: 0.9")])
                r = gate.process({"route": "manual-test", "title": "Guard event", "body": ""},
                                 root, now=lambda: 1_700_000_000, transport=fn,
                                 sleep_fn=lambda s: None, env_file=env,
                                 models_fetcher=lambda: models)
                self.assertEqual(r.get("decider_error"), "paid_model_blocked")
                self.assertEqual(calls, [])

    def test_free_model_cache_reuse_and_expiry_h08(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            calls = []

            def fetcher():
                calls.append(1)
                return [{"id": "a/b:free",
                         "pricing": {"prompt": "0", "completion": "0"}}]

            now = lambda: 1_700_000_000
            self.assertTrue(gate._verify_free_model("a/b:free", root, now, fetcher))
            self.assertTrue(gate._verify_free_model("a/b:free", root, now, fetcher))
            self.assertEqual(len(calls), 1)  # cached within TTL
            later = lambda: 1_700_000_000 + gate.FREE_MODEL_CACHE_SECONDS + 1
            self.assertTrue(gate._verify_free_model("a/b:free", root, later, fetcher))
            self.assertEqual(len(calls), 2)  # re-verified after TTL
            # Absent metadata denies even for a :free id (fresh root: no cache).
            fresh_root = Path(temp) / "fresh"
            self.assertFalse(gate._verify_free_model("a/b:free", fresh_root, now, lambda: None))

    def test_trusted_pin_passes_without_metadata_h08(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            rules = DEFAULT_RULES + (
                "decision_tier:\n  enabled: true\n"
                f"  model: {gate.TRUSTED_FREE_DEFAULT_MODEL}\n"
                "  api_key_env: GATE_TEST_KEY\n  daily_limit: 20\n"
                "  max_retries: 0\n")
            env = self._setup(root, rules)
            fn, calls = fake_transport(
                [(200, "VERDICT: INBOX\nREASON: r\nCONFIDENCE: 0.9")])

            def exploding_fetcher():
                raise AssertionError("pin must not need metadata")

            r = gate.process({"route": "manual-test", "title": "Pin event", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env,
                             models_fetcher=exploding_fetcher)
            self.assertEqual(r.get("model_verdict"), "INBOX")
            self.assertEqual(len(calls), 1)

    def test_quiet_suppresses_card_and_escalate_h01(self) -> None:
        # H-01: collector quiet verdict suppresses surfacing + wakes,
        # records stay in pending (deferred, not lost).
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "state").mkdir(parents=True)
            (root / "state" / "context.json").write_text(
                json.dumps({"quiet": {"active": True, "reason": "game"}}),
                encoding="utf-8")
            env = self._setup(root)
            fn, calls = fake_transport(
                [(200, "VERDICT: ESCALATE\nREASON: r\nCONFIDENCE: 0.9")])
            escalated = []

            def poster(payload, root_, tier, now, env_file=None):
                escalated.append(payload)
                return "wake_posted"

            r = gate.process({"route": "manual-test", "title": "Quiet event", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env,
                             escalate_poster=poster)
            self.assertEqual(r.get("card"), "skipped:quiet")
            self.assertEqual(r.get("escalate"), "skipped:quiet")
            self.assertEqual(escalated, [])
            pending = json.loads((root / "state/pending-approvals.json").read_text())
            self.assertEqual(pending[0]["verdict"], "ESCALATE")  # recorded, deferred

    def test_decayed_route_never_escalates_m24(self) -> None:
        # M-24: friction-decayed routes sink cards AND suppress wakes.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            (root / "state").mkdir(parents=True, exist_ok=True)
            hashes = [f"hash{i:03d}" for i in range(5)]
            (root / "state" / "ledger.json").write_text(json.dumps(
                [{"hash": h, "ts": 1_700_000_000 - 1000, "route": "manual-test",
                  "verdict": "PASS"} for h in hashes]), encoding="utf-8")
            (root / "state" / "rejected.json").write_text(json.dumps(
                [{"hash": hashes[i], "route": "manual-test",
                  "ts": 1_700_000_000 - 500, "reason": "noise", "title": "x"}
                 for i in range(4)]), encoding="utf-8")
            fn, _calls = fake_transport(
                [(200, "VERDICT: ESCALATE\nREASON: r\nCONFIDENCE: 0.9")])
            escalated = []

            def poster(payload, root_, tier, now, env_file=None):
                escalated.append(payload)
                return "wake_posted"

            r = gate.process({"route": "manual-test", "title": "Decayed escalate", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env,
                             escalate_poster=poster)
            self.assertEqual(r.get("card"), "skipped:friction-decay")
            self.assertEqual(r.get("escalate"), "skipped:friction-decay")
            self.assertEqual(escalated, [])

    def test_circuit_corrupt_state_fails_closed_m30(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            (root / "state").mkdir(parents=True, exist_ok=True)
            (root / "state" / "tier-circuit.json").write_text("{not json", encoding="utf-8")
            fn, calls = fake_transport(
                [(200, "VERDICT: INBOX\nREASON: r\nCONFIDENCE: 0.9")])
            r = gate.process({"route": "manual-test", "title": "Corrupt circuit", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env)
            self.assertEqual(r.get("decider_error"), "circuit_corrupt")
            self.assertEqual(calls, [])  # zero dispatches while corrupt
            audit = (root / "logs" / "audit.jsonl").read_text()
            self.assertIn("corrupt_state", audit)

    def test_circuit_corrupt_audits_once_and_never_heals_n08(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            (root / "state").mkdir(parents=True, exist_ok=True)
            circuit_path = root / "state" / "tier-circuit.json"
            circuit_path.write_text("{not json", encoding="utf-8")
            fn, calls = fake_transport(
                [(200, "VERDICT: INBOX\nREASON: r\nCONFIDENCE: 0.9")])
            for title in ("Corrupt one", "Corrupt two"):
                r = gate.process({"route": "manual-test", "title": title, "body": ""},
                                 root, now=lambda: 1_700_000_000, transport=fn,
                                 sleep_fn=lambda s: None, env_file=env)
                self.assertEqual(r.get("decider_error"), "circuit_corrupt")
            self.assertEqual(calls, [])
            audit = (root / "logs" / "audit.jsonl").read_text()
            self.assertEqual(audit.count('"event": "corrupt_state"'), 1)
            # record_failure must preserve corrupt bytes, never heal-reset
            self.assertFalse(
                gate._circuit_record_failure(root, 1_700_000_000, 5, 24, "boom"))
            self.assertEqual(circuit_path.read_text(encoding="utf-8"), "{not json")

    def test_free_model_cache_per_model_expiry_n02(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "state").mkdir(parents=True, exist_ok=True)
            ttl = gate.FREE_MODEL_CACHE_SECONDS
            (root / "state" / "model-free-cache.json").write_text(json.dumps({
                "verified_at": 1_700_000_000 - ttl - 10,
                "models": {
                    "old/model:free": True,   # legacy bool, stale global ts
                    "dead/model:free": True,  # legacy bool, stale -> pruned
                    "new/model:free": {"free": True,
                                       "verified_at": 1_700_000_000},
                }}), encoding="utf-8")
            fetches: list = []

            def fetcher():
                fetches.append(1)
                return [{"id": m, "pricing": {"prompt": "0", "completion": "0"}}
                        for m in ("old/model:free", "new/model:free",
                                  "dead/model:free")]

            now = lambda: 1_700_000_100
            # stale legacy entry re-verifies via fetch
            self.assertTrue(gate._verify_free_model("old/model:free", root, now, fetcher))
            self.assertEqual(len(fetches), 1)
            # fresh per-model entry stays cached (no second fetch)
            self.assertTrue(gate._verify_free_model("new/model:free", root, now, fetcher))
            self.assertEqual(len(fetches), 1)
            saved = json.loads(
                (root / "state" / "model-free-cache.json").read_text(encoding="utf-8"))
            self.assertNotIn("dead/model:free", saved["models"])  # pruned
            self.assertIsInstance(saved["models"]["old/model:free"], dict)

    def test_budget_cap_blocks_tier(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root, TIER_RULES.replace("daily_limit: 20", "daily_limit: 1"))
            state = root / "state"
            state.mkdir(parents=True)
            import time as _t
            today = gate._pacific_today(lambda: 1_700_000_000)  # M-25: decider budget = Pacific zone
            (state / "decision-budget.json").write_text(
                json.dumps({"date": today, "calls": 1}), encoding="utf-8")
            fn, calls = fake_transport([(200, "VERDICT: INBOX\nREASON: r\nCONFIDENCE: 0.9")])
            r = gate.process({"route": "manual-test", "title": "Budget event", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env)
            self.assertEqual(calls, [])
            self.assertEqual(r["decider_error"], "budget_exceeded")

    def test_missing_key_falls_back(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, TIER_RULES)
            fn, calls = fake_transport([(200, "VERDICT: INBOX\nREASON: r\nCONFIDENCE: 0.9")])
            r = gate.process({"route": "manual-test", "title": "No key event", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=root / "absent.env")
            self.assertEqual(calls, [])
            self.assertEqual(r["decider_error"], "tier_unavailable:no_key")

    def test_disabled_tier_never_calls(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)  # no decision_tier section
            fn, calls = fake_transport([(200, "VERDICT: INBOX\nREASON: r\nCONFIDENCE: 0.9")])
            r = gate.process({"route": "manual-test", "title": "Quiet event", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=root / "absent.env")
            self.assertEqual(calls, [])
            self.assertNotIn("model_verdict", r)


class EscalateTests(unittest.TestCase):
    def _env_with_secret(self, root: Path) -> Path:
        env = root / "companion.env"
        env.write_text("GATE_TEST_KEY=testkey123\nPROACTIVITY_WEBHOOK_SECRET=sekret\n",
                       encoding="utf-8")
        return env

    def test_nan_and_inf_confidence_become_approval(self) -> None:
        # Round-35 MINOR folded into 4b: NaN comparisons never
        # trip the low-confidence floor unless sanitized.
        for reply in ("VERDICT: SILENT\nREASON: r\nCONFIDENCE: NaN",
                      "VERDICT: SILENT\nREASON: r\nCONFIDENCE: Inf",
                      "VERDICT: SILENT\nREASON: r\nCONFIDENCE: 1.7"):
            verdict, conf = gate.parse_verdict(reply)
            self.assertEqual(verdict, "APPROVAL", reply)
            self.assertEqual(conf, 0.0, reply)

    def test_escalate_posts_and_records(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, TIER_RULES)
            env = self._env_with_secret(root)
            fn, _ = fake_transport([(200, "VERDICT: ESCALATE\nREASON: dig in\nCONFIDENCE: 0.9")])
            posted: list[dict] = []
            def poster(payload, root_, tier, now, env_file=None):
                posted.append(payload)
                return "escalate_posted"
            r = gate.process({"route": "manual-test", "title": "Crash loop", "body": "x400"},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env, escalate_poster=poster)
            self.assertEqual(r["model_verdict"], "ESCALATE")
            self.assertEqual(r["escalate"], "escalate_posted")
            self.assertEqual(len(posted), 1)
            self.assertEqual(posted[0]["title"], "Crash loop")
            pending = json.loads((root / "state/pending-approvals.json").read_text())
            self.assertEqual(pending[0]["verdict"], "ESCALATE")

    def test_escalate_socket_session_first(self) -> None:
        # Owner direction 2026-12-31: escalations go to the persistent
        # HOME/LIVE session via the socket first; webhook is fallback.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._env_with_secret(root)
            sock_file = root / "fake.sock"
            received: list[dict] = []
            server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            server.bind(str(sock_file)); server.listen(1); server.settimeout(5)
            def serve() -> None:
                conn, _ = server.accept()
                data = b""
                while not data.endswith(b"\n"):
                    chunk = conn.recv(65536)
                    if not chunk:
                        break
                    data += chunk
                received.append(json.loads(data.decode()))
                conn.sendall(b'{"result": "delivered:live"}\n')
                conn.close(); server.close()
            thread = threading.Thread(target=serve, daemon=True)
            thread.start()
            old = os.environ.get("REALMHEART_COMPANION_SOCK")
            os.environ["REALMHEART_COMPANION_SOCK"] = str(sock_file)
            def boom_opener(req, timeout=None):
                raise AssertionError("webhook must not fire when socket delivers")
            try:
                detail = gate.post_escalate(
                    {"title": "Crash loop", "body": "x400", "context": "ctx"},
                    root, {}, lambda: 1_700_000_000, env_file=env,
                    opener=boom_opener)
            finally:
                if old is None:
                    os.environ.pop("REALMHEART_COMPANION_SOCK", None)
                else:
                    os.environ["REALMHEART_COMPANION_SOCK"] = old
            thread.join(timeout=5)
            self.assertEqual(detail, "escalated:session")
            self.assertEqual(received[0]["tool"], "escalate")
            self.assertIn("Crash loop", received[0]["instruction"])

    def test_escalate_poster_failure_keeps_pass(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, TIER_RULES)
            env = self._env_with_secret(root)
            fn, _ = fake_transport([(200, "VERDICT: ESCALATE\nREASON: r\nCONFIDENCE: 0.9")])
            def boom(*a, **k):
                raise RuntimeError("down")
            r = gate.process({"route": "manual-test", "title": "Crash loop 2", "body": ""},
                             root, now=lambda: 1_700_000_000, transport=fn,
                             sleep_fn=lambda s: None, env_file=env, escalate_poster=boom)
            self.assertEqual(r["verdict"], "PASS")
            self.assertEqual(r["escalate"], "escalate_error:RuntimeError")

    def test_escalate_signature_scheme(self) -> None:
        import hashlib, hmac as _hmac
        url, body, headers = gate._escalate_request({"title": "t"}, "sekret", 1_700_000_000)
        expected = _hmac.new(b"sekret", b"1700000000." + body, hashlib.sha256).hexdigest()
        self.assertEqual(headers["X-Webhook-Signature-V2"], expected)
        self.assertEqual(headers["X-Webhook-Timestamp"], "1700000000")
        self.assertTrue(url.endswith("/webhooks/proactivity-escalate"))

    def test_escalate_daily_cap_blocks_post(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._env_with_secret(root)
            state = root / "state"
            state.mkdir(parents=True)
            import time as _t
            today = _t.strftime("%Y-%m-%d", _t.gmtime(1_700_000_000))
            (state / "escalate-budget.json").write_text(
                json.dumps({"date": today, "wakes": 6}), encoding="utf-8")
            calls: list = []
            def opener(req, timeout=None):
                calls.append(req)
                raise AssertionError("must not post at cap")
            tier = dict(gate.DECIDE_DEFAULTS)
            detail = gate.post_escalate(
                {"title": "t"}, root, tier, now=lambda: 1_700_000_000,
                env_file=env, opener=opener)
            self.assertEqual(detail, "escalate_skipped:daily_cap")
            self.assertEqual(calls, [])


    def test_denylist_path_pattern_drops_no_ledger(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            (root / "config" / "denylist.yaml").write_text(
                'deny_path_patterns:\n  - "vault/"\n', encoding="utf-8")
            r = gate.process(
                {"route": "manual-test", "title": "Sync notice", "body": "changed vault/notes.txt"},
                root, now=lambda: 1_700_000_000)
            self.assertEqual((r["verdict"], r["reason"]), ("SILENT", "denylist"))
            self.assertFalse((root / "state/ledger.json").exists())
            # remove the pattern: same payload passes (no poison)
            (root / "config" / "denylist.yaml").write_text("deny_path_patterns: []\n", encoding="utf-8")
            r = gate.process(
                {"route": "manual-test", "title": "Sync notice", "body": "changed vault/notes.txt"},
                root, now=lambda: 1_700_000_100)
            self.assertEqual(r["verdict"], "PASS")

    def test_invalid_deny_regex_falls_back_to_literal(self) -> None:
        # Round-37 MINOR fold-in: invalid patterns match literally
        # instead of failing open.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            (root / "config" / "denylist.yaml").write_text(
                'deny_path_patterns:\n  - "[unclosed"\n', encoding="utf-8")
            r = gate.process(
                {"route": "manual-test", "title": "Sync", "body": "wrote [unclosed bracket file"},
                root, now=lambda: 1_700_000_000)
            self.assertEqual((r["verdict"], r["reason"]), ("SILENT", "denylist"))
            r = gate.process(
                {"route": "manual-test", "title": "Sync ok", "body": "clean"},
                root, now=lambda: 1_700_000_100)
            self.assertEqual(r["verdict"], "PASS")

    def test_provenance_footer_in_card_summary(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES)
            sock_file = Path(temp) / "fake.sock"
            received: list[dict] = []
            def serve() -> None:
                srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                srv.bind(str(sock_file)); srv.listen(1); srv.settimeout(5)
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
            os.environ["REALMHEART_COMPANION_SOCK"] = str(sock_file)
            try:
                gate.process({"route": "backup-sync", "title": "Backup FAILED", "body": "exit 23"},
                             root, now=lambda: 1_700_000_000)
            finally:
                if old is None:
                    os.environ.pop("REALMHEART_COMPANION_SOCK", None)
                else:
                    os.environ["REALMHEART_COMPANION_SOCK"] = old
            thread.join(timeout=5)
            self.assertEqual(len(received), 1)
            self.assertIn("via backup-sync · PASS", received[0]["summary"])

    def test_card_budget_caps_deliveries(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES + "interrupt_budget:\n  max_cards_per_day: 1\n")
            state = root / "state"
            state.mkdir(parents=True)
            import time as _t
            today = _t.strftime("%Y-%m-%d", _t.localtime(1_700_000_000))  # M-25: card budget = local zone
            (state / "card-budget.json").write_text(
                json.dumps({"date": today, "cards": 1}), encoding="utf-8")
            r = gate.process({"route": "manual-test", "title": "Over budget", "body": ""},
                             root, now=lambda: 1_700_000_000)
            self.assertEqual(r["verdict"], "PASS")
            self.assertEqual(r["card"], "skipped:budget")
            # pending record still written (budget never loses alerts)
            pending = json.loads((root / "state/pending-approvals.json").read_text())
            self.assertEqual(len(pending), 1)

    def test_reminder_route_exempt_from_card_budget(self) -> None:
        # Owner 2026-12-29: user-created reminders always show (RD4) —
        # budget exhaustion must never eat one.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            write_rules(root, DEFAULT_RULES + "interrupt_budget:\n  max_cards_per_day: 1\n")
            state = root / "state"
            state.mkdir(parents=True)
            import time as _t
            today = _t.strftime("%Y-%m-%d", _t.localtime(1_700_000_000))
            (state / "card-budget.json").write_text(
                json.dumps({"date": today, "cards": 1}), encoding="utf-8")
            r = gate.process(
                {"route": "reminder", "title": "Timer", "body": "", "urgency": "urgent",
                 "dedupe_key": "reminder:rem-x:1700000000"},
                root, now=lambda: 1_700_000_000)
            self.assertEqual(r["verdict"], "PASS")
            self.assertNotEqual(r["card"], "skipped:budget")

    def test_main_malformed_payload_exit_2(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            bad = root / "bad.json"
            bad.write_text("not json", encoding="utf-8")
            rc = gate.main(["--root", str(root), "--payload-file", str(bad)])
            self.assertEqual(rc, 2)


if __name__ == "__main__":
    unittest.main()
