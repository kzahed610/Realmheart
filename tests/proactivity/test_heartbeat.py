"""Slice 9: heartbeat checker timeline tests + plugin stamp test.

Deterministic synthetic timeline (no live runs): silent while
active, fires on first check/new signals, then on a true
30-minute idle rhythm while the stretch continues; reschedule
is one-shot.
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

            # same stretch, 15m after the wake: rhythm not yet due and
            # no new signal -> silent (periodic needs a full interval)
            r = hb.run_check(root, now=lambda: T0 + 2700, env_file=env, opener=opener)
            self.assertEqual((r["action"], r["reason"]), ("silent", "no_signal"))
            self.assertEqual(len(posts), 1)

            # new pending item in same stretch -> signal fires again
            (root / "state" / "pending-approvals.json").write_text(
                json.dumps([{"id": "x", "title": "New thing"}]), encoding="utf-8")
            r = hb.run_check(root, now=lambda: T0 + 3000, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            self.assertEqual(len(posts), 2)

            # activity resumes, new idle stretch -> first-check fires
            self._stamp(root, T0 + 4000)
            r = hb.run_check(root, now=lambda: T0 + 4000 + 1800, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            self.assertEqual(len(posts), 3)

    def test_periodic_idle_rhythm_fires_each_interval(self) -> None:
        # Owner direction 2026-12-30: while Hermes stays idle, a wake
        # is due once per interval after the last wake even with no
        # new signal; the shipped-config cap (48) covers a full day.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            (root / "config" / "schedules.yaml").write_text(
                "heartbeat:\n  enabled: true\n  every: 30m\n"
                "  max_wakes_per_day: 48\n", encoding="utf-8")
            self._stamp(root, T0)
            posts: list = []
            def opener(req, timeout=None):
                posts.append(req)
                return FakeResp()
            r = hb.run_check(root, now=lambda: T0 + 1800, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            self.assertFalse(r["periodic"])
            # 15m after the wake: rhythm slot not reached -> silent
            r = hb.run_check(root, now=lambda: T0 + 2700, env_file=env, opener=opener)
            self.assertEqual((r["action"], r["reason"]), ("silent", "no_signal"))
            # 30m after the wake, still idle: periodic rhythm fires
            r = hb.run_check(root, now=lambda: T0 + 3600, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            self.assertTrue(r["periodic"])
            self.assertTrue(any("periodic idle check" in s for s in r["signals"]))
            self.assertEqual(len(posts), 2)
            # next slot fires again; activity resets the rhythm anchor
            r = hb.run_check(root, now=lambda: T0 + 5400, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            self.assertTrue(r["periodic"])
            self._stamp(root, T0 + 5500)
            r = hb.run_check(root, now=lambda: T0 + 5500 + 900, env_file=env, opener=opener)
            self.assertEqual((r["action"], r["reason"]), ("silent", "not_due"))

    def _mining_db(self, root: Path) -> Path:
        import sqlite3
        db = root / "state.db"
        con = sqlite3.connect(db)
        con.execute("CREATE TABLE sessions (id TEXT, title TEXT, "
                    "ended_at INTEGER, message_count INTEGER)")
        con.execute("CREATE TABLE messages (id INTEGER, session_id TEXT)")
        con.executemany(
            "INSERT INTO sessions VALUES (?, ?, ?, ?)",
            [("sess-new", "Trip planning", T0 + 100, 12),
             ("sess-denied", "Banking secrets", None, 9),
             ("sess-tiny", "Two messages only", None, 2)])
        con.executemany(
            "INSERT INTO messages VALUES (?, ?)",
            [(100, "sess-new"), (101, "sess-new"), (102, "sess-new"),
             (200, "sess-denied"), (201, "sess-denied"),
             (300, "sess-tiny"), (301, "sess-tiny")])
        con.commit()
        con.close()
        return db

    def test_recent_session_mining_signal_and_marker(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            (root / "config" / "denylist.yaml").write_text(
                "title_substrings:\n  - banking\n", encoding="utf-8")
            db = self._mining_db(root)
            self._stamp(root, T0)
            bodies: list = []
            def opener(req, timeout=None):
                bodies.append(req.data.decode("utf-8"))
                return FakeResp()
            r = hb.run_check(root, now=lambda: T0 + 1800, env_file=env,
                             opener=opener, db_path=db)
            self.assertEqual(r["action"], "fired")
            self.assertEqual(r["mining_sessions"], ["sess-new"])
            self.assertTrue(any("recent session" in s for s in r["signals"]))
            instruction = json.loads(bodies[0])["instruction"]
            self.assertIn("sess-new", instruction)
            self.assertIn("discuss_notes.py", instruction)
            self.assertNotIn("Banking secrets", instruction)
            # marker advanced on the posted wake: same scope, no re-signal
            r = hb.run_check(root, now=lambda: T0 + 2700, env_file=env,
                             opener=opener, db_path=db)
            self.assertEqual((r["action"], r["reason"]), ("silent", "no_signal"))
            self.assertEqual(r["mining_sessions"], [])
            # a newer message in that session re-signals
            import sqlite3
            con = sqlite3.connect(db)
            con.execute("INSERT INTO messages VALUES (103, 'sess-new')")
            con.execute("UPDATE sessions SET message_count = 13 "
                        "WHERE id = 'sess-new'")
            con.commit()
            con.close()
            r = hb.run_check(root, now=lambda: T0 + 3000, env_file=env,
                             opener=opener, db_path=db)
            self.assertEqual(r["action"], "fired")
            self.assertEqual(r["mining_sessions"], ["sess-new"])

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

    def test_reschedule_without_ts_accepted_via_mtime_n01(self) -> None:
        # Template-conforming file (interval only, no ts): freshness
        # falls back to file mtime (>= last_fired), so it must pend.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            def opener(req, timeout=None):
                return FakeResp()
            r = hb.run_check(root, now=lambda: T0 + 1800, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")
            (root / "state" / "heartbeat-reschedule.json").write_text(
                json.dumps({"interval_s": 300}), encoding="utf-8")
            r = hb.run_check(root, now=lambda: T0 + 2100, env_file=env, opener=opener)
            self.assertEqual(r.get("reschedule_consumed"), 300)

    def test_quiet_hours_windows_suppress(self) -> None:
        import time as _t
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            (root / "config" / "schedules.yaml").write_text(
                "heartbeat:\n  enabled: true\n  every: 30m\n"
                "  windows:\n    - \"23:00-07:00\"\n", encoding="utf-8")
            night = int(_t.mktime((2023, 11, 15, 3, 0, 0, 0, 0, -1)))
            midday = int(_t.mktime((2023, 11, 15, 12, 0, 0, 0, 0, -1)))
            self.assertTrue(hb._quiet_hours_active(root, night))
            self.assertFalse(hb._quiet_hours_active(root, midday))
            self._stamp(root, night - 7200)
            r = hb.run_check(root, force=True, now=lambda: night,
                             env_file=env)
            self.assertEqual((r["action"], r["reason"]), ("silent", "quiet_hours"))

    def test_quiet_suppresses_wake_n03(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            posts: list = []
            def opener(req, timeout=None):
                posts.append(req)
                return FakeResp()
            (root / "state" / "context.json").write_text(
                json.dumps({"quiet": {"active": True}}), encoding="utf-8")
            (root / "state" / "heartbeat-reschedule.json").write_text(
                json.dumps({"interval_s": 300}), encoding="utf-8")
            r = hb.run_check(root, force=True, now=lambda: T0 + 9999,
                             env_file=env, opener=opener)
            self.assertEqual((r["action"], r["reason"]), ("silent", "quiet"))
            self.assertEqual(posts, [])
            # reschedule not consumed while quiet
            self.assertTrue((root / "state" / "heartbeat-reschedule.json").exists())

    def test_invalid_utf8_logs_tolerated_n05(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            (root / "state" / "observations.jsonl").write_bytes(
                b"\xff\xfe not utf8\n" + json.dumps(
                    {"ts": T0 + 100, "focused_class": "kitty"}).encode())
            (root / "state" / "rate-limit-notes.jsonl").write_bytes(b"\xffbad\n")
            def opener(req, timeout=None):
                return FakeResp()
            r = hb.run_check(root, now=lambda: T0 + 1800, env_file=env, opener=opener)
            self.assertEqual(r["action"], "fired")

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
            # same consult set, before the next rhythm slot: silent
            r = hb.run_check(root, now=lambda: T0 + 2700, env_file=env, opener=opener)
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
            # no re-wake before the next rhythm slot after collector writes
            r = hb.run_check(root, now=lambda: T0 + 3400, env_file=env, opener=opener)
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


    def _wake_instruction(self, root: Path, env: Path, now: int) -> str:
        bodies: list = []
        def opener(req, timeout=None):
            bodies.append(req.data.decode("utf-8"))
            return FakeResp()
        r = hb.run_check(root, force=True, now=lambda: now, env_file=env, opener=opener)
        self.assertEqual(r["action"], "fired")
        return json.loads(bodies[0])["instruction"]

    def test_conversation_section_live_mode(self) -> None:
        # Owner design 2026-12-29: fresh live transcript -> live flavour
        # pointing at summary + transcript store, regardless of config.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            home = root / "state-home"
            comp = home / "realmheart" / "companion"
            (comp / "live").mkdir(parents=True)
            (comp / "voice.json").write_text(
                json.dumps({"live": {"mode": "standard"}}), encoding="utf-8")
            tr = comp / "live" / "transcript.jsonl"
            tr.write_text('{"role":"user","text":"hi"}\n', encoding="utf-8")
            import os as _os
            _os.utime(tr, (T0 + 1700, T0 + 1700))
            (root / "state" / "context.json").write_text(json.dumps({
                "ts": T0 + 100, "workspace": 3,
                "focused": {"class": "code"},
                "windows": [{"class": "code"}, {"class": "zen"}],
            }), encoding="utf-8")
            with mock.patch.dict(os.environ, {"XDG_STATE_HOME": str(home)}):
                instruction = self._wake_instruction(root, env, T0 + 1800)
            self.assertIn("transcript.jsonl", instruction)
            self.assertIn("summary.txt", instruction)
            self.assertIn("focused code on workspace 3", instruction)
            self.assertIn("2 window(s) open", instruction)

    def test_conversation_section_standard_mode(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = self._setup(root)
            self._stamp(root, T0)
            home = root / "state-home"
            comp = home / "realmheart" / "companion"
            comp.mkdir(parents=True)
            (comp / "voice.json").write_text(
                json.dumps({"live": {"mode": "standard"}}), encoding="utf-8")
            with mock.patch.dict(os.environ, {"XDG_STATE_HOME": str(home)}):
                instruction = self._wake_instruction(root, env, T0 + 1800)
            self.assertIn("HOME companion session", instruction)
            self.assertIn("session_search", instruction)
            self.assertNotIn("transcript.jsonl", instruction)
            self.assertIn("no collector context", instruction)

    def test_template_order_conversation_before_outcomes(self) -> None:
        conv = hb.WAKE_TEMPLATE.index("{conversation_section}")
        ok = hb.WAKE_TEMPLATE.index("HEARTBEAT_OK")
        self.assertLess(conv, ok)
        self.assertIn("Availability:", hb.WAKE_TEMPLATE)
        self.assertIn("state/reminders.json", hb.WAKE_TEMPLATE)


class LaneBNoticeTests(unittest.TestCase):
    """Phase 1 Lane B: script-tier evidence lines (collect_notices)."""

    def _cfg(self) -> dict:
        return {"churn_min_changes": 8, "churn_min_apps": 4, "flap_min": 3,
                "friction_min": 3, "stale_days": 2, "max_lines": 3}

    def _write_obs(self, root: Path, rows: list[dict]) -> None:
        state = root / "state"
        state.mkdir(parents=True, exist_ok=True)
        (state / "observations.jsonl").write_text(
            "".join(json.dumps(r) + "\n" for r in rows), encoding="utf-8")

    def test_first_seen_and_churn_emitted_once(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            rows = [{"ts": T0 - 1000, "focused_class": "kitty"}]
            apps = ["kitty", "zen", "dolphin", "code", "kitty",
                    "zen", "dolphin", "code", "kitty"]
            rows += [{"ts": T0 + i * 10, "focused_class": a}
                     for i, a in enumerate(apps)]
            self._write_obs(root, rows)
            state = {"last_fired_ts": T0 - 500}
            lines, keys = hb.collect_notices(root, state, T0 + 1000, self._cfg())
            joined = "; ".join(lines)
            self.assertIn("first-seen app(s) zen", joined)
            self.assertIn("heavy switching", joined)
            # dedupe: same state re-run at same ts emits nothing new
            again, _ = hb.collect_notices(
                root, {"last_fired_ts": T0 - 500, "last_notice_keys": keys},
                T0 + 1000, self._cfg())
            self.assertEqual(again, [])

    def test_focus_flap_and_sleep(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            # pre-window history so neither class is "first-seen" here
            rows = [{"ts": T0 - 1000, "focused_class": "kitty"},
                    {"ts": T0 - 900, "focused_class": "zen"}]
            seq = ["kitty", "zen"] * 3 + ["kitty"]
            rows = [{"ts": T0 + i * 10, "focused_class": a}
                    for i, a in enumerate(seq)]
            rows.append({"ts": T0 + 500, "event": "sleep_start"})
            rows.append({"ts": T0 + 600, "event": "sleep_end"})
            self._write_obs(root, rows)
            lines, _ = hb.collect_notices(
                root, {"last_fired_ts": T0 - 500}, T0 + 1000, self._cfg())
            joined = "; ".join(lines)
            self.assertIn("focus loop kitty↔zen", joined)
            self.assertIn("sleep/wake cycle", joined)

    def test_stale_consult_and_friction(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "state").mkdir(parents=True, exist_ok=True)
            (root / "state" / "agenda.json").write_text(json.dumps([
                {"id": "old1", "title": "scaffold X", "status": "open",
                 "safety": "consult", "ts": T0 - 3 * 86400},
                {"id": "new1", "title": "fresh", "status": "open",
                 "safety": "consult", "ts": T0 - 3600},
            ]), encoding="utf-8")
            reports = [{"ts": T0 + 10 * i, "kind": "scaffold",
                        "ref": {"verdict": "REFUSE_CLASS"}} for i in range(3)]
            (root / "state" / "reports.jsonl").write_text(
                "".join(json.dumps(r) + "\n" for r in reports), encoding="utf-8")
            lines, _ = hb.collect_notices(root, {}, T0 + 1000, self._cfg())
            joined = "; ".join(lines)
            self.assertIn("gate friction: 3", joined)
            self.assertIn('stale consult: "scaffold X" waiting 3d', joined)
            self.assertNotIn("fresh", joined)

    def test_notices_do_not_trigger_wake_alone(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "state").mkdir(parents=True, exist_ok=True)
            (root / "config").mkdir(parents=True, exist_ok=True)
            (root / "config" / "schedules.yaml").write_text(
                "heartbeat:\n  enabled: true\n  every: 30m\n", encoding="utf-8")
            env = root / "companion.env"
            env.write_text("PROACTIVITY_WEBHOOK_SECRET=sekret\n", encoding="utf-8")
            (root / "state" / "activity-stamp.json").write_text(
                json.dumps({"ts": T0}), encoding="utf-8")
            # not first-check: this activity ts already woke once
            (root / "state" / "heartbeat-checker-state.json").write_text(
                json.dumps({"last_wake_activity_ts": T0,
                            "last_fired_ts": T0 + 1800}), encoding="utf-8")
            rows = [{"ts": T0 + 2000 + i * 10, "focused_class": a}
                    for i, a in enumerate(["kitty", "zen", "dolphin", "code",
                                           "kitty", "zen", "dolphin", "code",
                                           "kitty"])]
            self._write_obs(root, rows)
            r = hb.run_check(root, now=lambda: T0 + 2700, env_file=env,
                             opener=lambda req, timeout=None: FakeResp())
            self.assertEqual((r["action"], r["reason"]), ("silent", "no_signal"))
            self.assertTrue(r["noticed"])  # evidence computed, wake withheld

    def test_template_has_lane_b(self) -> None:
        self.assertIn("Lane B", hb.WAKE_TEMPLATE)
        self.assertIn("{noticed_summary}", hb.WAKE_TEMPLATE)
        self.assertIn("heartbeat-noticed", hb.WAKE_TEMPLATE)


if __name__ == "__main__":
    unittest.main()
