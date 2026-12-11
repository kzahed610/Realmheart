"""Slice 14: friction decay sink + briefing staleness + replay tests."""

from __future__ import annotations

import importlib.util
import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parents[2]
GATE_DIR = REPO / "assets/proactivity/scripts/gate"


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


import sys
sys.path.insert(0, str(GATE_DIR))
gate = _load("gate_route", GATE_DIR / "gate_route.py")
friction = _load("friction", GATE_DIR / "friction.py")
briefing = _load("boot_briefing", GATE_DIR / "boot_briefing.py")
replay = _load("simulate_replay", GATE_DIR / "simulate_replay.py")

NOW = 1_700_000_000


def _seed_decay(root: Path, route: str, shown: int, dismissed: int) -> None:
    (root / "state").mkdir(parents=True, exist_ok=True)
    hashes = [f"hash{i:03d}" for i in range(shown)]
    ledger = [{"hash": h, "ts": NOW - 1000, "route": route, "verdict": "PASS"}
              for h in hashes]
    (root / "state" / "ledger.json").write_text(json.dumps(ledger), encoding="utf-8")
    rejected = [{"hash": hashes[i], "route": route, "ts": NOW - 500,
                 "reason": "noise", "title": "x"} for i in range(dismissed)]
    (root / "state" / "rejected.json").write_text(
        json.dumps(rejected), encoding="utf-8")


class FrictionSinkTests(unittest.TestCase):
    def test_decayed_route_sinks_to_reports(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            _seed_decay(root, "noisy", shown=5, dismissed=4)  # 0.8 ratio
            with mock.patch.object(gate, "deliver_card",
                                   return_value="delivered") as deliver:
                r = gate.process({"route": "noisy", "title": "New noise",
                                  "body": ""}, root, now=lambda: NOW)
            self.assertEqual(r["verdict"], "PASS")
            self.assertEqual(r["card"], "skipped:friction-decay")
            deliver.assert_not_called()
            reports = (root / "state" / "reports.jsonl").read_text()
            self.assertIn('"kind": "friction"', reports)
            pending = json.loads(
                (root / "state" / "pending-approvals.json").read_text())
            self.assertEqual(len(pending), 1)  # still recorded

    def test_below_threshold_still_delivers(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            _seed_decay(root, "noisy", shown=5, dismissed=2)  # 0.4 ratio
            with mock.patch.object(gate, "deliver_card",
                                   return_value="delivered") as deliver:
                r = gate.process({"route": "noisy", "title": "New thing",
                                  "body": ""}, root, now=lambda: NOW)
            self.assertEqual(r["card"], "delivered")
            deliver.assert_called_once()

    def test_reminder_route_exempt(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            _seed_decay(root, "reminder", shown=6, dismissed=6)
            with mock.patch.object(gate, "deliver_card",
                                   return_value="delivered") as deliver:
                r = gate.process({"route": "reminder", "title": "Stretch",
                                  "body": ""}, root, now=lambda: NOW)
            self.assertEqual(r["card"], "delivered")
            deliver.assert_called_once()


class FrictionPruneTests(unittest.TestCase):
    def test_old_entries_pruned_like_gate(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            _seed_decay(root, "noisy", shown=5, dismissed=4)
            ledger = json.loads((root / "state" / "ledger.json").read_text())
            for e in ledger:
                e["ts"] = NOW - 8 * 86400  # beyond the 7d prune window
            (root / "state" / "ledger.json").write_text(
                json.dumps(ledger), encoding="utf-8")
            stats = friction.compute_friction(root, rules={}, now=lambda: NOW)
            self.assertEqual(stats["routes"]["noisy"]["shown"], 0)
            self.assertFalse(stats["routes"]["noisy"]["decayed"])


class BriefingStaleTests(unittest.TestCase):
    def test_stale_schedule_surfaces(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "state").mkdir(parents=True, exist_ok=True)
            hyp = root / "state" / "schedule-hypothesis.md"
            hyp.write_text("- ~08:00 gym (confidence 0.71)\n", encoding="utf-8")
            old = NOW - 20 * 86400
            os.utime(hyp, (old, old))
            env = briefing.assemble_envelope(root, now=lambda: NOW)
            self.assertTrue(env["schedule_stale"])
            self.assertGreaterEqual(env["schedule_age_days"], 20)
            self.assertIn("stale", briefing.envelope_card_text(env))

    def test_corrupt_hypothesis_bytes_do_not_crash(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "state").mkdir(parents=True, exist_ok=True)
            (root / "state" / "schedule-hypothesis.md").write_bytes(b"\xff\xfe junk")
            env = briefing.assemble_envelope(root, now=lambda: NOW)
            self.assertEqual(env["schedule_excerpt"], "")

    def test_fresh_schedule_not_stale(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "state").mkdir(parents=True, exist_ok=True)
            hyp = root / "state" / "schedule-hypothesis.md"
            hyp.write_text("- ~08:00 gym (confidence 0.71)\n", encoding="utf-8")
            os.utime(hyp, (NOW - 100, NOW - 100))
            env = briefing.assemble_envelope(root, now=lambda: NOW)
            self.assertFalse(env["schedule_stale"])


class ReplayTests(unittest.TestCase):
    def test_replay_counts(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "state").mkdir(parents=True, exist_ok=True)
            (root / "config").mkdir(parents=True, exist_ok=True)
            (root / "config" / "gate-rules.yaml").write_text(
                "drop_patterns:\n  - \"routine.*ok\"\n", encoding="utf-8")
            pending = [
                {"id": "a", "route": "backup-sync", "title": "Backup FAILED",
                 "body": "rsync exit 23"},
                {"id": "b", "route": "backup-sync", "title": "routine check ok",
                 "body": ""},
                {"id": "c", "route": "backup-sync", "title": "Disk at 97%",
                 "body": ""},
            ]
            (root / "state" / "pending-approvals.json").write_text(
                json.dumps(pending), encoding="utf-8")
            summary = replay.run_replay(root, now=lambda: NOW)
            # replay must not pollute the live audit log
            audit_path = root / "logs" / "audit.jsonl"
            self.assertFalse(audit_path.exists() and audit_path.read_text().strip())
            self.assertEqual(summary["replayed"], 3)
            self.assertEqual(summary["verdicts"].get("PASS"), 2)
            self.assertEqual(summary["verdicts"].get("SILENT"), 1)


if __name__ == "__main__":
    unittest.main()
