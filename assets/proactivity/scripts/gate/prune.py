#!/usr/bin/env python3
"""Retention prune (Phase 8 slice 8).

Ages out old records deterministically:
  - logs/audit.jsonl          lines older than retention_days
  - state/rate-limit-notes.jsonl  lines older than retention_days
  - state/observations.jsonl  lines older than retention_days
                              (collector rotation handles size;
                              this handles age)
Pending approvals, agenda, rejected, ledger are NOT pruned
(ledger self-prunes on gate writes). Run manually or from a
future scheduled job. Prints counts; never deletes live data.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
from pathlib import Path

DEFAULT_RETENTION_DAYS = 30


def _prune_jsonl(path: Path, cutoff_ts: int) -> int:
    if not path.is_file():
        return 0
    kept: list[str] = []
    removed = 0
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError:
        return 0
    for line in lines:
        if not line.strip():
            continue
        try:
            ts = int(json.loads(line).get("ts", 0))
        except (ValueError, AttributeError, TypeError):
            kept.append(line)  # unparseable: keep (never delete blind)
            continue
        if ts >= cutoff_ts:
            kept.append(line)
        else:
            removed += 1
    if removed:
        tmp = path.with_suffix(path.suffix + ".tmp")
        tmp.write_text("".join(l + "\n" for l in kept), encoding="utf-8")
        tmp.replace(path)
    return removed


def prune(root: Path, retention_days: int = DEFAULT_RETENTION_DAYS, now=time.time) -> dict:
    # H-09: line-one pause sentinel — prune rewrites logs; while paused
    # it must not touch state at all.
    if (root / "pause").exists():
        return {"paused": True, "retention_days": retention_days}
    cutoff = int(now()) - retention_days * 86400
    result = {}
    for rel, key in (("logs/audit.jsonl", "audit"),
                     ("state/rate-limit-notes.jsonl", "rate_limit_notes"),
                     ("state/observations.jsonl", "observations")):
        result[key] = _prune_jsonl(root / rel, cutoff)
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
