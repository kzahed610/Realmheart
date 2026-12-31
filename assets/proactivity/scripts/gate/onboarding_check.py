#!/usr/bin/env python3
"""Onboarding launcher (owner direction 2026-12-31).

Starts proactivity onboarding as soon as possible: after only
5 minutes of Hermes-side idle (the activity stamp, same anchor
as the heartbeat checker) — not the heartbeat's 30 minutes.

Delivery goes to the PERSISTENT target session chosen by the
user's voice setting (HOME-N or LIVE-N via the companion socket
`onboarding` tool; the widget routes it exactly like the boot
briefing packet), never to a temporary webhook session that dies
after one turn. The LIVE agent then handles the wizard work and
the Live model speaks its replies (foreign-final surfacing).

Nudges: while onboarding is incomplete, re-send the full wizard
with CONTINUE wording after 30 minutes, or immediately when the
bound target session changed (new HOME-N/LIVE-N pin) since the
last send. Completed onboarding (wizard state status=complete)
never fires again. Pause sentinel and quiet contexts hold
silently (nothing is sent, launch state does not advance).

Schedule like the other checkers: Hermes cron no-agent every
5 minutes running this script (dormant until proactivity is
enabled). --simulate prints the decision and writes nothing.
"""

from __future__ import annotations

import argparse
import json
import os
import socket
import sys
import time
from pathlib import Path

FIRST_SEND_IDLE_S = 300
NUDGE_INTERVAL_S = 1800


def _read_json(path: Path, default):
    try:
        return json.loads(path.read_bytes().decode("utf-8", errors="replace"))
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
        print(f"onboarding_check: audit append failed: {exc}", file=sys.stderr)


def _state_home(explicit: Path | None) -> Path:
    if explicit is not None:
        return Path(explicit)
    base = os.environ.get("XDG_STATE_HOME") or str(Path.home() / ".local" / "state")
    return Path(base)


def _target_session(state_home: Path) -> tuple[str, str, str]:
    """(mode, session_id, title) for the currently selected lane.

    Mode from voice.json live.mode (evidence wins elsewhere; here the
    configured setting is exactly what the owner asked to route by).
    Session identity from the lane pin file (stored/live ids)."""
    comp = state_home / "realmheart" / "companion"
    mode = "standard"
    cfg = _read_json(comp / "voice.json", {})
    if isinstance(cfg, dict):
        live = cfg.get("live")
        if isinstance(live, dict):
            mode = str(live.get("mode") or "standard").lower()
    lane = "live" if mode == "live" else "home"
    pin_file = "session-pin-live.json" if lane == "live" else "session-pin.json"
    pin = _read_json(comp / pin_file, {})
    if not isinstance(pin, dict):
        pin = {}
    session_id = str(pin.get("live_session_id") or pin.get("session_id") or "")
    title = str(pin.get("title") or "")
    return lane, session_id, title


def _wizard_text() -> str:
    path = Path(__file__).resolve().parent.parent / "onboarding" / "wizard_prompt.md"
    try:
        return path.read_bytes().decode("utf-8", errors="replace").strip()
    except OSError:
        return ""


def sock_path() -> Path:
    override = os.environ.get("REALMHEART_COMPANION_SOCK")
    if override:
        return Path(override)
    runtime = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    return Path(runtime) / "realmheart-companion.sock"


def deliver_onboarding(wizard: str, resume: bool) -> str:
    """One companion-socket call; returns the widget result string
    ("delivered:live"/"delivered:home"/"held:…"/"unreachable:…")."""
    payload = {"tool": "onboarding", "wizard": wizard, "resume": bool(resume)}
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(10)
            sock.connect(str(sock_path()))
            sock.sendall((json.dumps(payload) + "\n").encode("utf-8"))
            data = b""
            while not data.endswith(b"\n") and len(data) < 65536:
                chunk = sock.recv(65536)
                if not chunk:
                    break
                data += chunk
        reply = json.loads(data.decode("utf-8", errors="replace"))
        result = reply.get("result") if isinstance(reply, dict) else None
        return result if isinstance(result, str) and result else "unreachable:bad-reply"
    except Exception as exc:
        return f"unreachable:{type(exc).__name__}"


def run_check(root: Path, simulate: bool = False, now=time.time,
              state_home: Path | None = None) -> dict:
    ts = int(now())
    result: dict = {"ts": ts, "simulate": simulate}
    if (root / "pause").exists():
        result.update(action="silent", reason="paused")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "onboarding-check", **result})
        return result

    wizard_state = _read_json(root / "state" / "onboarding-state.json", {})
    if not isinstance(wizard_state, dict):
        wizard_state = {}
    if str(wizard_state.get("status") or "") == "complete":
        result.update(action="silent", reason="complete")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "onboarding-check", **result})
        return result

    stamp = _read_json(root / "state" / "activity-stamp.json", {})
    last_activity = int(stamp.get("ts", 0)) if isinstance(stamp, dict) else 0
    idle_s = ts - last_activity if last_activity else None
    result["idle_s"] = idle_s
    if idle_s is None or idle_s < FIRST_SEND_IDLE_S:
        result.update(action="silent", reason="not_idle_enough")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "onboarding-check", **result})
        return result

    launch = _read_json(root / "state" / "onboarding-launch.json", {})
    if not isinstance(launch, dict):
        launch = {}
    last_sent = int(launch.get("last_sent_ts", 0) or 0)
    lane, session_id, title = _target_session(_state_home(state_home))
    result["target"] = lane
    result["session_id"] = session_id

    resume = False
    reason = ""
    if not launch:
        reason = "first_send"
    elif session_id and launch.get("last_session_id") not in (None, "", session_id):
        reason = "session_changed"
        resume = True
    elif ts - last_sent >= NUDGE_INTERVAL_S:
        reason = "nudge_30m"
        resume = True
    elif str(wizard_state.get("status") or "") == "in_progress":
        # Started in-session but our launch record is stale/missing:
        # treat the wizard state as already-started.
        reason = "resume_in_progress"
        resume = True
    else:
        result.update(action="silent", reason="waiting_window")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "onboarding-check", **result})
        return result

    wizard = _wizard_text()
    if not wizard:
        result.update(action="silent", reason="wizard_missing")
        if not simulate:
            _append_audit(root, {"ts": ts, "route": "onboarding-check", **result})
        return result
    result["reason"] = reason
    result["resume"] = resume
    if simulate:
        result.update(action="would_send")
        return result

    delivery = deliver_onboarding(wizard, resume)
    result["delivery"] = delivery
    if delivery.startswith("delivered"):
        _atomic_write_json(root / "state" / "onboarding-launch.json", {
            "last_sent_ts": ts,
            "last_session_id": session_id,
            "last_target": lane,
            "last_title": title,
            "last_reason": reason,
        })
        result.update(action="sent")
    else:
        result.update(action="silent", reason="not_delivered")
    _append_audit(root, {"ts": ts, "route": "onboarding-check", **result})
    return result


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--state-home", type=Path, default=None)
    ap.add_argument("--simulate", action="store_true")
    args = ap.parse_args(argv)
    result = run_check(args.root, simulate=args.simulate,
                       state_home=args.state_home)
    print(json.dumps(result, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
