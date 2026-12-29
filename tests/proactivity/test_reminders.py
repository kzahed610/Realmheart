"""Slice 11: reminders checker + plugin tool tests (fake clock/gate)."""

from __future__ import annotations

import importlib.util
import json
import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO = Path(__file__).resolve().parents[2]


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


import sys
sys.path.insert(0, str(REPO / "assets/proactivity/scripts/gate"))
rc = _load("reminder_check", REPO / "assets/proactivity/scripts/gate/reminder_check.py")
plugin = _load("companion_plugin", REPO / "plugins/realmheart-companion/__init__.py")

T0 = 1_700_000_000
DUE = T0 + 3600


class FakeGate:
    def __init__(self, verdicts=None):
        self.payloads: list[dict] = []
        self.verdicts = verdicts or []

    def __call__(self, payload, root, simulate=False):
        self.payloads.append(payload)
        if self.verdicts:
            v, r = self.verdicts.pop(0)
            return {"verdict": v, "reason": r}
        return {"verdict": "PASS", "reason": "rules-pass"}


def _rem(rid="rem-1", due=DUE, **kw):
    base = {"id": rid, "title": "Call mentor", "body": "", "due_ts": due,
            "pre_minutes": 0, "check_after_minutes": 15,
            "completion": None, "source": "manual", "created_ts": T0}
    base.update(kw)
    return base


class CheckerTests(unittest.TestCase):
    def _root_with(self, root: Path, reminders: list) -> None:
        (root / "state").mkdir(parents=True, exist_ok=True)
        (root / "state" / "reminders.json").write_text(
            json.dumps(reminders), encoding="utf-8")

    def test_pre_and_main_fire_once_each(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            self._root_with(root, [_rem(pre_minutes=15)])
            gate = FakeGate()
            r = rc.run_check(root, now=lambda: T0, gate_process=gate)
            self.assertEqual(r["actions"], [])
            r = rc.run_check(root, now=lambda: DUE - 900, gate_process=gate)
            self.assertEqual([a["action"] for a in r["actions"]], ["pre_fire"])
            r = rc.run_check(root, now=lambda: DUE - 600, gate_process=gate)
            self.assertEqual(r["actions"], [])  # pre fires once
            r = rc.run_check(root, now=lambda: DUE, gate_process=gate)
            self.assertEqual([a["action"] for a in r["actions"]], ["fire"])
            r = rc.run_check(root, now=lambda: DUE + 60, gate_process=gate)
            self.assertEqual(r["actions"], [])  # main fires once
            keys = [p["dedupe_key"] for p in gate.payloads]
            self.assertEqual(keys, [f"reminder:rem-1:pre:{DUE}", f"reminder:rem-1:{DUE}"])
            # Due fire pops the widget (urgent); pre-due is a gentle card.
            self.assertEqual(gate.payloads[0]["urgency"], "normal")
            self.assertEqual(gate.payloads[1]["urgency"], "urgent")
            # post-check: no signal defined -> unverifiable, consumed
            r = rc.run_check(root, now=lambda: DUE + 900, gate_process=gate)
            self.assertEqual(r["actions"][0]["outcome"], "unverifiable")
            store = json.loads((root / "state" / "reminders.json").read_text())
            self.assertEqual(store, [])

    def test_file_mtime_done_vs_absent_nudge(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            watched = Path(temp) / "watched.txt"
            watched.write_text("x", encoding="utf-8")
            os.utime(watched, (T0, T0))  # touched before due
            self._root_with(root, [_rem(
                completion={"type": "file_mtime", "value": str(watched)})])
            gate = FakeGate()
            rc.run_check(root, now=lambda: DUE, gate_process=gate)
            r = rc.run_check(root, now=lambda: DUE + 900, gate_process=gate)
            self.assertEqual(r["actions"][0]["outcome"], "absent")
            nudges = [p for p in gate.payloads if ":nudge:" in p.get("dedupe_key", "")]
            self.assertEqual(len(nudges), 1)

            # done case: mtime moved after due
            self._root_with(root, [_rem("rem-2", completion={
                "type": "file_mtime", "value": str(watched)})])
            os.utime(watched, (DUE + 60, DUE + 60))
            gate2 = FakeGate()
            rc.run_check(root, now=lambda: DUE, gate_process=gate2)
            r = rc.run_check(root, now=lambda: DUE + 900, gate_process=gate2)
            self.assertEqual(r["actions"][0]["outcome"], "done")
            nudges2 = [p for p in gate2.payloads if ":nudge:" in p.get("dedupe_key", "")]
            self.assertEqual(nudges2, [])

    def test_paused_keeps_pending(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            self._root_with(root, [_rem()])
            gate = FakeGate(verdicts=[("SILENT", "paused")])
            r = rc.run_check(root, now=lambda: DUE, gate_process=gate)
            self.assertEqual(r["actions"][0]["verdict"], "SILENT:paused")
            store = json.loads((root / "state" / "reminders.json").read_text())
            self.assertEqual(len(store), 1)
            self.assertNotIn("fired_ts", store[0])
            # next pass (unpaused): fires for real
            r = rc.run_check(root, now=lambda: DUE + 60, gate_process=gate)
            self.assertEqual(len(json.loads(
                (root / "state" / "reminders.json").read_text())), 1)

    def test_app_focused_ambiguous_without_observations(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            self._root_with(root, [_rem(completion={
                "type": "app_focused", "value": "kitty"})])
            gate = FakeGate()
            rc.run_check(root, now=lambda: DUE, gate_process=gate)
            r = rc.run_check(root, now=lambda: DUE + 900, gate_process=gate)
            self.assertEqual(r["actions"][0]["outcome"], "ambiguous")
            nudges = [p for p in gate.payloads if ":nudge:" in p.get("dedupe_key", "")]
            self.assertEqual(nudges, [])

    def test_paused_postcheck_retains_reminder(self) -> None:
        # HCW-025: nudge into a paused gate must not consume.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            watched = Path(temp) / "watched.txt"
            watched.write_text("x", encoding="utf-8")
            os.utime(watched, (T0, T0))
            self._root_with(root, [_rem(completion={
                "type": "file_mtime", "value": str(watched)})])
            gate = FakeGate()
            rc.run_check(root, now=lambda: DUE, gate_process=gate)
            gate.verdicts = [("SILENT", "paused")]
            r = rc.run_check(root, now=lambda: DUE + 900, gate_process=gate)
            self.assertEqual(r["actions"][0]["outcome"], "absent")
            store = json.loads((root / "state" / "reminders.json").read_text())
            self.assertEqual(len(store), 1)  # retained for retry
            outcomes = (root / "state" / "reminder-outcomes.jsonl")
            self.assertFalse(outcomes.exists())  # nothing logged yet
            # unpaused retry: nudge fires, reminder consumed, outcome logged
            r = rc.run_check(root, now=lambda: DUE + 960, gate_process=gate)
            self.assertEqual(r["actions"][0]["outcome"], "absent")
            store = json.loads((root / "state" / "reminders.json").read_text())
            self.assertEqual(store, [])

    def test_simulate_writes_no_store(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            self._root_with(root, [_rem()])
            gate = FakeGate()
            r = rc.run_check(root, simulate=True, now=lambda: DUE, gate_process=gate)
            self.assertEqual(r["actions"][0]["action"], "fire")
            store = json.loads((root / "state" / "reminders.json").read_text())
            self.assertNotIn("fired_ts", store[0])


class PluginToolTests(unittest.TestCase):
    def test_add_and_delete(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            cfg_home = Path(temp) / "cfg"
            with mock.patch.dict(os.environ, {"XDG_CONFIG_HOME": str(cfg_home)}):
                out = plugin._reminder_add({
                    "title": "Standup", "due": "2026-12-11T08:00:00",
                    "pre_minutes": 10,
                    "completion_type": "app_focused",
                    "completion_value": "kitty"})
                self.assertTrue(out.startswith("reminder added: rem-"), out)
                rid = out.split()[2]
                store_path = (cfg_home / "realmheart" / "proactivity"
                              / "state" / "reminders.json")
                store = json.loads(store_path.read_text())
                self.assertEqual(store[0]["id"], rid)
                self.assertEqual(store[0]["completion"],
                                 {"type": "app_focused", "value": "kitty"})
                self.assertTrue(plugin._reminder_delete({"id": rid}).startswith("reminder deleted"))
                self.assertIn("no such reminder",
                              plugin._reminder_delete({"id": rid}))
                self.assertIn("Error", plugin._reminder_add({"title": "x"}))


if __name__ == "__main__":
    unittest.main()
