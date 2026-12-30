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

Unparseable lines are kept until they have been seen in
UNPARSEABLE_DROP_PASSES prune runs (a torn concurrent append may
still heal), then dropped and counted in the result (L-16:
previously kept forever). Tracking is PER LINE (N-10: sha256 of
the line content, sightings counted per hash in
state/prune-state.json {"lines": {rel: {hash: count}}}) — a fresh
torn line in an old file gets its own grace passes instead of
being dropped on its first sighting. Legacy per-file counters
are discarded on migration (counts restart).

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
import hashlib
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


def _line_hash(line: str) -> str:
    return hashlib.sha256(line.encode("utf-8")).hexdigest()[:16]


def _prune_jsonl_locked(path: Path, cutoff_ts: int,
                        seen_counts: dict | None = None) -> tuple[dict, dict]:
    """Prune one file; returns (stats, present_counts) where
    present_counts maps line-hash -> sightings INCLUDING this pass
    for every unparseable line still present after this run."""
    result = {"removed": 0, "unparseable": 0, "dropped_unparseable": 0}
    present: dict[str, int] = {}
    if not path.is_file():
        return result, present
    kept: list[str] = []
    seen_counts = seen_counts or {}
    try:
        # errors="replace": one invalid byte must not crash prune
        # (F-12 pattern); the damaged line becomes unparseable and
        # follows the per-line N-pass rule below.
        lines = path.read_bytes().decode("utf-8", errors="replace").splitlines()
    except OSError:
        return result, present
    for line in lines:
        if not line.strip():
            continue
        try:
            ts = int(json.loads(line).get("ts", 0))
        except (ValueError, AttributeError, TypeError):
            # N-10: per-line sightings (not per-file passes) — a line
            # is dropped only on its UNPARSEABLE_DROP_PASSES-th
            # sighting, so fresh torn lines keep their own grace.
            h = _line_hash(line)
            n = int(seen_counts.get(h, 0) or 0) + 1
            present[h] = n
            result["unparseable"] += 1
            if n >= UNPARSEABLE_DROP_PASSES:
                result["dropped_unparseable"] += 1
            else:
                kept.append(line)
            continue
        if ts >= cutoff_ts:
            kept.append(line)
        else:
            result["removed"] += 1
    if result["removed"] or result["dropped_unparseable"]:
        tmp = path.with_suffix(path.suffix + ".tmp")
        tmp.write_text("".join(l + "\n" for l in kept), encoding="utf-8")
        tmp.replace(path)
    return result, present


def _prune_jsonl(path: Path, cutoff_ts: int,
                 seen_counts: dict | None = None) -> tuple[dict, dict]:
    # Flock serialises concurrent prune runs (read+rewrite window);
    # appenders do not take this lock (accepted residual — the tmp
    # replace window is the same one this script always had).
    try:
        import fcntl
    except ImportError:  # non-POSIX fallback: proceed unlocked
        return _prune_jsonl_locked(path, cutoff_ts, seen_counts)
    lock_path = path.parent / (path.name + ".prune.lock")
    try:
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        with open(lock_path, "a+", encoding="utf-8") as fh:
            fcntl.flock(fh.fileno(), fcntl.LOCK_EX)
            return _prune_jsonl_locked(path, cutoff_ts, seen_counts)
    except OSError:
        return _prune_jsonl_locked(path, cutoff_ts, seen_counts)


_MAX_TRACKED_LINES = 5000


def _load_passes(root: Path) -> dict:
    """Per-line sighting counts: {rel: {hash: count}}. Legacy
    per-file counters ({"unparseable_passes": {...}}) are discarded
    (counts restart — one grace cycle, documented in docstring)."""
    try:
        data = json.loads((root / "state" / "prune-state.json").read_text(
            encoding="utf-8"))
        lines = data.get("lines") if isinstance(data, dict) else None
        if not isinstance(lines, dict):
            return {}
        out: dict[str, dict] = {}
        for rel, per_file in lines.items():
            if isinstance(per_file, dict):
                out[str(rel)] = {
                    str(k): int(v) for k, v in per_file.items()
                    if isinstance(v, (int, float)) and not isinstance(v, bool)}
        return out
    except (OSError, ValueError):
        return {}


def _save_passes(root: Path, passes: dict) -> None:
    path = root / "state" / "prune-state.json"
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_suffix(".json.tmp")
        tmp.write_text(json.dumps({"lines": passes},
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
        stats, present = _prune_jsonl(root / rel, cutoff,
                                      passes.get(rel) or {})
        result[key] = stats["removed"]
        result[f"{key}_unparseable"] = stats["unparseable"]
        result[f"{key}_dropped_unparseable"] = stats["dropped_unparseable"]
        dropped_total += stats["dropped_unparseable"]
        if present:
            if passes.get(rel) != present:
                passes[rel] = present
                changed = True
        elif rel in passes:
            del passes[rel]
            changed = True
    # Bound state size: evict oldest-tracked lines beyond the cap.
    total = sum(len(v) for v in passes.values())
    if total > _MAX_TRACKED_LINES:
        changed = True
        excess = total - _MAX_TRACKED_LINES
        for rel in list(passes):
            per_file = passes[rel]
            for h in list(per_file):
                if excess <= 0:
                    break
                del per_file[h]
                excess -= 1
            if not per_file:
                del passes[rel]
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
