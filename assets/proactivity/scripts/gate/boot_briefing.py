#!/usr/bin/env python3
"""Boot briefing (Phase 8 slice 6).

On first-activity-of-day invocation, assembles a deterministic
envelope from local state records and delivers it two ways:
  1. a widget inbox card (glanceable summary), and
  2. a hidden wake to the main agent via the signed
     `proactivity-boot-briefing` webhook route (greet + be
     ready to brief on schedule/pending on next interaction).

Idempotent per calendar date: state/briefing-<date>.json tracks
{card, wake} halves so a re-run completes only what failed
(gateway-down-at-boot self-heals on the next run instead of
losing the day). Pause sentinel silences everything (audit
line only). --simulate assembles and prints, writes nothing.

Nothing schedules this script yet (testing phase): run it
manually or from a future login hook once enabled.
"""

from __future__ import annotations

import argparse
import fcntl
import hashlib
import hmac as _hmac
import json
import os
import socket
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

BRIEFING_ROUTE_URL = "http://localhost:8644/webhooks/proactivity-boot-briefing"


def _read_json(path: Path, default):
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return default


def _quiet_active(root: Path) -> bool:
    """H-01: collector snapshot quiet verdict. Briefing alert tier
    never fires into a quiet context (§10); the per-day marker is left
    untouched so a later run the same day can still deliver."""
    ctx = _read_json(root / "state" / "context.json", {})
    if not isinstance(ctx, dict):
        return False
    quiet = ctx.get("quiet")
    return isinstance(quiet, dict) and quiet.get("active") is True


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
        # L-25 (L-26 pattern): audit loss is visible, never silent.
        print(f"boot_briefing: audit append failed: {exc}", file=sys.stderr)


def _read_lines_replace(path: Path) -> list[str]:
    """F-12/L-25: log scans tolerate invalid UTF-8 (one corrupt byte
    must not permanently disable the briefing)."""
    try:
        return path.read_bytes().decode("utf-8", errors="replace").splitlines()
    except OSError:
        return []


def assemble_envelope(root: Path, now) -> dict:
    ts = int(now())
    pending = _read_json(root / "state" / "pending-approvals.json", [])
    if not isinstance(pending, list):
        pending = []
    rate_notes = 0
    notes_path = root / "state" / "rate-limit-notes.jsonl"
    if notes_path.is_file():
        rate_notes = sum(1 for l in _read_lines_replace(notes_path) if l.strip())
    # L-25/§10: open loops + pending consults from the agenda store.
    agenda = _read_json(root / "state" / "agenda.json", [])
    if not isinstance(agenda, list):
        agenda = []
    open_items = [a for a in agenda
                  if isinstance(a, dict) and a.get("status") == "open"]
    consult_items = [a for a in open_items if a.get("safety") == "consult"]
    open_loop_titles = [str(a.get("title", ""))[:80] for a in open_items[-5:]]
    consult_titles = [str(a.get("title", ""))[:80] for a in consult_items[-5:]]
    # L-25/§10: yesterday's outcomes (gate verdicts + reminder outcomes),
    # local-day window, bounded tail scan.
    _lt = time.localtime(ts)
    _day_start = int(time.mktime((_lt.tm_year, _lt.tm_mon, _lt.tm_mday,
                                  0, 0, 0, 0, 0, -1)))
    _yesterday_start = _day_start - 86400
    yesterday_gate: dict[str, int] = {}
    verdicts: dict[str, int] = {}
    audit_path = root / "logs" / "audit.jsonl"
    if audit_path.is_file():
        for line in _read_lines_replace(audit_path)[-2000:]:
            try:
                obj = json.loads(line)
            except ValueError:
                continue
            if not isinstance(obj, dict):
                continue
            v = obj.get("verdict")
            if v:
                verdicts[v] = verdicts.get(v, 0) + 1
                try:
                    ets = int(obj.get("ts", 0))
                except (TypeError, ValueError):
                    ets = 0
                if _yesterday_start <= ets < _day_start:
                    yesterday_gate[v] = yesterday_gate.get(v, 0) + 1
    yesterday_reminders: dict[str, int] = {}
    outcomes_path = root / "state" / "reminder-outcomes.jsonl"
    if outcomes_path.is_file():
        for line in _read_lines_replace(outcomes_path)[-500:]:
            try:
                obj = json.loads(line)
            except ValueError:
                continue
            if not isinstance(obj, dict):
                continue
            try:
                ets = int(obj.get("ts", 0))
            except (TypeError, ValueError):
                continue
            outcome = obj.get("outcome")
            if outcome and _yesterday_start <= ets < _day_start:
                yesterday_reminders[outcome] = \
                    yesterday_reminders.get(outcome, 0) + 1
    context = _read_json(root / "state" / "context.json", {})
    if not isinstance(context, dict):
        context = {}  # corrupt/odd state must never kill the briefing
    focused_raw = context.get("focused")
    focused = focused_raw if isinstance(focused_raw, dict) else {}
    workspace_raw = context.get("workspace")
    workspace = workspace_raw if isinstance(workspace_raw, (str, int)) else None
    schedule_text = ""
    schedule_age_days = None
    hyp = root / "state" / "schedule-hypothesis.md"
    if hyp.is_file():
        try:
            schedule_text = hyp.read_text(encoding="utf-8")[:1200]
            schedule_age_days = max(0, int((ts - hyp.stat().st_mtime) // 86400))
        except (OSError, UnicodeDecodeError):
            pass
    # Confidence decay (slice 14): stale hypotheses surface for
    # confirm/correct instead of silently rotting (SS12).
    schedule_stale = schedule_age_days is not None and schedule_age_days >= 14
    pending_titles = [str(p.get("title", ""))[:80] for p in pending[-5:] if isinstance(p, dict)]
    # L-25/§12: provenance footer data — every proactive message
    # carries trigger/rule/seen provenance. The wake payload dumps
    # this envelope; the card renders it as a bracketed footer.
    provenance = {
        "trigger": "boot-briefing",
        "rule": "first-activity-of-day",
        "date": time.strftime("%Y-%m-%d", time.localtime(ts)),
        "sources": "pending-approvals,agenda,audit,rate-notes,"
                   "reminder-outcomes,schedule-hypothesis,context",
    }
    return {
        "ts": ts,
        "provenance": provenance,
        "pending_count": len(pending),
        "pending_titles": pending_titles,
        "open_loop_count": len(open_items),
        "open_loop_titles": open_loop_titles,
        "consult_count": len(consult_items),
        "consult_titles": consult_titles,
        "yesterday_gate_verdicts": yesterday_gate,
        "yesterday_reminder_outcomes": yesterday_reminders,
        "rate_limit_notes": rate_notes,
        "audit_verdicts_recent": verdicts,
        "last_workspace": workspace,
        "last_focused_class": focused.get("class"),
        "schedule_excerpt": schedule_text,
        "schedule_age_days": schedule_age_days,
        "schedule_stale": schedule_stale,
    }


def envelope_card_text(env: dict) -> str:
    parts = []
    if env["pending_count"]:
        parts.append(
            f"{env['pending_count']} pending notice(s): "
            + "; ".join(env["pending_titles"][:3])
        )
    # L-25: pending consults + open loops (§10 envelope lines).
    # N-11: BOTH lines emit (the old elif suppressed open loops
    # whenever any consult existed — the card hid envelope lines
    # the wake JSON carried).
    if env.get("consult_count"):
        parts.append(
            f"{env['consult_count']} consult agenda(s) waiting: "
            + "; ".join(env.get("consult_titles", [])[:3])
        )
    if env.get("open_loop_count"):
        parts.append(
            f"{env['open_loop_count']} open loop(s): "
            + "; ".join(env.get("open_loop_titles", [])[:3])
        )
    if env.get("schedule_stale"):
        parts.append(f"schedule hypothesis stale ({env.get('schedule_age_days')}d old) — confirm/correct")
    # L-25: yesterday's outcomes line.
    _yg = env.get("yesterday_gate_verdicts") or {}
    _yr = env.get("yesterday_reminder_outcomes") or {}
    if _yg or _yr:
        _bits = [f"gate {k}×{v}" for k, v in sorted(_yg.items())]
        _bits += [f"reminders {k}×{v}" for k, v in sorted(_yr.items())]
        parts.append("yesterday: " + ", ".join(_bits))
    if env["rate_limit_notes"]:
        parts.append(f"{env['rate_limit_notes']} rate-limit note(s) from the decider")
    if env["audit_verdicts_recent"]:
        parts.append("recent gate verdicts: " + ", ".join(
            f"{k}×{v}" for k, v in sorted(env["audit_verdicts_recent"].items())))
    if env.get("last_workspace") is not None:
        parts.append(f"last session on workspace {env['last_workspace']}"
                    + (f" ({env['last_focused_class']})" if env.get("last_focused_class") else ""))
    # N-11: cap raised 4 -> 8 (the full part set) so yesterday's
    # line can no longer fall off behind rate/verdict/workspace.
    body = " · ".join(parts[:8]) if parts else "all clear, nothing pending"
    # L-25/§12: provenance footer on the card itself.
    prov = env.get("provenance") or {}
    footer = ""
    if prov:
        footer = (f"  [trigger: {prov.get('trigger', 'boot-briefing')} · "
                  f"rule: {prov.get('rule', 'first-activity-of-day')} · "
                  f"{prov.get('date', '')}]")
    return "Boot briefing — " + body + footer


def sock_path() -> Path:
    override = os.environ.get("REALMHEART_COMPANION_SOCK")
    if override:
        return Path(override)
    runtime = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    return Path(runtime) / "realmheart-companion.sock"


def deliver_card(notice_id: str, summary: str) -> str:
    payload = {"tool": "inbox_card", "id": notice_id, "summary": summary, "urgency": "normal"}
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(5)
            sock.connect(str(sock_path()))
            sock.sendall((json.dumps(payload) + "\n").encode("utf-8"))
            data = b""
            while not data.endswith(b"\n") and len(data) < 65536:
                chunk = sock.recv(65536)
                if not chunk:
                    break
                data += chunk
        reply = json.loads(data.decode("utf-8"))
        return "delivered" if isinstance(reply, dict) and "result" in reply else "unreachable:bad-reply"
    except Exception as exc:
        return f"unreachable:{type(exc).__name__}"


def read_secret(root: Path, env_file: Path | None) -> str | None:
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


def post_wake(envelope: dict, secret: str, ts: int, opener=None) -> str:
    payload = {
        "route": "boot-briefing",
        "title": "Boot briefing",
        "envelope": json.dumps(envelope)[:3000],
        "pending_summary": f"{envelope['pending_count']} pending: {'; '.join(envelope['pending_titles'][:5])}",
        # L-25: §10 envelope lines as first-class wake fields (the
        # envelope JSON above carries the full structured record).
        "agenda_summary": (
            f"{envelope.get('consult_count', 0)} consult waiting, "
            f"{envelope.get('open_loop_count', 0)} open loops: "
            + "; ".join((envelope.get("consult_titles") or [])[:5])),
        "yesterday_summary": (
            "gate " + ", ".join(f"{k}×{v}" for k, v in sorted(
                (envelope.get("yesterday_gate_verdicts") or {}).items()))
            + "; reminders " + ", ".join(f"{k}×{v}" for k, v in sorted(
                (envelope.get("yesterday_reminder_outcomes") or {}).items()))),
        "rate_notes": str(envelope["rate_limit_notes"]),
        "schedule": envelope.get("schedule_excerpt", "")[:2000],
    }
    body = json.dumps(payload).encode("utf-8")
    stamp = str(ts)
    sig = _hmac.new(secret.encode(), stamp.encode() + b"." + body, hashlib.sha256).hexdigest()
    req = urllib.request.Request(
        BRIEFING_ROUTE_URL, data=body, method="POST",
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


def run_briefing(root: Path, simulate: bool = False, now=time.time,
                 env_file: Path | None = None, opener=None) -> dict:
    """Locked wrapper (round-40 MINOR fold-in): concurrent runs
    serialize on state/.briefing.lock so marker halves cannot
    double-fire. Simulate never locks (pure read)."""
    if simulate:
        return _run_briefing_locked(root, simulate, now, env_file, opener)
    lock_path = root / "state" / ".briefing.lock"
    try:
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        lock_file = open(lock_path, "a+")
    except OSError:
        return _run_briefing_locked(root, simulate, now, env_file, opener)
    try:
        fcntl.flock(lock_file, fcntl.LOCK_EX)
        return _run_briefing_locked(root, simulate, now, env_file, opener)
    finally:
        try:
            fcntl.flock(lock_file, fcntl.LOCK_UN)
            lock_file.close()
        except OSError:
            pass


def _run_briefing_locked(root: Path, simulate: bool = False, now=time.time,
                         env_file: Path | None = None, opener=None) -> dict:
    ts = int(now())
    today = time.strftime("%Y-%m-%d", time.localtime(ts))
    result: dict = {"date": today, "simulate": simulate}

    if (root / "pause").exists():
        result.update(action="skipped", reason="paused")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "boot-briefing", **result})
        return result

    marker_path = root / "state" / f"briefing-{today}.json"
    marker = _read_json(marker_path, {})
    if not isinstance(marker, dict):
        marker = {}
    if marker.get("card") and marker.get("wake"):
        result.update(action="already_done")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "boot-briefing", **result})
        return result

    envelope = assemble_envelope(root, now)
    result["envelope"] = {k: envelope[k] for k in
                          ("pending_count", "rate_limit_notes", "last_workspace")}
    if simulate:
        result.update(action="would_fire", card_text=envelope_card_text(envelope))
        return result

    if _quiet_active(root):
        result.update(action="skipped", reason="quiet")
        _append_audit(root, {"ts": ts, "route": "boot-briefing", **result})
        return result

    marker.setdefault("date", today)
    if not marker.get("card"):
        card = deliver_card(f"boot-briefing-{today}", envelope_card_text(envelope))
        result["card"] = card
        if card == "delivered":
            marker["card"] = True
    if not marker.get("wake"):
        secret = read_secret(root, env_file)
        if secret:
            wake = post_wake(envelope, secret, ts, opener=opener)
        else:
            wake = "wake_error:no_secret"
        result["wake"] = wake
        if wake == "wake_posted":
            marker["wake"] = True
    marker["updated_at"] = ts
    try:
        _atomic_write_json(marker_path, marker)
    except OSError as exc:
        # Surfaced, not swallowed (round-40 MINOR): deliveries stand
        # but the audit/result must show the marker did not persist.
        result["marker_error"] = type(exc).__name__
    result["action"] = "fired"
    _append_audit(root, {"ts": ts, "route": "boot-briefing", **result})
    return result


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--simulate", action="store_true")
    args = ap.parse_args(argv)
    result = run_briefing(args.root, simulate=args.simulate)
    print(json.dumps(result, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
