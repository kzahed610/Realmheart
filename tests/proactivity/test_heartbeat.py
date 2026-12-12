"""Slice 9: heartbeat checker timeline tests + plugin stamp test.

Deterministic synthetic timeline (no live runs): silent while
active, fires once per idle stretch on first-check/signal,
never twice for the same stretch, reschedule is one-shot.
"""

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


hb = _load("heartbeat_check", REPO / "assets/proactivity/scripts/gate/heartbeat_check.py")
plugin = _load("companion_plugin", REPO / "plugins/realmheart-companion/__init__.py")

T0 = 1_700_000_000


class FakeResp:
    status = 202
    def __enter__(self):
        return self
    def __exit__(self, *a):
        return False


class HeartbeatTests(unittest.TestCase):
    def _setup(self, root: Path) -> Path:
        (root / "state").mkdir(parents=True, exist_ok=True)
        (root / "config").mkdir(parents=True, exist_ok=True)
        (root / "config" / "schedules.yaml").write_text(
            "heartbeat:\n  enabled: true\n  every: 30m\n", encoding="utf-8")
        env = root / "companion.env"
        env.write_text("PROACTIVITY_WEBHOOK_SECRET=sekret\n", encoding="utf-8")
        return env

    def _stamp(self, root: Path, ts: int) -> None:
        (root / "state" / "activity-stamp.json").write_text(
            json.dumps({"ts": ts}), encoding="utf-8")

    def test_timeline_silent_then_fires_once_per_stretch(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            posts: list = []
            def opener(req, timeout=None):
                posts.append(req)
                return FakeResp()

            # 10 min idle: not due (30m default)
            r = hb.run_check(root, now=lambda: T0 + 600, env_file=env, opener=opener)
            self.assertEqual((r["action"], r["reason"]), ("silent", "not_due"))

            # 30 min idle: due; first check of stretch -> wake
            r = hb.run_check(root, now=lambda: T0 + 1800, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            self.assertEqual(r["wake"], "wake_posted")
            self.assertEqual(len(posts), 1)

            # same stretch, later: no new signal -> silent, no re-wake
            r = hb.run_check(root, now=lambda: T0 + 3600, env_file=env, opener=opener)
            self.assertEqual((r["action"], r["reason"]), ("silent", "no_signal"))
            self.assertEqual(len(posts), 1)

            # new pending item in same stretch -> signal fires again
            (root / "state" / "pending-approvals.json").write_text(
                json.dumps([{"id": "x", "title": "New thing"}]), encoding="utf-8")
            r = hb.run_check(root, now=lambda: T0 + 3900, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            self.assertEqual(len(posts), 2)

            # activity resumes, new idle stretch -> first-check fires
            self._stamp(root, T0 + 4000)
            r = hb.run_check(root, now=lambda: T0 + 4000 + 1800, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            self.assertEqual(len(posts), 3)

    def test_reschedule_one_shot(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            def opener(req, timeout=None):
                return FakeResp()
            r = hb.run_check(root, now=lambda: T0 + 1800, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            (root / "state" / "heartbeat-reschedule.json").write_text(
                json.dumps({"interval_s": 300, "ts": T0 + 1800}), encoding="utf-8")
            # 300s later (not 1800): due via reschedule consume
            r = hb.run_check(root, now=lambda: T0 + 2100, env_file=env, opener=opener)
            self.assertEqual(r.get("reschedule_consumed"), 300)
            # file consumed
            self.assertFalse((root / "state" / "heartbeat-reschedule.json").exists())

    def test_pause_and_budget_cap(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            (root / "pause").touch()
            r = hb.run_check(root, force=True, now=lambda: T0 + 9999, env_file=env)
            self.assertEqual((r["action"], r["reason"]), ("silent", "paused"))
            (root / "pause").unlink()
            import time as _t
            today = _t.strftime("%Y-%m-%d", _t.localtime(T0 + 9999))
            (root / "state" / "heartbeat-budget.json").write_text(
                json.dumps({"date": today, "wakes": 12}), encoding="utf-8")
            r = hb.run_check(root, force=True, now=lambda: T0 + 9999, env_file=env)
            self.assertEqual((r["action"], r["reason"]), ("silent", "budget_cap"))

    def test_simulate_writes_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            r = hb.run_check(root, simulate=True, force=True, now=lambda: T0 + 9999,
                             env_file=env)
            self.assertEqual(r["action"], "would_wake")
            self.assertFalse((root / "state" / "heartbeat-state.json").exists())

    def test_consult_signal_dedupes_by_id_set(self) -> None:
        # Round-46 MAJOR 2: same consult set must not re-signal.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            (root / "state" / "agenda.json").write_text(json.dumps([
                {"id": "c1", "status": "open", "safety": "consult", "title": "Ask about X"},
            ]), encoding="utf-8")
            def opener(req, timeout=None):
                return FakeResp()
            r = hb.run_check(root, now=lambda: T0 + 1800, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            # same consult set, later cycle: silent (no re-signal)
            r = hb.run_check(root, now=lambda: T0 + 3600, env_file=env, opener=opener)
            self.assertEqual((r["action"], r["reason"]), ("silent", "no_signal"))

    def test_checker_state_survives_collector_writes(self) -> None:
        # Round-46 MAJOR 1: collector owns heartbeat-state.json;
        # checker state lives in heartbeat-checker-state.json and
        # must not be clobbered by collector emits.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            def opener(req, timeout=None):
                return FakeResp()
            hb.run_check(root, now=lambda: T0 + 1800, env_file=env, opener=opener)
            checker_state = root / "state" / "heartbeat-checker-state.json"
            self.assertTrue(checker_state.is_file())
            before = checker_state.read_text()
            # simulate collector emit writing its own file
            (root / "state" / "heartbeat-state.json").write_text(
                json.dumps({"mode": "dormant", "last_seen": T0 + 1900}), encoding="utf-8")
            self.assertEqual(checker_state.read_text(), before)
            # once-per-stretch still holds after collector writes
            r = hb.run_check(root, now=lambda: T0 + 4000, env_file=env, opener=opener)
            self.assertEqual((r["action"], r["reason"]), ("silent", "no_signal"))

    def test_no_stamp_no_due_despite_collector_ts_l26(self) -> None:
        # L-26: collector ts is window activity, never the due anchor.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            (root / "state" / "context.json").write_text(
                json.dumps({"ts": T0}), encoding="utf-8")
            (root / "state" / "pending-approvals.json").write_text(
                json.dumps([{"id": "x", "title": "Thing"}]), encoding="utf-8")
            def opener(req, timeout=None):
                raise AssertionError("must not wake without a stamp")
            r = hb.run_check(root, now=lambda: T0 + 99999, env_file=env,
                             opener=opener)
            self.assertEqual((r["action"], r["reason"]),
                             ("silent", "no_activity_reference"))
            self.assertEqual(r["activity_source"], "none")

    def test_reschedule_survives_disabled_and_not_due_l26(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            resched = root / "state" / "heartbeat-reschedule.json"
            resched.write_text(json.dumps({"interval_s": 300, "ts": T0}),
                               encoding="utf-8")
            def opener(req, timeout=None):
                return FakeResp()
            # not due (100s idle < 300s reschedule interval): kept
            r = hb.run_check(root, now=lambda: T0 + 100, env_file=env,
                             opener=opener)
            self.assertEqual(r["reason"], "not_due")
            self.assertNotIn("reschedule_consumed", r)
            self.assertTrue(resched.exists())
            # disabled: kept
            (root / "config" / "schedules.yaml").write_text(
                "heartbeat:\n  enabled: false\n  every: 30m\n",
                encoding="utf-8")
            r = hb.run_check(root, now=lambda: T0 + 300, env_file=env,
                             opener=opener)
            self.assertEqual(r["reason"], "disabled")
            self.assertTrue(resched.exists())
            # enabled + due: fires first-check and consumes once
            (root / "config" / "schedules.yaml").write_text(
                "heartbeat:\n  enabled: true\n  every: 30m\n",
                encoding="utf-8")
            r = hb.run_check(root, now=lambda: T0 + 300, env_file=env,
                             opener=opener)
            self.assertEqual(r["action"], "fired")
            self.assertEqual(r.get("reschedule_consumed"), 300)
            self.assertFalse(resched.exists())

    def test_failed_wake_releases_budget_l26(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            def opener(req, timeout=None):
                raise ConnectionError("gateway down")
            r = hb.run_check(root, now=lambda: T0 + 1800, env_file=env,
                             opener=opener)
            self.assertEqual(r["action"], "fired")
            self.assertNotEqual(r["wake"], "wake_posted")
            budget = json.loads(
                (root / "state" / "heartbeat-budget.json").read_text())
            self.assertEqual(budget.get("wakes", 0), 0)

    def test_audit_loss_is_visible_l26(self) -> None:
        import contextlib
        import io
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            (root / "pause").touch()
            # audit.jsonl as a directory: the append must fail loudly.
            (root / "logs" / "audit.jsonl").mkdir(parents=True)
            err = io.StringIO()
            with contextlib.redirect_stderr(err):
                r = hb.run_check(root, now=lambda: T0, env_file=env)
            self.assertEqual(r["reason"], "paused")
            self.assertIn("audit append failed", err.getvalue())

    def test_plugin_stamp_hook(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            fake_cfg = Path(temp) / "cfg"
            with mock.patch.dict(os.environ, {"XDG_CONFIG_HOME": str(fake_cfg)}):
                plugin._stamp_activity()
            stamp = fake_cfg / "realmheart" / "proactivity" / "state" / "activity-stamp.json"
            self.assertTrue(stamp.is_file())
            data = json.loads(stamp.read_text())
            self.assertIn("ts", data)


if __name__ == "__main__":
    unittest.main()
