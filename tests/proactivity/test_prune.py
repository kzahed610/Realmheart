"""Slice 8: retention prune tests."""

from __future__ import annotations

import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location(
    "prune", REPO / "assets/proactivity/scripts/gate/prune.py")
prune_mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prune_mod)

NOW = 1_700_000_000


class PruneTests(unittest.TestCase):
    def test_prunes_old_keeps_fresh_and_unparseable(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "logs").mkdir(parents=True)
            old = NOW - 40 * 86400
            fresh = NOW - 3600
            lines = [
                json.dumps({"ts": old, "verdict": "PASS"}),
                json.dumps({"ts": fresh, "verdict": "PASS"}),
                "garbage-line",
            ]
            (root / "logs" / "audit.jsonl").write_text("\n".join(lines) + "\n", encoding="utf-8")
            result = prune_mod.prune(root, retention_days=30, now=lambda: NOW)
            self.assertEqual(result["audit"], 1)
            kept = (root / "logs" / "audit.jsonl").read_text()
            self.assertIn(str(fresh), kept)
            self.assertIn("garbage-line", kept)
            self.assertNotIn(str(old), kept)

    def test_pause_refuses_prune_h09(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "logs").mkdir(parents=True)
            (root / "pause").touch()
            old = NOW - 40 * 86400
            original = json.dumps({"ts": old, "verdict": "PASS"}) + "\n"
            (root / "logs" / "audit.jsonl").write_text(original, encoding="utf-8")
            result = prune_mod.prune(root, retention_days=30, now=lambda: NOW)
            self.assertTrue(result.get("paused"))
            self.assertEqual((root / "logs" / "audit.jsonl").read_text(), original)

    def test_reports_and_outcomes_pruned_l16(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "state").mkdir(parents=True)
            old = NOW - 40 * 86400
            fresh = NOW - 3600
            for name in ("reports.jsonl", "reminder-outcomes.jsonl"):
                (root / "state" / name).write_text(
                    json.dumps({"ts": old}) + "\n"
                    + json.dumps({"ts": fresh}) + "\n", encoding="utf-8")
            result = prune_mod.prune(root, retention_days=30, now=lambda: NOW)
            self.assertEqual(result["reports"], 1)
            self.assertEqual(result["reminder_outcomes"], 1)
            for name in ("reports.jsonl", "reminder-outcomes.jsonl"):
                kept = (root / "state" / name).read_text()
                self.assertIn(str(fresh), kept)
                self.assertNotIn(str(old), kept)

    def test_unparseable_dropped_after_three_passes_l16(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "logs").mkdir(parents=True)
            fresh = NOW - 3600
            (root / "logs" / "audit.jsonl").write_text(
                json.dumps({"ts": fresh}) + "\ngarbage-line\n", encoding="utf-8")
            for _ in range(2):
                result = prune_mod.prune(root, retention_days=30,
                                         now=lambda: NOW)
                self.assertEqual(result["dropped_unparseable"], 0)
                self.assertIn("garbage-line",
                              (root / "logs" / "audit.jsonl").read_text())
            result = prune_mod.prune(root, retention_days=30, now=lambda: NOW)
            self.assertEqual(result["dropped_unparseable"], 1)
            self.assertEqual(result["audit_dropped_unparseable"], 1)
            kept = (root / "logs" / "audit.jsonl").read_text()
            self.assertNotIn("garbage-line", kept)
            self.assertIn(str(fresh), kept)

    def test_unparseable_grace_is_per_line_n10(self) -> None:
        # A line first seen on the pass where an older line drops
        # must keep its own grace (per-file counting dropped it).
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "logs").mkdir(parents=True)
            fresh = NOW - 3600
            audit = root / "logs" / "audit.jsonl"
            audit.write_text(
                json.dumps({"ts": fresh}) + "\nold-garbage\n", encoding="utf-8")
            for _ in range(2):
                prune_mod.prune(root, retention_days=30, now=lambda: NOW)
            audit.write_text(
                json.dumps({"ts": fresh}) + "\nold-garbage\nnew-garbage\n",
                encoding="utf-8")
            result = prune_mod.prune(root, retention_days=30, now=lambda: NOW)
            self.assertEqual(result["dropped_unparseable"], 1)  # old only
            kept = audit.read_text()
            self.assertNotIn("old-garbage", kept)
            self.assertIn("new-garbage", kept)

    def test_invalid_utf8_does_not_crash_l16(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "logs").mkdir(parents=True)
            fresh = NOW - 3600
            (root / "logs" / "audit.jsonl").write_bytes(
                b"\xff\xfe broken\n"
                + (json.dumps({"ts": fresh}) + "\n").encode())
            result = prune_mod.prune(root, retention_days=30, now=lambda: NOW)
            self.assertEqual(result["audit"], 0)
            self.assertIn(str(fresh),
                          (root / "logs" / "audit.jsonl").read_text(
                              encoding="utf-8", errors="replace"))


if __name__ == "__main__":
    unittest.main()
