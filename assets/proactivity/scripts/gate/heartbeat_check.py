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

Cadence: schedules.yaml heartbeat.every (default 30m of
Hermes-side idle — owner direction 2026-12-30: a true idle
rhythm, so after a wake the next is due one interval later
if the agent is STILL idle, no new signal required; script
checks between wakes stay free). One-shot reschedule via
state/heartbeat-reschedule.json written by the agent
(consumed once, then default resumes). Daily wake cap (own
counter; schedules.yaml heartbeat.max_wakes_per_day, code
default 12 when unset; shipped config sets 48 = one wake
per idle half-hour). Pause sentinel silences everything.
--simulate prints the decision and writes nothing. --force
bypasses the enabled flag + idle gate for manual testing
(still pause/budget/dedupe bound).

Recent-session mining (owner direction 2026-12-30): each
due check also looks for Hermes sessions with messages
newer than the per-session marker (state persisted in the
checker state, advanced only on a posted wake). Updated
sessions become a wake signal; the wake instruction bounds
the read (newest sessions, last ~20 messages / ~20k tokens,
denylist-filtered titles) and routes survivors to the
separate discuss-notes store, never silently into agendas.

POSTs a signed generic-V2 wake to the proactivity-heartbeat
route with instruction rendered here (single owner).
"""

from __future__ import annotations

import argparse
import hashlib
import hmac as _hmac
import json
import os
import sqlite3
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
Noticing (script-observed evidence only, Lane B): {noticed_summary}
Lane B rules: judge only from the Noticed lines and records already named above — do NOT go looking beyond them and do NOT run new probes this wake. Allowed outcomes: ignore it; OR seed at most ONE consult agenda item (deduped as usual, provenance "heartbeat-noticed") for something genuinely useful later; OR surface it in your one card only if it is time-sensitive. Most wakes: Lane B contributes nothing, and that is success.
Recent-session mining: {mining_section}
Conversation context: {conversation_section}
User context: {user_context_summary}
Availability: if the user context shows deep work (editor, terminal, meeting, or a fullscreen-focused app), prefer agenda-seeding or a card-only alert over a spoken one — speak only when genuinely time-sensitive (a reminder due soon, a schedule commitment at risk). Do not uselessly disturb the user mid-work.
Check the agendas and recent activity yourself (records above + agenda tool) and find anything that might need doing; the script's signal is a hint, not a verdict.
Long-horizon seeding (§21A, note-first, M-26): you may also seed up to 3 long-horizon agenda items for later resumed passes, but only genuine follow-ups spotted in the records above, deduped against open agendas, the rejected file, and the ledger first. Seed via ~/.config/realmheart/proactivity/scripts/gate/agenda.py add --horizon long --cost-estimate "<rough cost>" --checkpoint "<where a resumed pass starts>" — silence is success: seeding sends no card. Actively offer a seeded item only when its relevance window is closing. Proactivity tips are also welcome seeds: if the records show a recurring pattern worth automating, seed ONE consult agenda item suggesting the job/hook (exact path, command and permissions spelled out) for the scaffold gate to judge \u2014 suggest boldly, install nothing yourself.
Preference capture (§21B, M-26): if the user overrides a mined prior live, or reacts to a card/agenda during this run, record it via ~/.config/realmheart/proactivity/scripts/gate/preferences.py append (action-class, user-response, inferred, confidence, source). Live reactions override mined priors; never-again taps already promote automatically.
Schedule burden check: also glance at the schedule hypothesis for commitments coming up in the next day, and at state/reminders.json for anything due soon (that due-ness also judges time-sensitivity above). For each, ask whether its GOAL can be met with less burden \u2014 consider reshaping or skipping anything whose purpose survives without it, attending with your assistance so the user spends near-zero energy, doing preparatory work yourself, or any other route you can think of; the shape of the help is your judgment, not a fixed menu. SUGGEST only (agenda consult or your one card): never decline, reschedule, attend, or automate anything on the user's behalf without explicit acceptance, only propose alternatives you can execute reliably without errors (if reliability is doubtful, say so instead of promising), and never optimise away the actual goal of a commitment.
If nothing needs attention, reply exactly HEARTBEAT_OK and do nothing else. Do not infer or repeat old tasks from prior chats.
If something needs attention: diagnosis first, read-only. Autonomous work happens on a COPY of the original: verify the copy works, then propose via one card; apply to originals only after the user accepts. Never expose user data externally. Send at most one card.
If a sooner recheck is warranted, write ~/.config/realmheart/proactivity/state/heartbeat-reschedule.json with {"interval_s": 300, "ts": <current epoch seconds>} (5 min), 600 (10 min), or 3600 (60 min) — one-shot, then the default resumes."""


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


def load_max_wakes(root: Path) -> int:
    """schedules.yaml heartbeat.max_wakes_per_day (default 12).

    The shipped config sets 48 so a true every-30-minutes idle
    rhythm survives a full idle day; installs without the key
    keep the conservative historical default."""
    cfg = root / "config" / "schedules.yaml"
    try:
        for line in cfg.read_text(encoding="utf-8").splitlines():
            s = line.strip()
            if s.startswith("max_wakes_per_day:"):
                try:
                    return max(1, min(1000, int(s.split(":", 1)[1].strip())))
                except ValueError:
                    return 12
    except OSError:
        pass
    return 12


def _load_title_denylist(root: Path) -> list[str]:
    """Title substrings mining must never surface (same shape as
    session_mine_scope.load_title_denylist; checker stays standalone)."""
    path = root / "config" / "denylist.yaml"
    subs: list[str] = []
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError:
        return subs
    in_block = False
    for line in lines:
        stripped = line.strip()
        if stripped.startswith(("title_substrings:", "deny_title_substrings:")):
            in_block = True
            continue
        if in_block:
            if stripped.startswith("-"):
                subs.append(stripped[1:].strip().strip('"').strip("'").lower())
            elif stripped and not line[0].isspace():
                break
    return [s for s in subs if s]


def _default_db_path() -> Path:
    override = os.environ.get("HERMES_STATE_DB")
    if override:
        return Path(override)
    return Path.home() / ".hermes" / "state.db"


def collect_recent_sessions(root: Path, state: dict,
                            db_path: Path | None) -> tuple[list[dict], dict]:
    """Incremental recent-transcript mining scope (owner direction
    2026-12-30): sessions whose newest message id advanced past the
    marker persisted at the last posted wake. Read-only DB access;
    titles are denylist-filtered BEFORE anything reaches a prompt.
    Returns (newest-first updated sessions capped at 3 for the wake
    instruction, candidate marker for every computed session). Any
    DB/shape problem degrades to no mining — never a checker crash."""
    marker = state.get("last_mining")
    marker = marker if isinstance(marker, dict) else {}
    # Explicit opt-in: run_check without db_path never touches a real
    # Hermes DB (keeps unit timelines hermetic); main() passes the
    # resolved default path.
    if db_path is None:
        return [], {}
    path = db_path
    if not path.is_file():
        return [], {}
    denied = _load_title_denylist(root)
    candidate: dict = {}
    updated: list[dict] = []
    try:
        con = sqlite3.connect(f"file:{path}?mode=ro", uri=True)
        try:
            rows = con.execute(
                "SELECT s.id, s.title, s.message_count, MAX(m.id) "
                "FROM sessions s JOIN messages m ON m.session_id = s.id "
                "GROUP BY s.id ORDER BY MAX(m.id) DESC LIMIT 50"
            ).fetchall()
        finally:
            con.close()
    except (sqlite3.Error, OSError):
        return [], {}
    for sid, title, count, last_id in rows:
        sid = str(sid)
        last_id = int(last_id or 0)
        if last_id > 0:
            candidate[sid] = last_id
        title_l = str(title or "").lower()
        if any(s in title_l for s in denied):
            continue
        if "proactivity-heartbeat" in title_l or "proactivity heartbeat" in title_l:
            continue  # our own temp scout sessions never self-trigger
        msg_count = int(count or 0)
        if msg_count < 3:
            continue
        if last_id > int(marker.get(sid, 0) or 0):
            updated.append({
                "session_id": sid,
                "title": str(title or "")[:40],
                "message_count": msg_count,
                "last_message_id": last_id,
            })
        if len(updated) >= 3:
            break
    return updated, candidate


def _mining_section(updated: list[dict]) -> str:
    if not updated:
        return ("no sessions updated since the last check; skip mining "
                "this wake.")
    listing = "; ".join(
        f"{e['session_id']} \"{e['title']}\" ({e['message_count']} msgs)"
        for e in updated)
    return (f"{len(updated)} session(s) updated since the last check: "
            f"{listing}. Beyond the conversation context above, read only a bounded slice of the newest listed "
            f"session(s) — last 20 messages or ~20k tokens total, "
            f"read-only, honoring config/denylist.yaml. Extract only "
            f"discuss-worthy material (things the user mentioned, open "
            f"questions, preferences, dropped threads relevant to what "
            f"they are doing — not tasks by default). Dedupe against the "
            f"agenda, rejected file, preferences, and existing discuss "
            f"notes. Append survivors with "
            f"~/.config/realmheart/proactivity/scripts/gate/discuss_notes.py "
            f"append --title \"...\" --why \"...\" --source "
            f"\"session:<id>\"; never turn them into agenda items "
            f"silently. Surface at most one card, only if relevant or "
            f"time-sensitive; silence is success.")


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
            # N-05: errors="replace" — one corrupt byte must not kill
            # the checker (UnicodeDecodeError is not OSError).
            rate_notes = sum(1 for l in notes.read_bytes().decode(
                "utf-8", errors="replace").splitlines() if l.strip())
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
    focused = context.get("focused") if isinstance(context, dict) else None
    snapshot = {
        "pending_count": pending_count,
        "consult_open": consult_open,
        "consult_ids": open_ids,
        "rate_notes": rate_notes,
        "collector_ts": collector_ts,
        # User-context evidence for the wake instruction (availability
        # judgement): focused app class + workspace from the collector.
        "focused_class": str(focused.get("class", "")) if isinstance(focused, dict) else "",
        "workspace": str(context.get("workspace", "")) if isinstance(context, dict) else "",
        "window_count": len(context.get("windows") or []) if isinstance(context, dict) else 0,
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


def _companion_state_dir() -> Path:
    base = Path(os.environ.get("XDG_STATE_HOME") or Path.home() / ".local" / "state")
    return base / "realmheart" / "companion"


def _conversation_section(ts: int) -> str:
    """Mode-aware conversation pointer (owner design 2026-12-29):
    evidence (live transcript freshness) wins over config intent.
    Live flavour when a recent live conversation is recorded, else
    the HOME session pointer; config mode noted when they disagree."""
    comp = _companion_state_dir()
    mode = "standard"
    try:
        cfg = json.loads((comp / "voice.json").read_text(encoding="utf-8"))
        if isinstance(cfg, dict):
            mode = str(cfg.get("live", {}).get("mode", "standard") or "standard")
    except (OSError, ValueError, AttributeError):
        pass
    live_dir = comp / "live"
    transcript = live_dir / "transcript.jsonl"
    summary = live_dir / "summary.txt"
    live_fresh = False
    try:
        live_fresh = transcript.is_file() and (ts - int(transcript.stat().st_mtime)) < 86400
    except OSError:
        live_fresh = False
    home_text = ("skim the HOME companion session's recent turns "
                 "(session_search) to understand what the user was doing")
    if live_fresh:
        text = (f"read the live summary at {summary} first, then the recent tail of "
                f"{transcript} (records carry epoch and delegation_id) to understand "
                f"what the user was doing and saying — the LIVE session holds only "
                f"delegations, the store is the full record")
        if mode != "live":
            text += f". (Live mode is not selected, but a live conversation was recorded recently.)"
        return text
    if mode == "live":
        return home_text + (" (Live mode is selected but no recent live conversation "
                            "is recorded in the store.)")
    return home_text


def _user_context_summary(snapshot: dict, ts: int) -> str:
    cls = snapshot.get("focused_class", "")
    ws = snapshot.get("workspace", "")
    count = snapshot.get("window_count", 0)
    cts = int(snapshot.get("collector_ts", 0) or 0)
    if not cts:
        return "no collector context (unknown focus)"
    age_min = max(0, (ts - cts) // 60)
    focus = f"focused {cls} on workspace {ws}" if cls else f"workspace {ws}"
    return f"{focus}; {count} window(s) open; collector last active {age_min}m ago"


def _schedule_line(root: Path, now_ts: int) -> str:
    hyp = root / "state" / "schedule-hypothesis.md"
    if hyp.is_file():
        try:
            for line in hyp.read_bytes().decode(
                    "utf-8", errors="replace").splitlines():
                if line.startswith("- ~"):
                    return line.lstrip("- ").strip()[:160]
        except OSError:
            pass
    return "no hypothesis recorded"


def _load_noticing_cfg(root: Path) -> dict:
    """Lane B thresholds from schedules.yaml heartbeat.noticing block
    (line parser like load_interval_s; defaults when absent)."""
    cfg = {"churn_min_changes": 8, "churn_min_apps": 4, "flap_min": 3,
           "friction_min": 3, "stale_days": 2, "max_lines": 3}
    try:
        lines = (root / "config" / "schedules.yaml").read_bytes().decode(
            "utf-8", errors="replace").splitlines()
    except OSError:
        return cfg
    in_noticing = False
    for line in lines:
        stripped = line.strip()
        indent = len(line) - len(line.lstrip())
        if stripped == "noticing:":
            in_noticing = True
            continue
        if in_noticing:
            if stripped and indent <= 2:
                break
            if ":" in stripped:
                key, _, val = stripped.partition(":")
                key = key.strip()
                if key in cfg:
                    try:
                        cfg[key] = max(0, int(val.strip()))
                    except ValueError:
                        pass
    return cfg


def _read_jsonl(path: Path) -> list[dict]:
    try:
        # N-05: tolerant decode — corrupt bytes degrade to skipped
        # lines via json errors below, never a checker crash.
        text = path.read_bytes().decode("utf-8", errors="replace")
    except OSError:
        return []
    out = []
    for line in text.splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            obj = json.loads(line)
        except ValueError:
            continue
        if isinstance(obj, dict):
            out.append(obj)
    return out


def _hm(ts: int) -> str:
    return time.strftime("%H:%M", time.localtime(ts))


def collect_notices(root: Path, state: dict, ts: int,
                    cfg: dict) -> tuple[list[str], dict]:
    """Lane B (Phase 1): deterministic evidence lines from already-
    collected state since the last wake. Pure reducers over
    observations/reports/agenda files; no model calls, no new
    probing. Returns (emitted_lines, merged_notice_keys). Dedupe:
    a key repeats only at a higher count than last wake. Notices
    enrich wakes; they never trigger one alone (v1). Merged keys
    are pruned to candidates present this run (N-04: stale consult
    keys must not accumulate forever). First-seen prehistory is
    bounded by collector rotation (observations.jsonl.1 + current)
    — a long-known app can re-emerge as first-seen after rotation;
    accepted (enrich-only, budget-capped)."""
    last_fired = int(state.get("last_fired_ts", 0) or 0)
    since = max(last_fired, ts - 86400) if last_fired else ts - 86400
    prev_keys = state.get("last_notice_keys")
    if not isinstance(prev_keys, dict):
        prev_keys = {}
    candidates = []  # (priority, key, count, line)

    # --- observations: focus sequence, first-seen, flap, sleep ---
    obs: list[dict] = []
    for name in ("observations.jsonl.1", "observations.jsonl"):
        obs.extend(_read_jsonl(root / "state" / name))
    pre_classes = set()
    window_obs = []
    for entry in obs:
        ets = int(entry.get("ts", 0) or 0)
        cls = str(entry.get("focused_class") or "")
        if ets < since:
            if cls:
                pre_classes.add(cls)
        elif cls or entry.get("event") in ("sleep_start", "sleep_end"):
            window_obs.append(entry)
    seq = []
    for entry in window_obs:
        cls = str(entry.get("focused_class") or "")
        if cls and (not seq or seq[-1] != cls):
            seq.append(cls)
    # first-seen: aggregated into ONE candidate (per-class lines would
    # crowd the max_lines cap); count = distinct new classes, so the
    # dedupe key re-emits only when another new class appears.
    new_classes = []
    seen_now = set()
    for entry in window_obs:
        cls = str(entry.get("focused_class") or "")
        if cls and cls not in pre_classes and cls not in seen_now:
            seen_now.add(cls)
            new_classes.append((cls, int(entry.get("ts", ts) or ts)))
    if new_classes:
        listing = ", ".join(c for c, _ in new_classes[:3])
        extra = f" (+{len(new_classes) - 3} more)" if len(new_classes) > 3 else ""
        candidates.append((2, "firstseen", len(new_classes),
                           f"first-seen app(s) {listing}{extra} "
                           f"({_hm(new_classes[0][1])})"))
    transitions = max(0, len(seq) - 1)
    distinct = set(seq)
    if (transitions >= cfg["churn_min_changes"]
            and len(distinct) >= cfg["churn_min_apps"]):
        candidates.append((4, "churn", transitions,
                           f"heavy switching: {transitions} focus changes / "
                           f"{len(distinct)} apps since {_hm(since)}"))
    flap_counts: dict = {}
    for i in range(len(seq) - 2):
        a, b, c = seq[i], seq[i + 1], seq[i + 2]
        if a == c and a != b:
            pair = tuple(sorted((a, b)))
            flap_counts[pair] = flap_counts.get(pair, 0) + 1
    for (a, b), n in flap_counts.items():
        if n >= cfg["flap_min"]:
            candidates.append((3, f"flap:{a}|{b}", n,
                               f"focus loop {a}↔{b} ×{n} since {_hm(since)}"))
    sleeps = sum(1 for e in window_obs if e.get("event") == "sleep_end")
    if sleeps:
        candidates.append((6, "sleep", sleeps,
                           f"{sleeps} sleep/wake cycle(s) since {_hm(since)}"))

    # --- gate friction: scaffold REFUSE_CLASS reports in window ---
    friction = 0
    for entry in _read_jsonl(root / "state" / "reports.jsonl"):
        if int(entry.get("ts", 0) or 0) < since:
            continue
        if entry.get("kind") != "scaffold":
            continue
        ref = entry.get("ref") if isinstance(entry.get("ref"), dict) else {}
        if ref.get("verdict") == "REFUSE_CLASS":
            friction += 1
    if friction >= cfg["friction_min"]:
        candidates.append((0, "friction", friction,
                           f"gate friction: {friction} REFUSE_CLASS scaffold "
                           f"consults since {_hm(since)}"))

    # --- stale consult agendas ---
    agenda = _read_json(root / "state" / "agenda.json", [])
    stale_floor = ts - cfg["stale_days"] * 86400
    if isinstance(agenda, list):
        for item in agenda:
            if not isinstance(item, dict):
                continue
            if item.get("status") != "open" or item.get("safety") != "consult":
                continue
            its = int(item.get("ts", 0) or 0)
            if its and its <= stale_floor:
                days = (ts - its) // 86400
                title = str(item.get("title") or "")[:60]
                candidates.append((1, f"stale:{item.get('id', '')}", days,
                                   f"stale consult: \"{title}\" waiting {days}d"))

    candidates.sort(key=lambda c: c[0])
    lines: list[str] = []
    merged = dict(prev_keys)
    for _prio, key, count, line in candidates:
        if len(lines) >= cfg["max_lines"]:
            break
        if int(prev_keys.get(key, -1)) >= count:
            continue
        lines.append(line[:160])
        merged[key] = count
    # N-04: prune dedupe keys to candidates present this run so
    # long-closed-agenda keys cannot accumulate unboundedly.
    present = {key for _prio, key, _count, _line in candidates}
    merged = {k: v for k, v in merged.items() if k in present}
    return lines, merged


def _quiet_active(root: Path) -> bool:
    """N-03: mirror the gate's collector quiet verdict so heartbeat
    wakes never fire into fullscreen/game/locked contexts (§10).
    Same snapshot shape as gate_route._quiet_active."""
    try:
        ctx = json.loads((root / "state" / "context.json").read_bytes().decode(
            "utf-8", errors="replace"))
    except (OSError, ValueError):
        return False
    if not isinstance(ctx, dict):
        return False
    quiet = ctx.get("quiet")
    return isinstance(quiet, dict) and quiet.get("active") is True


def _quiet_hours_active(root: Path, ts: int) -> bool:
    """schedules.yaml heartbeat.windows quiet-hours (owner improvement
    2026-12-31): entries are "HH:MM-HH:MM" local-time ranges (overnight
    wrap allowed, invalid entries ignored). Inside a window the
    heartbeat stays silent without consuming reschedules/dedupe (same
    posture as quiet contexts). Empty/absent list = disabled."""
    cfg = root / "config" / "schedules.yaml"
    try:
        lines = cfg.read_text(encoding="utf-8").splitlines()
    except OSError:
        return False
    windows: list[str] = []
    in_windows = False
    for line in lines:
        stripped = line.strip()
        indent = len(line) - len(line.lstrip())
        if stripped.startswith("windows:"):
            in_windows = True
            rest = stripped.split(":", 1)[1].strip()
            if rest and rest != "[]":
                windows.append(rest.strip('"').strip("'"))
            continue
        if in_windows:
            if stripped.startswith("-"):
                windows.append(stripped[1:].strip().strip('"').strip("'"))
            elif stripped and indent <= 2:
                break
    if not windows:
        return False
    lt = time.localtime(ts)
    now_min = lt.tm_hour * 60 + lt.tm_min

    def parse(value: str):
        parts = value.split("-")
        if len(parts) != 2:
            return None
        out = []
        for part in parts:
            hm = part.strip().split(":")
            if len(hm) != 2:
                return None
            try:
                hour, minute = int(hm[0]), int(hm[1])
            except ValueError:
                return None
            if not (0 <= hour <= 23 and 0 <= minute <= 59):
                return None
            out.append(hour * 60 + minute)
        return out

    for entry in windows:
        parsed = parse(entry)
        if parsed is None:
            continue
        start, end = parsed
        if start <= end:
            if start <= now_min < end:
                return True
        elif now_min >= start or now_min < end:
            return True
    return False


def run_check(root: Path, simulate: bool = False, force: bool = False,
              now=time.time, env_file: Path | None = None, opener=None,
              db_path: Path | None = None) -> dict:
    ts = int(now())
    result: dict = {"ts": ts, "simulate": simulate, "force": force}

    if (root / "pause").exists():
        result.update(action="silent", reason="paused")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "heartbeat", **result})
        return result

    # N-03: quiet contexts suppress wakes entirely (reschedule left
    # unconsumed, snapshot/dedupe unadvanced — return before either).
    if _quiet_active(root):
        result.update(action="silent", reason="quiet")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "heartbeat", **result})
        return result

    if _quiet_hours_active(root, ts):
        result.update(action="silent", reason="quiet_hours")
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
    if isinstance(resched, dict) and resched:
        # N-01: freshness = max(declared ts, file mtime) so a
        # template-conforming file (interval only) still counts when
        # written after the last fire; stale files audit as ignored.
        try:
            fresh_ts = int(resched.get("ts", 0) or 0)
        except (TypeError, ValueError):
            fresh_ts = 0
        try:
            fresh_ts = max(fresh_ts, int(resched_path.stat().st_mtime))
        except OSError:
            pass
        if fresh_ts >= int(state.get("last_fired_ts", 0) or 0):
            try:
                pending_reschedule_s = max(60, int(resched.get("interval_s", interval_s)))
            except (TypeError, ValueError):
                pending_reschedule_s = None
            if pending_reschedule_s is not None:
                interval_s = pending_reschedule_s
                result["reschedule_pending"] = pending_reschedule_s
        else:
            result["reschedule_ignored"] = "stale"

    idle_s = ts - last_activity if last_activity else None
    signals, snapshot = collect_signals(root, state)
    # Lane B: evidence lines enrich the wake; never trigger alone (v1).
    noticed_lines, notice_keys = collect_notices(
        root, state, ts, _load_noticing_cfg(root))
    result["noticed"] = noticed_lines
    # Recent-session mining scope: updated sessions past the marker are
    # a wake signal (due-gated like every signal). The marker candidate
    # persists ONLY on a posted wake, below.
    mining_updated, mining_candidate = collect_recent_sessions(
        root, state, db_path)
    result["mining_sessions"] = [e["session_id"] for e in mining_updated]
    if mining_updated:
        signals.append(
            f"{len(mining_updated)} recent session(s) with new messages")
    first_check = last_activity > 0 and int(state.get("last_wake_activity_ts", 0)) != last_activity
    # Periodic idle rhythm (owner 2026-12-30): still the same idle
    # stretch, one full interval since the last fired wake -> due for
    # the next rhythm wake even with no new signal. Script checks in
    # between stay free; the daily cap bounds model wakes.
    last_fired = int(state.get("last_fired_ts", 0) or 0)
    periodic = (
        not force and last_activity > 0
        and int(state.get("last_wake_activity_ts", 0)) == last_activity
        and last_fired > 0 and ts - last_fired >= interval_s)
    result["periodic"] = periodic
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
    if not signals and not first_check and not periodic and not force:
        result.update(action="silent", reason="no_signal")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "heartbeat", **result})
        return result
    if periodic and not signals and not force:
        signals.append(f"periodic idle check ({interval_s // 60}m rhythm)")
        result["signals"] = signals

    # Wake budget (own counter; cap from schedules.yaml, local-day zone).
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
    max_wakes = load_max_wakes(root)
    result["max_wakes_per_day"] = max_wakes
    if wakes_today >= max_wakes:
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
                   .replace("{schedule_line}", _schedule_line(root, ts))
                   .replace("{noticed_summary}",
                            "; ".join(noticed_lines) or "nothing noticed")
                    .replace("{mining_section}", _mining_section(mining_updated))
                     .replace("{conversation_section}", _conversation_section(ts))
                    .replace("{user_context_summary}",
                             _user_context_summary(snapshot, ts)))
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
    if not _counter_charge(root, "heartbeat-budget.json", "wakes", today, max_wakes):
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
        # Lane B dedupe keys persist ONLY on a posted wake (N-04):
        # a failed POST must not consume the evidence unconsumed.
        "last_notice_keys": notice_keys if wake == "wake_posted" else (
            state.get("last_notice_keys")
            if isinstance(state.get("last_notice_keys"), dict) else {}),
        # Mining marker advances ONLY on a posted wake (same rule as
        # Lane B keys): a failed POST must not skip unread sessions.
        "last_mining": mining_candidate if wake == "wake_posted" else (
            state.get("last_mining")
            if isinstance(state.get("last_mining"), dict) else {}),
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
    ap.add_argument("--db", type=Path, default=None,
                    help="Hermes state.db for recent-session mining scope")
    args = ap.parse_args(argv)
    result = run_check(args.root, simulate=args.simulate, force=args.force,
                       db_path=args.db or _default_db_path())
    print(json.dumps(result, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
