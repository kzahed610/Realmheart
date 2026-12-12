"""M-26 (§21B): preference log append/list + never-again promotion."""

from __future__ import annotations

import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
GATE = REPO / "assets/proactivity/scripts/gate"


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


prefs = _load("preferences", GATE / "preferences.py")
agenda = _load("agenda", GATE / "agenda.py")
hb = _load("heartbeat_check", GATE / "heartbeat_check.py")

NOW = 1_700_000_000


class PreferenceTests(unittest.TestCase):
    def test_append_list_roundtrip_and_header(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            r = prefs.append_preference(
                root, action_class="quiet-hours", user_response="override",
                inferred="prefers no cards after 23:00", confidence=0.9,
                source="heartbeat:live", run_id="run-1",
                now=lambda: NOW)
            self.assertTrue(r["recorded"])
            text = prefs.preferences_path(root).read_text(encoding="utf-8")
            self.assertIn("# Proactivity preferences", text)
            entries = prefs.list_preferences(root)
            self.assertEqual(len(entries), 1)
            self.assertEqual(entries[0]["action_class"], "quiet-hours")
            self.assertEqual(entries[0]["confidence"], 0.9)
            self.assertEqual(entries[0]["ts"], NOW)

    def test_pause_refuses_append(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "pause").touch()
            r = prefs.append_preference(root, action_class="x",
                                        now=lambda: NOW)
            self.assertFalse(r["recorded"])
            self.assertEqual(r["reason"], "paused")
            self.assertFalse(prefs.preferences_path(root).exists())

    def test_caps_and_confidence_clamp(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            r = prefs.append_preference(
                root, action_class="a" * 100, inferred="i" * 1000,
                confidence=float("nan"), now=lambda: NOW)
            self.assertTrue(r["recorded"])
            self.assertEqual(len(r["entry"]["action_class"]), 40)
            self.assertEqual(len(r["entry"]["inferred"]), 300)
            self.assertEqual(r["entry"]["confidence"], 0.0)
            r2 = prefs.append_preference(root, action_class="y",
                                         confidence=5.0, now=lambda: NOW)
            self.assertEqual(r2["entry"]["confidence"], 1.0)

    def test_empty_action_class_refused(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            r = prefs.append_preference(root, action_class="  ",
                                        now=lambda: NOW)
            self.assertFalse(r["recorded"])

    def test_never_again_promotes_to_preferences_m26(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            r = agenda.reject(root, "cron-route", "Noisy nightly thing", "",
                              "user-never-again", now=lambda: NOW)
            self.assertTrue(r["rejected"])
            rejected = json.loads(
                (root / "state" / "rejected.json").read_text(encoding="utf-8"))
            self.assertEqual(len(rejected), 1)
            entries = prefs.list_preferences(root)
            self.assertEqual(len(entries), 1)
            self.assertEqual(entries[0]["action_class"], "never-again")
            self.assertEqual(entries[0]["confidence"], 1.0)
            self.assertEqual(entries[0]["agenda_id"], r["id"])
            self.assertEqual(entries[0]["source"], "agenda:reject")

    def test_wake_template_carries_seeding_and_capture_m26(self) -> None:
        self.assertIn("§21A", hb.WAKE_TEMPLATE)
        self.assertIn("--horizon long", hb.WAKE_TEMPLATE)
        self.assertIn("up to 3 long-horizon", hb.WAKE_TEMPLATE)
        self.assertIn("§21B", hb.WAKE_TEMPLATE)
        self.assertIn("preferences.py append", hb.WAKE_TEMPLATE)

    def test_template_ships_seeded(self) -> None:
        tpl = REPO / "assets/proactivity/state/proactivity-preferences.md"
        self.assertTrue(tpl.is_file())
        self.assertIn("§21B", tpl.read_text(encoding="utf-8"))


if __name__ == "__main__":
    unittest.main()
