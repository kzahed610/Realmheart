#!/usr/bin/env python3
"""Live proactivity-preference log (Proactivity §21B, M-26 remainder).

Runtime file: state/proactivity-preferences.md — one JSON object per
bullet line (machine-readable, human-skimmable). Fields: ts, run_id,
agenda_id, action_class, user_response, inferred, confidence, source,
provenance.

Semantics (§21B): mined preferences are low-confidence priors only;
LIVE user reactions override them. This module is the capture hook:
the woken heartbeat agent records live overrides/reactions here
(see heartbeat_check.WAKE_TEMPLATE), and agenda.py's reject path
promotes every explicit never-again tap automatically
(action_class="never-again", confidence 1.0) — that promotion is the
§7 bridge: a tap is both a rejected-file entry AND a preference.

Dormancy (R1): nothing calls append on a schedule. The file only
grows from (a) explicit user never-again taps and (b) a live
heartbeat run's agent explicitly recording a reaction. While the
pause sentinel exists, appends refuse (H-09 posture); list stays
readable.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import sys
import time
from pathlib import Path

HEADER = """# Proactivity preferences (§21B)

Live preference log. One JSON object per bullet line. Fields: ts,
run_id, agenda_id, action_class, user_response, inferred, confidence,
source, provenance. Mined priors are low-confidence seeds only; live
reactions recorded here override them.

<!-- entries appended below -->
"""

_CAPS = {
    "run_id": 64,
    "agenda_id": 64,
    "action_class": 40,
    "user_response": 200,
    "inferred": 300,
    "source": 80,
    "provenance": 200,
}


def _clean(value, cap: int) -> str:
    return " ".join(str(value or "").split())[:cap]


def preferences_path(root: Path) -> Path:
    return root / "state" / "proactivity-preferences.md"


def append_preference(root: Path, *, action_class: str, user_response: str = "",
                      inferred: str = "", confidence: float = 0.5,
                      source: str = "manual", run_id: str = "",
                      agenda_id: str = "", provenance: str = "",
                      now=time.time) -> dict:
    """Append one bounded §21B entry under flock. Refuses while paused."""
    if (root / "pause").exists():
        return {"recorded": False, "reason": "paused"}
    action_class = _clean(action_class, _CAPS["action_class"])
    if not action_class:
        return {"recorded": False, "reason": "action_class_required"}
    try:
        conf = float(confidence)
    except (TypeError, ValueError):
        conf = 0.0
    if not math.isfinite(conf):
        conf = 0.0
    record = {
        "ts": int(now()),
        "run_id": _clean(run_id, _CAPS["run_id"]),
        "agenda_id": _clean(agenda_id, _CAPS["agenda_id"]),
        "action_class": action_class,
        "user_response": _clean(user_response, _CAPS["user_response"]),
        "inferred": _clean(inferred, _CAPS["inferred"]),
        "confidence": round(min(1.0, max(0.0, conf)), 3),
        "source": _clean(source, _CAPS["source"]) or "manual",
        "provenance": _clean(provenance, _CAPS["provenance"]),
    }
    path = preferences_path(root)
    try:
        import fcntl
    except ImportError:
        fcntl = None
    lock_fh = None
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        if fcntl is not None:
            lock_fh = open(path.parent / (path.name + ".lock"), "a+",
                           encoding="utf-8")
            fcntl.flock(lock_fh.fileno(), fcntl.LOCK_EX)
        needs_header = not path.is_file() or path.stat().st_size == 0
        with path.open("a", encoding="utf-8") as fh:
            if needs_header:
                fh.write(HEADER)
            fh.write("- " + json.dumps(record, ensure_ascii=False,
                                       sort_keys=True) + "\n")
    except OSError as exc:
        return {"recorded": False, "reason": f"write_error:{type(exc).__name__}"}
    finally:
        if lock_fh is not None:
            lock_fh.close()
    return {"recorded": True, "entry": record}


def list_preferences(root: Path, limit: int = 20) -> list[dict]:
    path = preferences_path(root)
    if not path.is_file():
        return []
    try:
        limit = max(1, min(500, int(limit)))
    except (TypeError, ValueError):
        limit = 20
    entries: list[dict] = []
    try:
        lines = path.read_bytes().decode("utf-8", errors="replace").splitlines()
    except OSError:
        return []
    for line in lines:
        stripped = line.strip()
        if not stripped.startswith("- {"):
            continue
        try:
            obj = json.loads(stripped[2:])
        except ValueError:
            continue
        if isinstance(obj, dict):
            entries.append(obj)
    return entries[-limit:]


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    sub = ap.add_subparsers(dest="cmd", required=True)
    p_append = sub.add_parser("append")
    p_append.add_argument("--action-class", required=True)
    p_append.add_argument("--user-response", default="")
    p_append.add_argument("--inferred", default="")
    p_append.add_argument("--confidence", type=float, default=0.5)
    p_append.add_argument("--source", default="manual")
    p_append.add_argument("--run-id", default="")
    p_append.add_argument("--agenda-id", default="")
    p_append.add_argument("--provenance", default="")
    p_list = sub.add_parser("list")
    p_list.add_argument("--limit", type=int, default=20)
    args = ap.parse_args(argv)
    if args.cmd == "append":
        print(json.dumps(append_preference(
            args.root, action_class=args.action_class,
            user_response=args.user_response, inferred=args.inferred,
            confidence=args.confidence, source=args.source,
            run_id=args.run_id, agenda_id=args.agenda_id,
            provenance=args.provenance), ensure_ascii=False))
    else:
        print(json.dumps(list_preferences(args.root, args.limit),
                         ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
