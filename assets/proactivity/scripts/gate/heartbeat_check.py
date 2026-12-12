#!/usr/bin/env python3
"""Heartbeat checker (Phase 8 slice 9, script tier).

Idle-anchored: wakes the main agent only after N minutes of
agent inactivity (activity stamp from the companion plugin's
post_llm_call hook), and only when there is something to
check — a first check per idle stretch, or new signals since
the last wake (pending growth, consult agendas waiting,
unacknowledged rate-limit notes, user returned after a long
absence). The agent verifies state itself before acting;
the script's signal is a hint, not a verdict.

Cadence: schedules.yaml heartbeat.every (default 30m);
one-shot reschedule via state/heartbeat-reschedule.json
written by the agent (consumed once, then default resumes).
Daily wake cap (own counter, default 12). Pause sentinel
silences everything. --simulate prints the decision and
writes nothing. --force bypasses the enabled flag + idle
gate for manual testing (still pause/budget/dedupe bound).

POSTs a signed generic-V2 wake to the proactivity-heartbeat
route with instruction rendered here (single owner).
"""

from __future__ import annotations

import argparse
import hashlib
import hmac as _hmac
import json
import os
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

WAKE_URL = "http://localhost:8644/webhooks/proactivity-heartbeat"
WAKE_TEMPLATE = """[PROACTIVITY HEARTBEAT — idle check]
You were woken by the script-tier heartbeat after {idle_minutes} minutes without agent activity.
Signal: {signal_summary}
State (as of {as_of}): pending notices {pending_summary}; open consult agendas {agenda_summary}; schedule now: {schedule_line}.
Check the agendas and recent activity yourself (records above + agenda tool) and find anything that might need doing; the script's signal is a hint, not a verdict.
Long-horizon seeding (§21A, note-first, M-26): you may also seed up to 3 long-horizon agenda items for later resumed passes, but only genuine follow-ups spotted in the records above, deduped against open agendas, the rejected file, and the ledger first. Seed via ~/.config/realmheart/proactivity/scripts/gate/agenda.py add --horizon long --cost-estimate "<rough cost>" --checkpoint "<where a resumed pass starts>" — silence is success: seeding sends no card. Actively offer a seeded item only when its relevance window is closing.
Preference capture (§21B, M-26): if the user overrides a mined prior live, or reacts to a card/agenda during this run, record it via ~/.config/realmheart/proactivity/scripts/gate/preferences.py append (action-class, user-response, inferred, confidence, source). Live reactions override mined priors; never-again taps already promote automatically.
If nothing needs attention, reply exactly HEARTBEAT_OK and do nothing else. Do not infer or repeat old tasks from prior chats.
If something needs attention: diagnosis first, read-only. Autonomous work happens on a COPY of the original: verify the copy works, then propose via one card; apply to originals only after the user accepts. Never expose user data externally. Send at most one card.
If a sooner recheck is warranted, write ~/.config/realmheart/proactivity/state/heartbeat-reschedule.json with {"interval_s": 300} (5 min), 600 (10 min), or 3600 (60 min) — one-shot, then the default resumes."""


def _read_json(path: Path, default):
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        return data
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
    except OSError as exc:
        # L-26: audit loss must never be silent — the audit log is the
        # "why did you wake at 3 AM" answer (§12). Surface on stderr;
        # the checker's stdout JSON is the machine channel.
        print(f"heartbeat_check: audit append failed: {exc}", file=sys.stderr)


def _counter_charge(root: Path, filename: str, key: str, today: str,
                    limit: int) -> bool:
    """M-25: flocked check-and-charge for the heartbeat wake budget."""
    import fcntl as _fcntl

    path = root / "state" / filename
    lock_path = root / "state" / (filename + ".lock")
    try:
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        with open(lock_path, "a+", encoding="utf-8") as fh:
            _fcntl.flock(fh.fileno(), _fcntl.LOCK_EX)
            current = 0
            try:
                saved = json.loads(path.read_text(encoding="utf-8"))
                if isinstance(saved, dict) and saved.get("date") == today:
                    current = int(saved.get(key, 0))
            except (OSError, ValueError, TypeError):
                pass
            if current >= limit:
                return False
            _atomic_write_json(path, {"date": today, key: current + 1})
            return True
    except OSError:
        return False


def _counter_release(root: Path, filename: str, key: str, today: str) -> None:
    """M-25: roll back a heartbeat wake reservation under flock."""
    import fcntl as _fcntl

    path = root / "state" / filename
    lock_path = root / "state" / (filename + ".lock")
    try:
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        with open(lock_path, "a+", encoding="utf-8") as fh:
            _fcntl.flock(fh.fileno(), _fcntl.LOCK_EX)
            current = 0
            try:
                saved = json.loads(path.read_text(encoding="utf-8"))
                if isinstance(saved, dict) and saved.get("date") == today:
                    current = int(saved.get(key, 0))
            except (OSError, ValueError, TypeError):
                pass
            if current > 0:
                _atomic_write_json(path, {"date": today, key: current - 1})
    except OSError:
        pass


def load_interval_s(root: Path) -> int:
    """schedules.yaml heartbeat.every ('30m'/'1h'/'90s'), default 1800."""
    cfg = root / "config" / "schedules.yaml"
    every = "30m"
    try:
        for line in cfg.read_text(encoding="utf-8").splitlines():
            s = line.strip()
            if s.startswith("every:"):
                every = s.split(":", 1)[1].strip().strip('"').strip("'")
                break
    except OSError:
        pass
    try:
        if every.endswith("h"):
            return max(0, int(float(every[:-1]) * 3600))
        if every.endswith("s"):
            return max(0, int(float(every[:-1])))
        return max(0, int(float(every.rstrip("m")) * 60))
    except ValueError:
        return 1800


def _heartbeat_enabled(root: Path) -> bool:
    cfg = root / "config" / "schedules.yaml"
    if not cfg.is_file():
        return False
    try:
        for line in cfg.read_text(encoding="utf-8").splitlines():
            s = line.strip()
            if s.startswith("enabled:"):
                return s.split(":", 1)[1].strip().lower() in ("true", "yes", "on")
    except OSError:
        pass
    return False


def collect_signals(root: Path, state: dict) -> tuple[list[str], dict]:
    pending = _read_json(root / "state" / "pending-approvals.json", [])
    pending_count = len(pending) if isinstance(pending, list) else 0
    agenda = _read_json(root / "state" / "agenda.json", [])
    consult_open = 0
    if isinstance(agenda, list):
        consult_open = sum(
            1 for a in agenda
            if isinstance(a, dict) and a.get("status") == "open" and a.get("safety") == "consult"
        )
    rate_notes = 0
    notes = root / "state" / "rate-limit-notes.jsonl"
    if notes.is_file():
        try:
            rate_notes = sum(1 for l in notes.read_text(encoding="utf-8").splitlines() if l.strip())
        except OSError:
            pass
    context = _read_json(root / "state" / "context.json", {})
    collector_ts = 0
    if isinstance(context, dict):
        try:
            collector_ts = int(context.get("ts", 0))
        except (TypeError, ValueError):
            collector_ts = 0
    last_collector = state.get("last_collector_ts", 0) if isinstance(state.get("last_collector_ts"), int) else 0

    signals: list[str] = []
    if pending_count > int(state.get("last_pending_count", 0)):
        signals.append(f"{pending_count} pending notices")
    open_ids = sorted(
        str(a.get("id", "")) for a in (agenda if isinstance(agenda, list) else [])
        if isinstance(a, dict) and a.get("status") == "open" and a.get("safety") == "consult"
    ) if isinstance(agenda, list) else []
    last_consult_ids = state.get("last_consult_ids") if isinstance(state.get("last_consult_ids"), list) else []
    if open_ids and open_ids != last_consult_ids:
        signals.append(f"{consult_open} consult agenda(s) waiting")
    if rate_notes > int(state.get("last_rate_notes", 0)):
        signals.append(f"{rate_notes} rate-limit note(s)")
    if collector_ts and last_collector and collector_ts - last_collector >= 4 * 3600 and collector_ts > last_collector:
        signals.append("user active again after a long absence")
    snapshot = {
        "pending_count": pending_count,
        "consult_open": consult_open,
        "consult_ids": open_ids,
        "rate_notes": rate_notes,
        "collector_ts": collector_ts,
    }
    return signals, snapshot


def read_secret(env_file: Path | None) -> str | None:
    if os.environ.get("PROACTIVITY_WEBHOOK_SECRET"):
        return os.environ["PROACTIVITY_WEBHOOK_SECRET"]
    path = env_file or (Path(os.environ.get("XDG_STATE_HOME") or Path.home() / ".local" / "state")
                        / "realmheart" / "companion" / ".env")
    try:
        for line in path.read_text(encoding="utf-8").splitlines():
            if line.startswith("PROACTIVITY_WEBHOOK_SECRET="):
                return line.split("=", 1)[1].strip().strip('"').strip("'") or None
    except OSError:
        return None
    return None


def _post_wake(payload: dict, secret: str, ts: int, opener=None) -> str:
    body = json.dumps(payload).encode("utf-8")
    stamp = str(ts)
    sig = _hmac.new(secret.encode(), stamp.encode() + b"." + body, hashlib.sha256).hexdigest()
    req = urllib.request.Request(
        WAKE_URL, data=body, method="POST",
        headers={"Content-Type": "application/json",
                 "X-Webhook-Timestamp": stamp,
                 "X-Webhook-Signature-V2": sig})
    try:
        open_fn = opener or urllib.request.urlopen
        with open_fn(req, timeout=10) as resp:
            status = resp.status
    except urllib.error.HTTPError as exc:
        return f"wake_error:http_{exc.code}"
    except Exception as exc:
        return f"wake_error:{type(exc).__name__}"
    return "wake_posted" if 200 <= status < 300 else f"wake_error:http_{status}"


def _schedule_line(root: Path, now_ts: int) -> str:
    hyp = root / "state" / "schedule-hypothesis.md"
    if hyp.is_file():
        try:
            for line in hyp.read_text(encoding="utf-8").splitlines():
                if line.startswith("- ~"):
                    return line.lstrip("- ").strip()[:160]
        except OSError:
            pass
    return "no hypothesis recorded"


def run_check(root: Path, simulate: bool = False, force: bool = False,
              now=time.time, env_file: Path | None = None, opener=None) -> dict:
    ts = int(now())
    result: dict = {"ts": ts, "simulate": simulate, "force": force}

    if (root / "pause").exists():
        result.update(action="silent", reason="paused")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "heartbeat", **result})
        return result

    stamp = _read_json(root / "state" / "activity-stamp.json", {})
    last_activity = int(stamp.get("ts", 0)) if isinstance(stamp, dict) else 0
    # L-26: the activity stamp is the ONLY due anchor. The collector's
    # context ts is window activity, not agent activity — substituting
    # it meant an idle agent under an active user never became due.
    # (Collector ts still feeds the long-absence signal in
    # collect_signals; it just never anchors due-ness.)
    result["activity_source"] = "stamp" if last_activity else "none"

    state_path = root / "state" / "heartbeat-checker-state.json"
    state = _read_json(state_path, {})
    if not isinstance(state, dict):
        state = {}

    # One-shot reschedule: READ now (it sets this cycle's interval),
    # but CONSUMED (unlinked) only when a wake is actually attempted
    # below — L-26. A disabled/not-due/no-signal/budget cycle must not
    # silently eat the agent's one-shot recheck request.
    resched_path = root / "state" / "heartbeat-reschedule.json"
    resched = _read_json(resched_path, {}) if resched_path.is_file() else {}
    interval_s = int(state.get("next_interval_s", 0) or 0) or load_interval_s(root)
    pending_reschedule_s: int | None = None
    if isinstance(resched, dict) and resched and int(resched.get("ts", 0)) >= int(state.get("last_fired_ts", 0)):
        try:
            pending_reschedule_s = max(60, int(resched.get("interval_s", interval_s)))
        except (TypeError, ValueError):
            pending_reschedule_s = None
        if pending_reschedule_s is not None:
            interval_s = pending_reschedule_s
            result["reschedule_pending"] = pending_reschedule_s

    idle_s = ts - last_activity if last_activity else None
    signals, snapshot = collect_signals(root, state)
    first_check = last_activity > 0 and int(state.get("last_wake_activity_ts", 0)) != last_activity
    due = force or (idle_s is not None and idle_s >= interval_s)
    result["idle_s"] = idle_s
    result["signals"] = signals

    if not force and not _heartbeat_enabled(root):
        result.update(action="silent", reason="disabled")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "heartbeat", **result})
        return result
    if not due:
        result.update(action="silent", reason="not_due" if last_activity else "no_activity_reference")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "heartbeat", **result})
        return result
    if pending_reschedule_s is not None:
        # L-26: due+enabled is the consumption point (internal audit F-14 rec).
        # Past this line the recheck has genuinely happened this cycle,
        # so the one-shot is spent even if no signal/budget stops the
        # wake below. Disabled/not-due/paused cycles above keep it.
        result["reschedule_consumed"] = pending_reschedule_s
        result.pop("reschedule_pending", None)
        if not simulate:
            try:
                resched_path.unlink()
            except OSError:
                pass
    if not signals and not first_check and not force:
        result.update(action="silent", reason="no_signal")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "heartbeat", **result})
        return result

    # Wake budget (own counter, default cap 12/day, local-day zone).
    # M-25: flocked reserve-before-POST below (charge only sticks when
    # the wake actually posts; failures roll back under the same lock).
    today = time.strftime("%Y-%m-%d", time.localtime(ts))
    budget_path = root / "state" / "heartbeat-budget.json"
    budget = _read_json(budget_path, {})
    wakes_today = 0
    if isinstance(budget, dict) and budget.get("date") == today:
        try:
            wakes_today = int(budget.get("wakes", 0))
        except (TypeError, ValueError):
            pass
    if wakes_today >= 12:
        result.update(action="silent", reason="budget_cap")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "heartbeat", **result})
        return result

    pending_titles = []
    pending = _read_json(root / "state" / "pending-approvals.json", [])
    if isinstance(pending, list):
        pending_titles = [str(p.get("title", ""))[:80] for p in pending[-5:] if isinstance(p, dict)]
    instruction = (WAKE_TEMPLATE
                   .replace("{idle_minutes}", str((idle_s or 0) // 60))
                   .replace("{signal_summary}", "; ".join(signals) or "idle check")
                   .replace("{as_of}", time.strftime("%Y-%m-%d %H:%M", time.localtime(ts)))
                   .replace("{pending_summary}", f"{snapshot['pending_count']} ({'; '.join(pending_titles) or 'none'})")
                   .replace("{agenda_summary}", f"{snapshot['consult_open']} consult open")
                   .replace("{schedule_line}", _schedule_line(root, ts)))
    result["instruction_len"] = len(instruction)
    if simulate:
        if pending_reschedule_s is not None:
            # Would consume on a real fire; simulate never unlinks.
            result["reschedule_consumed"] = pending_reschedule_s
            result.pop("reschedule_pending", None)
        result.update(action="would_wake")
        return result

    secret = read_secret(env_file)
    if not secret:
        result.update(action="silent", reason="wake_error:no_secret")
        _append_audit(root, {"ts": ts, "route": "heartbeat", **result})
        return result
    # M-25: flocked reserve (authoritative cap under concurrency);
    # released below unless the wake actually posts (L-26).
    if not _counter_charge(root, "heartbeat-budget.json", "wakes", today, 12):
        result.update(action="silent", reason="budget_cap")
        _append_audit(root, {"ts": ts, "route": "heartbeat", **result})
        return result
    wake = _post_wake({"route": "heartbeat", "instruction": instruction,
                       "signal": "; ".join(signals)}, secret, ts, opener=opener)
    result["wake"] = wake
    if wake != "wake_posted":
        _counter_release(root, "heartbeat-budget.json", "wakes", today)
    # Persist state (wake posted or not: signals snapshot moves on
    # attempt so a broken endpoint cannot storm; failures audited).
    new_state = {
        "last_fired_ts": ts,
        "last_wake_activity_ts": last_activity,
        "last_pending_count": snapshot["pending_count"],
        "last_rate_notes": snapshot["rate_notes"],
        "last_consult_ids": snapshot["consult_ids"],
        "last_collector_ts": snapshot["collector_ts"],
        # one-shot consumed -> back to default next time
        "next_interval_s": 0,
    }
    try:
        _atomic_write_json(state_path, new_state)
        resched_path = root / "state" / "heartbeat-reschedule.json"
        if resched_path.exists():
            resched_path.unlink()
    except OSError:
        pass
    result["action"] = "fired"
    _append_audit(root, {"ts": ts, "route": "heartbeat", **result})
    return result


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--simulate", action="store_true")
    ap.add_argument("--force", action="store_true",
                    help="test override: treat as due regardless of idle/enabled")
    args = ap.parse_args(argv)
    result = run_check(args.root, simulate=args.simulate, force=args.force)
    print(json.dumps(result, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
