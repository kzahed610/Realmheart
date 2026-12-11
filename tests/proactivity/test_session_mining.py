"""Slice 10: session-mining scope/ledger tests (fixture sqlite DB)."""

from __future__ import annotations

import importlib.util
import json
import sqlite3
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


scope = _load("session_mine_scope",
              REPO / "assets/proactivity/scripts/gate/session_mine_scope.py")

NOW = 1_700_000_000


def _make_db(path: Path) -> None:
    con = sqlite3.connect(path)
    con.execute("CREATE TABLE sessions (id TEXT PRIMARY KEY, title TEXT, "
                "ended_at INTEGER, message_count INTEGER)")
    con.execute("CREATE TABLE messages (id INTEGER PRIMARY KEY, session_id TEXT)")
    sessions = [
        ("s-recent", "Recent chat", NOW - 1000, 20),
        ("s-old", "Old chat", NOW - 40 * 86400, 20),          # outside 30d
        ("s-tiny", "Tiny", NOW - 1000, 3),                     # below min msgs
        ("s-running", "Running", None, 20),                    # not ended
        ("s-denied", "my keepass vault notes", NOW - 1000, 20),  # title denied
        ("s-second", "Second chat", NOW - 2000, 9),
    ]
    con.executemany("INSERT INTO sessions VALUES (?,?,?,?)", sessions)
    for sid, _t, _e, cnt in sessions:
        for i in range(max(cnt, 1)):
            con.execute("INSERT INTO messages (session_id) VALUES (?)", (sid,))
    con.commit()
    con.close()


class MiningScopeTests(unittest.TestCase):
    def _setup(self, root: Path, db: Path) -> None:
        (root / "state").mkdir(parents=True, exist_ok=True)
        (root / "config").mkdir(parents=True, exist_ok=True)
        (root / "config" / "schedules.yaml").write_text(
            "mining:\n  window_days: 30\n  per_pass_cap: 10\n", encoding="utf-8")
        (root / "config" / "denylist.yaml").write_text(
            "title_substrings:\n  - keepass\n", encoding="utf-8")
        _make_db(db)

    def test_eligibility_window_tiny_running_denied(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root, db = Path(temp) / "root", Path(temp) / "state.db"
            self._setup(root, db)
            r = scope.run_scope(root, db, simulate=True, now=lambda: NOW)
            ids = {e["session_id"] for e in r["eligible"]}
            self.assertEqual(ids, {"s-recent", "s-second"})
            # simulate purity: no ledger written
            self.assertFalse((root / "state" / "session-mining-ledger.json").exists())

    def test_mark_before_surface_and_changed_only(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root, db = Path(temp) / "root", Path(temp) / "state.db"
            self._setup(root, db)
            r1 = scope.run_scope(root, db, now=lambda: NOW)
            self.assertEqual(r1["marked"], 2)
            ledger = json.loads(
                (root / "state" / "session-mining-ledger.json").read_text())
            # M-29: scope marks "scoped"; reviewed is earned by --record.
            self.assertEqual(ledger["entries"]["s-recent"]["state"], "scoped")
            # Abandoned pass (no record): sessions re-offer next pass.
            r2 = scope.run_scope(root, db, now=lambda: NOW + 60)
            self.assertEqual({e["session_id"] for e in r2["eligible"]},
                             {"s-recent", "s-second"})
            rec = root / "rec.json"
            rec.write_text(json.dumps({"results": [
                {"session_id": "s-recent", "status": "ok", "candidates": []},
                {"session_id": "s-second", "status": "ok", "candidates": []},
            ]}), encoding="utf-8")
            scope.run_record(root, rec, now=lambda: NOW + 90)
            # Recorded + unchanged: no longer eligible.
            r3 = scope.run_scope(root, db, now=lambda: NOW + 120)
            self.assertEqual(r3["eligible"], [])
            # new message in s-recent -> changed -> eligible again
            con = sqlite3.connect(db)
            con.execute("INSERT INTO messages (session_id) VALUES ('s-recent')")
            con.commit()
            con.close()
            r4 = scope.run_scope(root, db, now=lambda: NOW + 180)
            self.assertEqual([e["session_id"] for e in r4["eligible"]], ["s-recent"])

    def test_record_validation_and_parking(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root, db = Path(temp) / "root", Path(temp) / "state.db"
            self._setup(root, db)
            scope.run_scope(root, db, now=lambda: NOW)
            rec = root / "rec.json"
            rec.write_text(json.dumps({"results": [
                {"session_id": "s-recent", "status": "ok", "candidates": [
                    {"type": "open_question", "title": "Decide X",
                     "why": "left hanging", "message_ref": "42"},
                    {"type": "dropped_thread", "title": "keepass thing",
                     "why": "x", "message_ref": "7"}]},
                {"session_id": "s-second", "status": "failed"},
                {"session_id": "ghost", "status": "ok", "candidates": []},
            ]}), encoding="utf-8")
            out = scope.run_record(root, rec, now=lambda: NOW + 10)
            self.assertEqual(out["action"], "recorded")
            self.assertEqual(out["applied"], 2)
            ledger = json.loads(
                (root / "state" / "session-mining-ledger.json").read_text())
            cands = ledger["entries"]["s-recent"]["candidates"]
            self.assertEqual(len(cands), 1)  # denied title dropped
            self.assertEqual(ledger["entries"]["s-second"]["state"], "review_failed")
            self.assertEqual(ledger["entries"]["s-second"]["attempts"], 1)
            # retry: failed session eligible again; second failure, third -> parked
            r = scope.run_scope(root, db, now=lambda: NOW + 20)
            self.assertEqual([e["session_id"] for e in r["eligible"]], ["s-second"])
            rec.write_text(json.dumps({"results": [
                {"session_id": "s-second", "status": "failed"}]}), encoding="utf-8")
            scope.run_record(root, rec, now=lambda: NOW + 30)
            r = scope.run_scope(root, db, now=lambda: NOW + 40)
            self.assertEqual([e["session_id"] for e in r["eligible"]], ["s-second"])
            scope.run_record(root, rec, now=lambda: NOW + 50)
            ledger = json.loads(
                (root / "state" / "session-mining-ledger.json").read_text())
            self.assertEqual(ledger["entries"]["s-second"]["state"], "parked")
            r = scope.run_scope(root, db, now=lambda: NOW + 60)
            self.assertEqual(r["eligible"], [])

    def test_leaf_guard_and_candidate_type_enum_m29(self) -> None:
        eligible = [{"session_id": "s1", "message_count": 9}]
        base = {"window_days": 30}
        # Merely naming a (possibly paid) leaf model authorizes nothing.
        wake = scope.render_wake("p1", eligible,
                                 {**base, "leaf_model": "some/paid-model"})
        self.assertIn("STOP and report", wake)
        # :free / local: leaves are trusted by name.
        wake = scope.render_wake("p1", eligible,
                                 {**base, "leaf_model": "some/model:free"})
        self.assertIn("free/local by name", wake)
        wake = scope.render_wake("p1", eligible,
                                 {**base, "leaf_model": "local:parakeet"})
        self.assertIn("free/local by name", wake)
        # Explicit paid override still works.
        wake = scope.render_wake(
            "p1", eligible,
            {**base, "leaf_model": "some/paid-model",
             "allow_paid_override": True})
        self.assertIn("paid override enabled", wake)

    def test_record_drops_unknown_candidate_type_m29(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root, db = Path(temp) / "root", Path(temp) / "state.db"
            self._setup(root, db)
            scope.run_scope(root, db, now=lambda: NOW)
            rec = root / "rec.json"
            rec.write_text(json.dumps({"results": [
                {"session_id": "s-recent", "status": "ok", "candidates": [
                    {"type": "bogus_type", "title": "Bad", "why": "x",
                     "message_ref": "1"},
                    {"type": "open_question", "title": "Good", "why": "y",
                     "message_ref": "2"}]},
            ]}), encoding="utf-8")
            out = scope.run_record(root, rec, now=lambda: NOW + 10)
            self.assertEqual(out["action"], "recorded")
            ledger = json.loads(
                (root / "state" / "session-mining-ledger.json").read_text())
            cands = ledger["entries"]["s-recent"]["candidates"]
            self.assertEqual([c["type"] for c in cands], ["open_question"])

    def test_bad_record_shape(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root, db = Path(temp) / "root", Path(temp) / "state.db"
            self._setup(root, db)
            rec = root / "rec.json"
            rec.write_text("not json", encoding="utf-8")
            out = scope.run_record(root, rec, now=lambda: NOW)
            self.assertEqual(out["action"], "record_invalid")

    def test_pause_refuses_real_pass_and_record_h09(self) -> None:
        # H-09: while paused, a real pass refuses (no selection marks)
        # and records are refused; simulate (read-only) still previews.
        with tempfile.TemporaryDirectory() as temp:
            root, db = Path(temp) / "root", Path(temp) / "state.db"
            self._setup(root, db)
            (root / "pause").touch()
            r = scope.run_scope(root, db, now=lambda: NOW)
            self.assertTrue(r.get("paused"))
            self.assertEqual(r["eligible"], [])
            self.assertFalse((root / "state" / "session-mining-ledger.json").exists())
            preview = scope.run_scope(root, db, simulate=True, now=lambda: NOW)
            self.assertEqual({e["session_id"] for e in preview["eligible"]},
                             {"s-recent", "s-second"})
            rec = Path(temp) / "rec.json"
            rec.write_text(json.dumps({"results": []}), encoding="utf-8")
            out = scope.run_record(root, rec, now=lambda: NOW)
            self.assertEqual(out["action"], "record_refused_paused")


if __name__ == "__main__":
    unittest.main()
