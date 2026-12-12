#!/usr/bin/env python3
"""Retention prune (Phase 8 slice 8).

Ages out old records deterministically:
  - logs/audit.jsonl                lines older than retention_days
  - state/rate-limit-notes.jsonl    lines older than retention_days
  - state/observations.jsonl        lines older than retention_days
                                    (collector rotation handles size;
                                    this handles age)
  - state/reports.jsonl             lines older than retention_days
  - state/reminder-outcomes.jsonl   lines older than retention_days
                                    (L-16: these two used to grow
                                    unbounded — prune covered neither)

Unparseable lines are kept for the first UNPARSEABLE_DROP_PASSES
prune runs that see them (a torn concurrent append may still heal),
then dropped and counted in the result (L-16: previously kept
forever). Passes are tracked in state/prune-state.json.

Window note (L-16): the gate ledger self-prunes at 7 days
(LEDGER_PRUNE_SECONDS), deliberately shorter than this 30-day log
retention — friction decay should only see recent behaviour, while
audit/reports history stays answerable for a month. The divergence
is intentional, not drift.

Pending approvals, agenda, rejected, ledger are NOT pruned here.
Run manually or from a future scheduled job. Prints counts;
never deletes live (parseable, in-retention) data.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
from pathlib import Path

DEFAULT_RETENTION_DAYS = 30
UNPARSEABLE_DROP_PASSES = 3

_PRUNE_FILES = (
    ("logs/audit.jsonl", "audit"),
    ("state/rate-limit-notes.jsonl", "rate_limit_notes"),
    ("state/observations.jsonl", "observations"),
    ("state/reports.jsonl", "reports"),
    ("state/reminder-outcomes.jsonl", "reminder_outcomes"),
)


def _prune_jsonl_locked(path: Path, cutoff_ts: int,
                        drop_unparseable: bool = False) -> dict:
    result = {"removed": 0, "unparseable": 0, "dropped_unparseable": 0}
    if not path.is_file():
        return result
    kept: list[str] = []
    unparseable: list[str] = []
    try:
        # errors="replace": one invalid byte must not crash prune
        # (F-12 pattern); the damaged line becomes unparseable and
        # follows the N-pass rule below.
        lines = path.read_bytes().decode("utf-8", errors="replace").splitlines()
    except OSError:
        return result
    for line in lines:
        if not line.strip():
            continue
        try:
            ts = int(json.loads(line).get("ts", 0))
        except (ValueError, AttributeError, TypeError):
            unparseable.append(line)
            continue
        if ts >= cutoff_ts:
            kept.append(line)
        else:
            result["removed"] += 1
    result["unparseable"] = len(unparseable)
    if drop_unparseable:
        result["dropped_unparseable"] = len(unparseable)
    else:
        kept.extend(unparseable)
    if result["removed"] or result["dropped_unparseable"]:
        tmp = path.with_suffix(path.suffix + ".tmp")
        tmp.write_text("".join(l + "\n" for l in kept), encoding="utf-8")
        tmp.replace(path)
    return result


def _prune_jsonl(path: Path, cutoff_ts: int,
                 drop_unparseable: bool = False) -> dict:
    # Flock serialises concurrent prune runs (read+rewrite window);
    # appenders do not take this lock (accepted residual — the tmp
    # replace window is the same one this script always had).
    try:
        import fcntl
    except ImportError:  # non-POSIX fallback: proceed unlocked
        return _prune_jsonl_locked(path, cutoff_ts, drop_unparseable)
    lock_path = path.parent / (path.name + ".prune.lock")
    try:
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        with open(lock_path, "a+", encoding="utf-8") as fh:
            fcntl.flock(fh.fileno(), fcntl.LOCK_EX)
            return _prune_jsonl_locked(path, cutoff_ts, drop_unparseable)
    except OSError:
        return _prune_jsonl_locked(path, cutoff_ts, drop_unparseable)


def _load_passes(root: Path) -> dict:
    try:
        data = json.loads((root / "state" / "prune-state.json").read_text(
            encoding="utf-8"))
        passes = data.get("unparseable_passes") if isinstance(data, dict) else None
        return passes if isinstance(passes, dict) else {}
    except (OSError, ValueError):
        return {}


def _save_passes(root: Path, passes: dict) -> None:
    path = root / "state" / "prune-state.json"
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_suffix(".json.tmp")
        tmp.write_text(json.dumps({"unparseable_passes": passes},
                                  ensure_ascii=False) + "\n", encoding="utf-8")
        tmp.replace(path)
    except OSError:
        pass


def prune(root: Path, retention_days: int = DEFAULT_RETENTION_DAYS, now=time.time) -> dict:
    # H-09: line-one pause sentinel — prune rewrites logs; while paused
    # it must not touch state at all.
    if (root / "pause").exists():
        return {"paused": True, "retention_days": retention_days}
    cutoff = int(now()) - retention_days * 86400
    result = {}
    passes = _load_passes(root)
    changed = False
    dropped_total = 0
    for rel, key in _PRUNE_FILES:
        seen_before = int(passes.get(rel, 0) or 0)
        drop = seen_before >= UNPARSEABLE_DROP_PASSES - 1 and seen_before > 0
        stats = _prune_jsonl(root / rel, cutoff, drop_unparseable=drop)
        result[key] = stats["removed"]
        result[f"{key}_unparseable"] = stats["unparseable"]
        result[f"{key}_dropped_unparseable"] = stats["dropped_unparseable"]
        dropped_total += stats["dropped_unparseable"]
        if stats["unparseable"] and not stats["dropped_unparseable"]:
            new_passes = seen_before + 1
            if passes.get(rel) != new_passes:
                passes[rel] = new_passes
                changed = True
        elif rel in passes:
            del passes[rel]
            changed = True
    result["dropped_unparseable"] = dropped_total
    if changed:
        _save_passes(root, passes)
    result["retention_days"] = retention_days
    return result


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--retention-days", type=int, default=DEFAULT_RETENTION_DAYS)
    args = ap.parse_args(argv)
    print(json.dumps(prune(args.root, args.retention_days)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
