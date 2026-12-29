#!/usr/bin/env python3
"""Reminders checker (Phase 8 slice 11, script tier).

Reminders are user-facing (agent's Scheduled Jobs/cron are a
separate stack). Store: state/reminders.json, written by the
companion plugin's reminder_add / reminder_delete tools
(no modify tool by design: delete + re-add). This checker
runs every minute (no_agent cron, installed at enable time;
manual runs always allowed):

- pre-due (due - pre_minutes) and due reminders fire as
  events into the gate pipeline (route=reminder,
  occurrence-scoped dedupe_key) -> widget card, always
  shown (RD4; position/size polish is the UI phase).
- post-checks at due + check_after_minutes evaluate the
  completion signal: done -> outcome logged; absent +
  unambiguous -> exactly one nudge card; ambiguous ->
  logged only. Silence over vibes (SS4).
- Gate verdict handling: paused -> reminder stays pending
  (retries next pass); rejected/denied -> outcome logged,
  reminder dropped; duplicate/PASS -> fired.

Outcomes append to state/reminder-outcomes.jsonl (feeds the
friction ledger) + audit line per pass event. --simulate
reports decisions without store writes (gate simulate may
append audit lines, mirroring gate_route's own contract).
"""

from __future__ import annotations

import argparse
import fcntl
import json
import os
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gate_route  # noqa: E402  (sibling module, same runtime tree)


def _read_json(path: Path, default):
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return default


def _atomic_write_json(path: Path, payload) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False) + "\n", encoding="utf-8")
    tmp.replace(path)


def _append_audit(root: Path, entry: dict) -> None:
    try:
        logs = root / "logs"
        logs.mkdir(parents=True, exist_ok=True)
        with (logs / "audit.jsonl").open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(entry, ensure_ascii=False) + "\n")
    except OSError:
        pass


def _append_outcome(root: Path, entry: dict) -> None:
    try:
        state = root / "state"
        state.mkdir(parents=True, exist_ok=True)
        with (state / "reminder-outcomes.jsonl").open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(entry, ensure_ascii=False) + "\n")
    except OSError:
        pass


def load_store(root: Path) -> list:
    data = _read_json(root / "state" / "reminders.json", [])
    return data if isinstance(data, list) else []


def evaluate_completion(root: Path, rem: dict, due_ts: int) -> tuple[str, str]:
    """Returns (outcome, detail): done | absent | ambiguous | unverifiable."""
    comp = rem.get("completion")
    if not isinstance(comp, dict) or comp.get("type") not in (
            "app_focused", "file_mtime", "process"):
        return "unverifiable", "no signal defined"
    ctype, value = comp["type"], str(comp.get("value", ""))
    if ctype == "file_mtime":
        try:
            mtime = int(Path(value).stat().st_mtime)
        except OSError:
            return "ambiguous", "watched file missing"
        return ("done", f"mtime {mtime}") if mtime >= due_ts else ("absent", f"mtime {mtime} < due")
    if ctype == "process":
        try:
            names = []
            for comm in Path("/proc").glob("[0-9]*/comm"):
                try:
                    names.append(comm.read_text(encoding="utf-8").strip())
                except OSError:
                    continue
        except OSError:
            return "ambiguous", "proc unreadable"
        return ("done", "running") if value in names else ("absent", "not running")
    # app_focused: scan tracker observations since due.
    obs_path = root / "state" / "observations.jsonl"
    if not obs_path.is_file():
        return "ambiguous", "no observations recorded"
    seen_any = False
    seen_match = False
    try:
        lines = obs_path.read_text(encoding="utf-8").splitlines()[-4000:]
    except OSError:
        return "ambiguous", "observations unreadable"
    for line in lines:
        try:
            obs = json.loads(line)
        except ValueError:
            continue
        if not isinstance(obs, dict):
            continue
        try:
            if int(obs.get("ts", 0)) < due_ts:
                continue
        except (TypeError, ValueError):
            continue
        seen_any = True
        if obs.get("focused_class") == value:
            seen_match = True
            break
    if seen_match:
        return "done", f"{value} focused since due"
    if seen_any:
        return "absent", f"{value} never focused since due"
    return "ambiguous", "no observations since due"


def _fmt_local(ts: int) -> str:
    return time.strftime("%H:%M", time.localtime(ts))


def run_check(root: Path, simulate: bool = False, now=time.time,
              gate_process=None) -> dict:
    ts = int(now())
    process = gate_process or gate_route.process
    lock_path = root / "state" / "reminders.json.lock"
    if simulate:
        return _run_pass(root, load_store(root), ts, True, process, persist=False)
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    with open(lock_path, "a+", encoding="utf-8") as lock_fh:
        fcntl.flock(lock_fh.fileno(), fcntl.LOCK_EX)
        store = load_store(root)
        return _run_pass(root, store, ts, False, process, persist=True)


def _run_pass(root: Path, store: list, ts: int, simulate: bool,
              process, persist: bool) -> dict:
    actions: list[dict] = []
    remaining: list[dict] = []
    dirty = False
    for rem in store:
        if not isinstance(rem, dict) or not isinstance(rem.get("due_ts"), (int, float)):
            remaining.append(rem)
            continue
        due_ts = int(rem["due_ts"])
        rid = str(rem.get("id", "?"))
        title = str(rem.get("title", ""))[:120]
        try:
            pre_min = max(0, int(rem.get("pre_minutes", 0)))
        except (TypeError, ValueError):
            pre_min = 0
        try:
            check_after = max(1, int(rem.get("check_after_minutes", 15)))
        except (TypeError, ValueError):
            check_after = 15

        # Post-check phase (after main fire).
        if rem.get("fired_ts") and ts >= due_ts + check_after * 60:
            outcome, detail = evaluate_completion(root, rem, due_ts)
            actions.append({"id": rid, "action": "postcheck",
                            "outcome": outcome, "detail": detail})
            if outcome == "absent":
                verdict = _fire(process, root, {
                    "route": "reminder",
                    "title": f"Still pending: {title}",
                    "body": f"Reminder due {_fmt_local(due_ts)} shows no sign of being done ({detail}).",
                    "urgency": "urgent",
                    "dedupe_key": f"reminder:{rid}:nudge:{due_ts}",
                }, simulate)
                if _keep_pending(verdict):
                    # Paused gate: retain for retry next pass instead
                    # of consuming the reminder + losing the nudge
                    # (HCW-025). Outcome is re-evaluated next pass.
                    actions[-1]["verdict"] = verdict
                    remaining.append(rem)
                    continue
            else:
                actions[-1]["nudge"] = False
            if not simulate:
                _append_outcome(root, {"ts": ts, "id": rid, "title": title,
                                       "outcome": outcome, "detail": detail})
                dirty = True
            continue  # consumed: leaves the store

        # Pre-due fire.
        if not rem.get("pre_fired_ts") and pre_min > 0 and ts >= due_ts - pre_min * 60 and ts < due_ts:
            verdict = _fire(process, root, {
                "route": "reminder",
                "title": f"Upcoming: {title}",
                "body": f"Due at {_fmt_local(due_ts)}.",
                "urgency": "normal",
                "dedupe_key": f"reminder:{rid}:pre:{due_ts}",
            }, simulate)
            actions.append({"id": rid, "action": "pre_fire", "verdict": verdict})
            if _keep_pending(verdict):
                remaining.append(rem)
            else:
                rem = dict(rem)
                rem["pre_fired_ts"] = ts
                remaining.append(rem)
                dirty = dirty or not simulate
            continue

        # Main due fire.
        if not rem.get("fired_ts") and ts >= due_ts:
            verdict = _fire(process, root, {
                "route": "reminder",
                "title": title,
                "body": str(rem.get("body", ""))[:2000],
                # Due fire pops the widget (urgent); pre-due stays a
                # gentle normal card (owner-hit 2026-12-29).
                "urgency": "urgent",
                "dedupe_key": f"reminder:{rid}:{due_ts}",
            }, simulate)
            actions.append({"id": rid, "action": "fire", "verdict": verdict})
            if _keep_pending(verdict):
                remaining.append(rem)  # paused: retry next pass
            elif verdict in ("SILENT:rejected", "SILENT:denylist"):
                if not simulate:
                    _append_outcome(root, {"ts": ts, "id": rid, "title": title,
                                           "outcome": verdict.split(":")[1],
                                           "detail": "dropped at fire"})
                    dirty = True
                # dropped: leaves the store
            else:
                rem = dict(rem)
                rem["fired_ts"] = ts
                remaining.append(rem)
                dirty = dirty or not simulate
            continue

        remaining.append(rem)

    if persist and dirty:
        _atomic_write_json(root / "state" / "reminders.json", remaining)
    result = {"ts": ts, "simulate": simulate, "actions": actions,
              "pending": len(remaining)}
    if not simulate:
        _append_audit(root, {"ts": ts, "route": "reminder-check", **result})
    return result


def _fire(process, root: Path, payload: dict, simulate: bool) -> str:
    verdict = process(payload, root, simulate=simulate)
    if isinstance(verdict, dict):
        return f"{verdict.get('verdict', '?')}:{verdict.get('reason', '')}"
    return f"bad_verdict:{type(verdict).__name__}"


def _keep_pending(verdict: str) -> bool:
    return verdict == "SILENT:paused"


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--simulate", action="store_true")
    args = ap.parse_args(argv)
    print(json.dumps(run_check(args.root, simulate=args.simulate),
                     ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
