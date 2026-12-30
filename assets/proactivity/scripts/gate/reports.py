#!/usr/bin/env python3
"""Reports backend (Phase 8 slice 13): the non-urgent feed.

Everything that isn't urgent lands here for the user to browse
in free time (widget Reports tab, UI phase): scaffold installs
and refusals (§5), and later friction digests/outcome summaries.
Append-only JSONL at state/reports.jsonl:
{ts, kind, title, detail, ref}. Readers tolerate corrupt lines.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
from pathlib import Path


def append_report(root: Path, kind: str, title: str, detail: str = "",
                  ref: dict | None = None, now=time.time) -> dict:
    entry = {"ts": int(now()), "kind": str(kind)[:32],
             "title": str(title)[:200], "detail": str(detail)[:500],
             "ref": ref if isinstance(ref, dict) else {}}
    # N-06: pause sentinel — never write while paused (most callers
    # pre-check; direct callers may not). Entry returned unwritten.
    if (root / "pause").exists():
        return entry
    state = root / "state"
    state.mkdir(parents=True, exist_ok=True)
    with (state / "reports.jsonl").open("a", encoding="utf-8") as fh:
        fh.write(json.dumps(entry, ensure_ascii=False) + "\n")
    return entry


def list_reports(root: Path, kind: str | None = None,
                 limit: int = 50) -> tuple[list[dict], int]:
    path = root / "state" / "reports.jsonl"
    if not path.is_file():
        return [], 0
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except (OSError, UnicodeDecodeError):
        return [], 0
    entries: list[dict] = []
    corrupt = 0
    for line in lines:
        if not line.strip():
            continue
        try:
            obj = json.loads(line)
        except ValueError:
            corrupt += 1
            continue
        if not isinstance(obj, dict):
            corrupt += 1
            continue
        if kind and obj.get("kind") != kind:
            continue
        entries.append(obj)
    return entries[-max(1, limit):], corrupt


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--kind", default=None)
    ap.add_argument("--limit", type=int, default=50)
    args = ap.parse_args(argv)
    if args.list:
        entries, corrupt = list_reports(args.root, kind=args.kind,
                                         limit=args.limit)
        for e in entries:
            print(json.dumps(e, ensure_ascii=False))
        if corrupt:
            print(f"# {corrupt} corrupt line(s) skipped", file=sys.stderr)
        return 0
    ap.print_help()
    return 2


if __name__ == "__main__":
    sys.exit(main())
