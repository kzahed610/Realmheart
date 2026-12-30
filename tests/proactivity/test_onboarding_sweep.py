"""Slice 5b: routine sweep + schedule hypothesis + fold-in tests.

Canary contract: denied names (.env files, secret-named files,
denylisted dirs) must never appear in the digest; only counts.
"""

from __future__ import annotations

import datetime
import importlib.util
import json
import os
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


def _load(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(
        name, REPO / "assets/proactivity/scripts/onboarding" / rel)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


sweep_mod = _load("routine_sweep", "routine_sweep.py")
hypo_mod = _load("schedule_hypothesis", "schedule_hypothesis.py")


def _mtime(year, month, day, hour):
    return datetime.datetime(year, month, day, hour, 30).timestamp()


class SweepTests(unittest.TestCase):
    def _tree(self, base: Path) -> None:
        (base / "projects" / "alpha").mkdir(parents=True)
        (base / "vaultdir").mkdir(parents=True)
        f1 = base / "projects" / "alpha" / "main.py"
        f1.write_text("x", encoding="utf-8")
        os.utime(f1, (_mtime(2026, 1, 5, 9), _mtime(2026, 1, 5, 9)))
        f2 = base / "projects" / "notes.md"
        f2.write_text("y", encoding="utf-8")
        os.utime(f2, (_mtime(2026, 1, 5, 21), _mtime(2026, 1, 5, 21)))
        # canaries: secret-named file + .env + denylisted dir contents
        (base / "projects" / "mysecret_canary.txt").write_text("CANARY", encoding="utf-8")
        (base / ".env.canary").write_text("CANARY", encoding="utf-8")
        (base / "vaultdir" / "hidden.txt").write_text("CANARY", encoding="utf-8")
        os.symlink(base / "projects", base / "linkdir")

    def test_sweep_metadata_only_denylist_enforced(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp) / "home"
            base.mkdir()
            self._tree(base)
            digest = sweep_mod.sweep(base, [r"vaultdir"], now=lambda: 1_700_000_000)
            blob = json.dumps(digest)
            self.assertNotIn("mysecret_canary", blob)
            self.assertNotIn(".env.canary", blob)
            self.assertNotIn("vaultdir", blob)
            self.assertNotIn("CANARY", blob)
            self.assertGreaterEqual(digest["totals"]["skipped_denied"], 3)
            self.assertEqual(digest["totals"]["files"], 2)
            self.assertEqual(digest["hour_histogram"][9], 1)
            self.assertEqual(digest["hour_histogram"][21], 1)
            paths = {d["path"] for d in digest["dirs"]}
            self.assertIn("projects", paths)
            self.assertIn("projects/alpha", paths)

    def test_sweep_symlink_not_followed(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp) / "home"
            base.mkdir()
            self._tree(base)
            digest = sweep_mod.sweep(base, [], now=lambda: 1_700_000_000)
            self.assertGreaterEqual(digest["totals"]["skipped_symlink"], 1)
            self.assertFalse(any(d["path"].startswith("linkdir") for d in digest["dirs"]))


class HypothesisTests(unittest.TestCase):
    def test_renders_windows_confidence_and_answers(self) -> None:
        hist = [0] * 24
        for h in (9, 10, 11, 21, 22):
            hist[h] = 50
        digest = {"hour_histogram": hist}
        answers = {"entries": [{"label": "Classes", "window_text": "weekdays 10:00-13:00"}]}
        text = hypo_mod.build_hypothesis(digest, answers, "2026-12-10T00:00:00+05:30")
        self.assertIn("09:00", text)
        self.assertIn("confidence", text)
        self.assertIn("Classes", text)
        self.assertIn("UNVERIFIED", text)

    def test_short_histogram_does_not_crash_l18(self) -> None:
        text = hypo_mod.build_hypothesis(
            {"hour_histogram": [3, 9, 2]}, {"entries": []}, "2026-01-01")
        self.assertIn("confidence", text)
        text = hypo_mod.build_hypothesis(
            {"hour_histogram": ["x", None, True], "totals": {}},
            {"entries": [{"label": "Gym", "window_text": "07:00"}]},
            "2026-01-01")
        # N-09: no recorded date renders honestly — the generation
        # date must NOT masquerade as a verification date.
        self.assertIn("(user-stated, unverified date)", text)
        self.assertNotIn("last verified 2026-01-01", text)
        # Non-list histogram scalars must not crash either (N-09).
        text = hypo_mod.build_hypothesis(
            {"hour_histogram": 5}, {"entries": []}, "2026-01-01")
        self.assertIn("hypothesis unavailable", text)

    def test_pause_refuses_sweep_main_h09(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "root"
            scan = Path(temp) / "scan"
            scan.mkdir()
            (root / "pause").parent.mkdir(parents=True, exist_ok=True)
            root.mkdir(parents=True, exist_ok=True)
            (root / "pause").touch()
            rc = sweep_mod.main(["--root", str(root), "--scan-root", str(scan)])
            self.assertEqual(rc, 2)
            self.assertFalse((root / "state" / "routine-digest.json").exists())


if __name__ == "__main__":
    unittest.main()
