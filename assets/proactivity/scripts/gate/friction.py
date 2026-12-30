#!/usr/bin/env python3
"""Friction ledger (Phase 8 slice 14, SS12 passive labeling).

Labeling semantics (L-16, explicit amendment): this derivation is
EXPLICIT-SIGNAL ONLY. "shown" = ledger PASS entries; "dismissed" =
explicit never-again entries in rejected.json. §12's acted/ignored
passive inference is NOT implemented — the Python tier has no
reliable "user acted on this card" signal to infer from (reminder
outcomes are tallied below but never joined to routes). The decay
therefore reacts to the bluntest signal only; anything stronger
needs a widget-side acted/dismissed tap record first.

Window note (L-16): the ledger window here is the gate's 7-day
self-prune (LEDGER_PRUNE_SECONDS), deliberately shorter than the
30-day log retention in prune.py — decay math sees recent behaviour
only, while audit history stays answerable for a month. Intentional
divergence, documented in both places.

Derives per-route shown/dismissed stats from records that
already exist (gate ledger PASS entries + rejected.json
never-again entries) plus reminder outcome tallies. A route
dismissed >= decay_ratio of the time over >= decay_min_shown
shown cards is DECAYED: the gate stops interrupting with its
cards and sinks them to the reports feed instead (still
recorded in pending — never lost, just quiet).

This module is the pure derivation; gate_route applies the
sink at card-delivery time using the same math on its
in-memory copies. CLI writes the derived cache
(state/friction-ledger.json) and prints it.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))


def _read_json(path: Path, default):
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError, UnicodeDecodeError):
        return default
    return data


def friction_params(rules: dict) -> tuple[float, int]:
    block = rules.get("friction", {}) if isinstance(rules, dict) else {}
    try:
        ratio = float(block.get("decay_ratio", 0.8))
    except (TypeError, ValueError):
        ratio = 0.8
    try:
        min_shown = int(block.get("decay_min_shown", 5))
    except (TypeError, ValueError):
        min_shown = 5
    return min(1.0, max(0.0, ratio)), max(1, min_shown)


def route_stats(ledger_entries: list, rejected_entries: list,
                ratio: float, min_shown: int) -> dict:
    shown: dict[str, int] = {}
    for e in ledger_entries:
        if isinstance(e, dict) and e.get("verdict") == "PASS":
            route = str(e.get("route") or "?")
            shown[route] = shown.get(route, 0) + 1
    dismissed: dict[str, int] = {}
    for e in rejected_entries:
        if isinstance(e, dict) and e.get("route"):
            route = str(e["route"])
            dismissed[route] = dismissed.get(route, 0) + 1
    stats: dict[str, dict] = {}
    for route in sorted(set(shown) | set(dismissed)):
        s = shown.get(route, 0)
        d = dismissed.get(route, 0)
        r = (d / s) if s else 0.0
        stats[route] = {
            "shown": s, "dismissed": d, "ratio": round(r, 3),
            "decayed": s >= min_shown and r >= ratio,
        }
    return stats


EXEMPT_ROUTES = {"reminder", "circuit-breaker"}


def compute_friction(root: Path, rules: dict | None = None,
                     now=time.time) -> dict:
    if rules is None:
        import gate_route

        rules = gate_route.load_rules(root)
    ratio, min_shown = friction_params(rules)
    ledger = _read_json(root / "state" / "ledger.json", [])
    ledger = ledger if isinstance(ledger, list) else []
    # Same 7-day prune window the gate applies in-memory, so
    # CLI stats and the live sink agree (round-53).
    try:
        import gate_route as _gate

        _window = _gate.LEDGER_PRUNE_SECONDS
    except Exception:
        _window = 7 * 24 * 3600
    _now_ts = int(now())

    def _entry_ts(entry) -> int:
        try:
            return int(entry.get("ts", 0))
        except (TypeError, ValueError, AttributeError):
            return 0

    ledger = [e for e in ledger
              if isinstance(e, dict) and _now_ts - _entry_ts(e) <= _window]
    rejected = _read_json(root / "state" / "rejected.json", [])
    rejected = rejected if isinstance(rejected, list) else []
    outcomes = {"done": 0, "absent": 0, "ambiguous": 0, "unverifiable": 0}
    path = root / "state" / "reminder-outcomes.jsonl"
    if path.is_file():
        try:
            for line in path.read_text(encoding="utf-8").splitlines():
                try:
                    obj = json.loads(line)
                except ValueError:
                    continue
                if isinstance(obj, dict) and obj.get("outcome") in outcomes:
                    outcomes[obj["outcome"]] += 1
        except (OSError, UnicodeDecodeError):
            pass
    return {
        "ts": int(now()),
        "decay_ratio": ratio,
        "decay_min_shown": min_shown,
        "routes": route_stats(ledger, rejected, ratio, min_shown),
        "reminder_outcomes": outcomes,
    }


def write_cache(root: Path, stats: dict) -> None:
    path = root / "state" / "friction-ledger.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(stats, ensure_ascii=False) + "\n", encoding="utf-8")
    tmp.replace(path)


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    args = ap.parse_args(argv)
    stats = compute_friction(args.root)
    # N-06: while paused, compute/read is fine but never write cache.
    if (args.root / "pause").exists():
        stats["paused"] = True
        print(json.dumps(stats, ensure_ascii=False))
        return 0
    write_cache(args.root, stats)
    print(json.dumps(stats, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
