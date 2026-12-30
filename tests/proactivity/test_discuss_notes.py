"""Discuss-notes store tests (2026-12-30 heartbeat mining direction)."""

from __future__ import annotations

import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
SCRIPT = REPO / "assets/proactivity/scripts/gate/discuss_notes.py"
spec = importlib.util.spec_from_file_location("discuss_notes", SCRIPT)
dn = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dn)

NOW = 1_700_000_000


class DiscussNotesTests(unittest.TestCase):
    def test_append_and_list(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            r = dn.append_note(root, "Ask about the trip photos",
                               why="user mentioned them twice",
                               source="session:abc123", now=lambda: NOW)
            self.assertTrue(r["recorded"])
            notes = dn.list_notes(root)
            self.assertEqual(len(notes), 1)
            self.assertEqual(notes[0]["title"], "Ask about the trip photos")
            self.assertEqual(notes[0]["source"], "session:abc123")
            self.assertEqual(notes[0]["ts"], NOW)

    def test_duplicate_title_refused(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            self.assertTrue(dn.append_note(root, "Same note")["recorded"])
            r = dn.append_note(root, "same   NOTE")
            self.assertFalse(r["recorded"])
            self.assertEqual(r["reason"], "duplicate")
            self.assertEqual(len(dn.list_notes(root)), 1)

    def test_pause_refuses_and_denylist_drops(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "config").mkdir(parents=True, exist_ok=True)
            (root / "config" / "denylist.yaml").write_text(
                "title_substrings:\n  - banking\n", encoding="utf-8")
            r = dn.append_note(root, "Banking password reset thread")
            self.assertEqual((r["recorded"], r["reason"]), (False, "denylisted_title"))
            (root / "pause").touch()
            r = dn.append_note(root, "Anything at all")
            self.assertEqual((r["recorded"], r["reason"]), (False, "paused"))
            self.assertEqual(dn.list_notes(root), [])

    def test_empty_title_and_corrupt_lines(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            self.assertEqual(dn.append_note(root, "  ")["reason"], "title_required")
            self.assertTrue(dn.append_note(root, "Real note")["recorded"])
            path = dn.notes_path(root)
            with path.open("a", encoding="utf-8") as fh:
                fh.write("\xff broken\n")
                fh.write(json.dumps({"ts": 1, "title": "Second"}) + "\n")
            notes = dn.list_notes(root)
            self.assertEqual([n["title"] for n in notes], ["Real note", "Second"])


if __name__ == "__main__":
    unittest.main()
