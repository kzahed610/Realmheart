#!/usr/bin/env python3
"""Simulate replay (Phase 8 slice 14, SS12).

Re-runs recorded pending events through TODAY's gate rules
(tier 0 only; the model tier is never consulted in simulate)
and reports what would have fired. Tune sensitivity without
living through false alarms. Replay passes
audit_simulate=False: re-judging history writes NO audit
lines and touches no state (round-53).
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gate_route  # noqa: E402
import reports as reports_mod  # noqa: E402


def run_replay(root: Path, simulate_gate=None, now=time.time,
               limit: int = 200) -> dict:
    process = simulate_gate or gate_route.process
    try:
        pending = json.loads(
            (root / "state" / "pending-approvals.json").read_text(
                encoding="utf-8"))
    except (OSError, ValueError, UnicodeDecodeError):
        pending = []
    if not isinstance(pending, list):
        pending = []
    counts: dict[str, int] = {}
    by_reason: dict[str, int] = {}
    for entry in pending[-limit:]:
        if not isinstance(entry, dict):
            continue
        payload = {"route": str(entry.get("route") or "replay"),
                   "title": str(entry.get("title") or ""),
                   "body": str(entry.get("body") or ""),
                   "urgency": entry.get("urgency", "normal")}
        verdict = process(payload, root, simulate=True, now=now,
                          audit_simulate=False)
        v = verdict.get("verdict", "?") if isinstance(verdict, dict) else "?"
        r = verdict.get("reason", "") if isinstance(verdict, dict) else ""
        counts[v] = counts.get(v, 0) + 1
        if r:
            by_reason[r] = by_reason.get(r, 0) + 1
    return {"ts": int(now()), "replayed": sum(counts.values()),
            "verdicts": counts, "reasons": by_reason}


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--to-reports", action="store_true",
                    help="append a summary entry to the reports feed")
    args = ap.parse_args(argv)
    summary = run_replay(args.root)
    print(json.dumps(summary, ensure_ascii=False))
    # N-06: --to-reports is a write; refuse it while paused
    # (reports.append_report guards too — this keeps intent loud).
    if args.to_reports and (args.root / "pause").exists():
        print("paused: not appending to reports", file=sys.stderr)
        return 0
    if args.to_reports:
        reports_mod.append_report(
            args.root, "simulate",
            f"Replay: {summary['replayed']} events re-judged",
            json.dumps(summary["verdicts"], ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
