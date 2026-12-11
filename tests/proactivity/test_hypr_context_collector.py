"""Slice 2: Hyprland context collector replay tests (deterministic).

Drives the shipped collector script with fixture event lines in a
temp runtime root. No socket, no compositor, no live system.
"""

from __future__ import annotations

import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "assets" / "proactivity" / "scripts" / "hooks" / "hypr_context_collector.py"

spec = importlib.util.spec_from_file_location("hypr_context_collector", SCRIPT)
collector_mod = importlib.util.module_from_spec(spec)
spec.loader.exec_module(collector_mod)


class CollectorTests(unittest.TestCase):
    def _collector(self, root: Path, titles: bool = False) -> collector_mod.Collector:
        return collector_mod.Collector(root, titles, now=lambda: 1_700_000_000)

    def _read(self, root: Path, rel: str):
        return json.loads((root / rel).read_text(encoding="utf-8"))

    def _observations(self, root: Path) -> list[dict]:
        path = root / "state" / "observations.jsonl"
        if not path.is_file():
            return []
        return [json.loads(l) for l in path.read_text(encoding="utf-8").splitlines() if l.strip()]

    def test_focus_workspace_lifecycle(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            c = self._collector(root)
            c.feed_hyprland("workspace>>2")
            c.feed_hyprland("openwindow>>0xaaa,2,firefox,Tab One")
            c.feed_hyprland("activewindowv2>>0xaaa,firefox")
            snap = self._read(root, "state/context.json")
            self.assertEqual(snap["workspace"], "2")
            self.assertEqual(snap["focused"]["class"], "firefox")
            self.assertEqual(snap["focused"]["address"], "aaa")  # 0x-normalized
            self.assertEqual(len(snap["windows"]), 1)
            heart = self._read(root, "state/heartbeat-state.json")
            self.assertEqual(heart["last_seen"], 1_700_000_000)
            events = [o["event"] for o in self._observations(root)]
            self.assertIn("workspace", events)
            self.assertIn("openwindow", events)

            c.feed_hyprland("closewindow>>0xaaa")
            snap = self._read(root, "state/context.json")
            self.assertEqual(snap["windows"], [])
            self.assertIsNone(snap["focused"])

    def test_pause_stops_persistence_h09(self) -> None:
        # H-09: while the pause sentinel exists the collector must not
        # persist anything (no observations/context/heartbeat writes).
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "pause").touch()
            c = self._collector(root)
            c.feed_hyprland("workspace>>2")
            c.feed_hyprland("openwindow>>0xaaa,2,firefox,Tab One")
            c.emit({"event": "prime"})
            self.assertFalse((root / "state" / "observations.jsonl").exists())
            self.assertFalse((root / "state" / "context.json").exists())
            self.assertFalse((root / "state" / "heartbeat-state.json").exists())
            # Unpausing resumes persistence (in-memory state was kept).
            (root / "pause").unlink()
            c.emit({"event": "prime"})
            self.assertTrue((root / "state" / "context.json").exists())

    def test_fullscreen_event_drives_quiet_snapshot_h01(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            c = self._collector(root)
            c.feed_hyprland("openwindow>>0xaaa,2,steam_app_570,Game")
            c.feed_hyprland("activewindowv2>>0xaaa,steam_app_570")
            c.feed_hyprland("fullscreen>>1")
            snap = self._read(root, "state/context.json")
            self.assertEqual(snap["quiet"], {"active": True, "reason": "game"})
            self.assertTrue(snap["focused"]["fullscreen"])
            c.feed_hyprland("fullscreen>>0")
            snap = self._read(root, "state/context.json")
            self.assertEqual(snap["quiet"], {"active": False, "reason": None})

    def test_titles_off_by_default(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            c = self._collector(root, titles=False)
            c.feed_hyprland("openwindow>>0xbbb,1,code,secret-notes.txt")
            c.feed_hyprland("activetitlev2>>0xbbb,new title")
            snap = self._read(root, "state/context.json")
            self.assertIsNone(snap["windows"][0]["title"])

    def test_titles_on_when_config_enables(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "config").mkdir(parents=True)
            (root / "config" / "privacy.yaml").write_text(
                "collect:\n  window_titles: true\n", encoding="utf-8"
            )
            self.assertTrue(collector_mod.titles_enabled(root))
            c = self._collector(root, titles=True)
            c.feed_hyprland("openwindow>>0xbbb,1,code,file.py")
            c.feed_hyprland("activetitlev2>>0xbbb,file.py - editor")
            snap = self._read(root, "state/context.json")
            self.assertEqual(snap["windows"][0]["title"], "file.py - editor")

    def test_prime_seeds_snapshot(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            c = self._collector(root)
            # hyprctl addresses are 0x-prefixed; collector normalizes
            c.prime("4", [
                {"address": "0xaaa", "class": "firefox",
                 "workspace": {"name": "4"}, "title": "Tab"},
                {"address": "0xbbb", "class": "code",
                 "workspace": {"name": "2"}, "title": "file.py"},
            ], focused_address="0xaaa")
            c.emit({"event": "prime"})
            snap = self._read(root, "state/context.json")
            self.assertEqual(snap["workspace"], "4")
            self.assertEqual(snap["focused"]["class"], "firefox")
            self.assertEqual(len(snap["windows"]), 2)
            self.assertIsNone(snap["windows"][0]["title"])
            self.assertEqual(snap["focused"]["address"], "aaa")  # normalized
            # socket2-style bare address updates the SAME record
            c.feed_hyprland("activewindowv2>>aaa,firefox")
            c.emit({"event": "probe"})
            snap = self._read(root, "state/context.json")
            self.assertEqual(len(snap["windows"]), 2)
            self.assertEqual(snap["focused"]["class"], "firefox")

    def test_focus_dedupe(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            c = self._collector(root)
            c.feed_hyprland("activewindowv2>>0x1,firefox")
            before = len(self._observations(root))
            self.assertFalse(c.feed_hyprland("activewindowv2>>0x1,firefox"))
            self.assertEqual(len(self._observations(root)), before)

    def test_activewindow_v1_never_corrupts_focus(self) -> None:
        # Round-31 regression: v1 is CLASS,TITLE (no address).
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            c = self._collector(root)
            c.prime("4", [{"address": "0xaaa", "class": "firefox",
                           "workspace": {"name": "4"}, "title": "T"}],
                    focused_address="0xaaa")
            c.emit({"event": "prime"})
            c.feed_hyprland("activewindow>>firefox,Some Page Title")
            self.assertEqual(c.focused_address, "aaa")
            self.assertEqual(len(c.windows), 1)  # no phantom "firefox" window
            snap = self._read(root, "state/context.json")
            self.assertEqual(snap["focused"]["class"], "firefox")
            self.assertIsNone(snap["focused"]["title"])  # titles off

    def test_activewindowv2_bare_address(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            c = self._collector(root)
            c.prime("1", [{"address": "0xbbb", "class": "code",
                           "workspace": {"name": "1"}, "title": "x"}],
                    focused_address="0xbbb")
            c.feed_hyprland("activewindowv2>>ccc")
            self.assertEqual(c.focused_address, "ccc")
            self.assertIn("ccc", c.windows)
            # class-bearing variant still tolerated
            c.feed_hyprland("activewindowv2>>ddd,foot")
            self.assertEqual(c.windows["ddd"]["class"], "foot")
            # closewindow clears focus
            c.feed_hyprland("closewindow>>ddd")
            self.assertIsNone(c.focused_address)

    def test_moveworkspacev2_normalizes_address(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            c = self._collector(root)
            c.prime("1", [{"address": "0xaaa", "class": "firefox",
                           "workspace": {"name": "1"}, "title": "T"}])
            c.feed_hyprland("moveworkspacev2>>3,0xaaa")
            self.assertEqual(c.windows["aaa"]["workspace"], "3")

    def test_denied_class_anonymized_everywhere(self) -> None:
        # Slice 5 canary: a denied app's real name must never reach
        # context.json or observations; only "[denied]" survives.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "config").mkdir(parents=True)
            (root / "config" / "denylist.yaml").write_text(
                "deny_classes:\n  - \"secretbank\"\n", encoding="utf-8")
            c = self._collector(root, titles=True)
            c.feed_hyprland("openwindow>>0x5,1,secretbank,My Vault Account")
            c.feed_hyprland("activewindowv2>>5")
            ctx_text = (root / "state" / "context.json").read_text(encoding="utf-8")
            obs_text = (root / "state" / "observations.jsonl").read_text(encoding="utf-8")
            self.assertNotIn("secretbank", ctx_text)
            self.assertNotIn("secretbank", obs_text)
            self.assertNotIn("My Vault Account", ctx_text)
            snap = json.loads(ctx_text)
            self.assertEqual(snap["windows"][0]["class"], "[denied]")
            self.assertIsNone(snap["windows"][0]["title"])

    def test_builtin_vault_class_denied_without_config(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            c = self._collector(root)
            c.feed_hyprland("openwindow>>0x9,1,KeePassXC,Passwords")
            snap = self._read(root, "state/context.json")
            self.assertEqual(snap["windows"][0]["class"], "[denied]")

    def test_denied_title_substring_withheld(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "config").mkdir(parents=True)
            (root / "config" / "denylist.yaml").write_text(
                "deny_title_substrings:\n  - \"salary\"\n", encoding="utf-8")
            c = self._collector(root, titles=True)
            c.feed_hyprland("openwindow>>0x7,1,firefox,my salary slip")
            snap = self._read(root, "state/context.json")
            self.assertEqual(snap["windows"][0]["class"], "firefox")
            self.assertIsNone(snap["windows"][0]["title"])

    def test_title_events_never_releak_into_denied(self) -> None:
        # Round-37 MAJOR regression: activetitlev2 / activewindow v1
        # must not write titles into an anonymized [denied] record.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "config").mkdir(parents=True)
            (root / "config" / "denylist.yaml").write_text(
                "deny_classes:\n  - \"secretbank\"\n", encoding="utf-8")
            c = self._collector(root, titles=True)
            c.feed_hyprland("openwindow>>0x5,1,secretbank,Vault Opens")
            c.feed_hyprland("activewindowv2>>5")
            c.feed_hyprland("activetitlev2>>5,Super Secret Account Title")
            c.feed_hyprland("activewindow>>secretbank,Another Secret Title")
            ctx_text = (root / "state" / "context.json").read_text(encoding="utf-8")
            obs_text = (root / "state" / "observations.jsonl").read_text(encoding="utf-8")
            self.assertNotIn("Super Secret", ctx_text)
            self.assertNotIn("Another Secret", ctx_text)
            self.assertNotIn("Secret", obs_text.replace("[denied]", ""))
            snap = json.loads(ctx_text)
            self.assertEqual(snap["windows"][0]["class"], "[denied]")
            self.assertIsNone(snap["windows"][0]["title"])

    def test_pinentry_prefix_denied_builtin(self) -> None:
        # Round-37 MINOR fold-in: pinentry* credential prompts.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            c = self._collector(root)
            c.feed_hyprland("openwindow>>0xa,1,pinentry-qt,Password:")
            snap = self._read(root, "state/context.json")
            self.assertEqual(snap["windows"][0]["class"], "[denied]")

    def test_login1_sleep_wake_lines(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            c = self._collector(root)
            self.assertFalse(c.feed_login1("member=PrepareForSleep"))
            self.assertTrue(c.feed_login1("boolean true"))
            self.assertTrue(c.feed_login1("boolean false"))
            events = [o["event"] for o in self._observations(root)]
            self.assertEqual(events, ["sleep_start", "sleep_end"])

    def test_observations_rotation(self) -> None:
        original = collector_mod.MAX_OBSERVATIONS_BYTES
        collector_mod.MAX_OBSERVATIONS_BYTES = 64
        try:
            with tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                c = self._collector(root)
                c.feed_hyprland("workspace>>1")
                c.feed_hyprland("workspace>>2")
                c.feed_hyprland("workspace>>3")
                backup = root / "state" / "observations.jsonl.1"
                self.assertTrue(backup.is_file())
                self.assertEqual(len(self._observations(root)), 1)
        finally:
            collector_mod.MAX_OBSERVATIONS_BYTES = original

    def test_workspace_dedupe(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            c = self._collector(root)
            self.assertTrue(c.feed_hyprland("workspace>>5"))
            self.assertFalse(c.feed_hyprland("workspace>>5"))
            self.assertEqual(len(self._observations(root)), 1)


if __name__ == "__main__":
    unittest.main()
