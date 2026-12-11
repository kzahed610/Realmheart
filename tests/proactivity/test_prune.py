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


if __name__ == "__main__":
    unittest.main()
