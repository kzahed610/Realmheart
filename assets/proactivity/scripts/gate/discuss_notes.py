#!/usr/bin/env python3
"""Discuss-notes store for incremental heartbeat mining (owner
direction 2026-12-30).

Normal heartbeat wakes may read bounded slices of recently-updated
Hermes sessions and extract discuss-worthy material (mentions, open
questions, preferences, dropped threads). Survivors land HERE — a
separate store from agendas — so noticing something never silently
turns it into a work task. Runtime file: state/discuss-notes.jsonl,
one bounded JSON object per line {ts, title, why, source, hash}.

Semantics: append refuses while the pause sentinel exists and drops
denylist-matching titles (backstop; the checker already filters
denied sessions). Exact-title duplicates refuse. Nothing surfaces
from this store on its own — the heartbeat agent may mention at
most one relevant/time-sensitive note inside its single card.
"""

from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import os
import sys
import time
from pathlib import Path


def _clean(value, cap: int) -> str:
    return " ".join(str(value or "").split())[:cap]


def notes_path(root: Path) -> Path:
    return root / "state" / "discuss-notes.jsonl"


def _load_title_denylist(root: Path) -> list[str]:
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


def list_notes(root: Path, limit: int = 50) -> list[dict]:
    """Bounded tolerant read (corrupt lines skipped, never fatal)."""
    path = notes_path(root)
    try:
        text = path.read_bytes().decode("utf-8", errors="replace")
    except OSError:
        return []
    out: list[dict] = []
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
    return out[-limit:] if limit > 0 else out


def append_note(root: Path, title: str, why: str = "", source: str = "",
                now=time.time) -> dict:
    """Append one bounded discuss note under flock.

    Refuses while paused, on empty/denylisted titles, and on exact
    normalized-title duplicates already in the store."""
    if (root / "pause").exists():
        return {"recorded": False, "reason": "paused"}
    title = _clean(title, 80)
    if not title:
        return {"recorded": False, "reason": "title_required"}
    if any(s in title.lower() for s in _load_title_denylist(root)):
        return {"recorded": False, "reason": "denylisted_title"}
    digest = hashlib.sha256(title.lower().encode("utf-8")).hexdigest()[:12]
    path = notes_path(root)
    lock_path = root / "state" / "discuss-notes.jsonl.lock"
    try:
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        lock_fh = open(lock_path, "a+")
    except OSError as exc:
        return {"recorded": False, "reason": f"lock_failed:{type(exc).__name__}"}
    try:
        fcntl.flock(lock_fh.fileno(), fcntl.LOCK_EX)
        if any(str(n.get("hash", "")) == digest for n in list_notes(root, limit=0)):
            return {"recorded": False, "reason": "duplicate"}
        record = {
            "ts": int(now()),
            "title": title,
            "why": _clean(why, 200),
            "source": _clean(source, 120),
            "hash": digest,
        }
        with path.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(record, ensure_ascii=False) + "\n")
        return {"recorded": True, "hash": digest}
    except OSError as exc:
        return {"recorded": False, "reason": f"write_failed:{type(exc).__name__}"}
    finally:
        try:
            fcntl.flock(lock_fh.fileno(), fcntl.LOCK_UN)
            lock_fh.close()
        except OSError:
            pass


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    sub = ap.add_subparsers(dest="cmd", required=True)
    p_add = sub.add_parser("append")
    p_add.add_argument("--title", required=True)
    p_add.add_argument("--why", default="")
    p_add.add_argument("--source", default="")
    p_list = sub.add_parser("list")
    p_list.add_argument("--limit", type=int, default=50)
    args = ap.parse_args(argv)
    if args.cmd == "append":
        result = append_note(args.root, args.title, args.why, args.source)
        print(json.dumps(result, ensure_ascii=False))
        return 0 if result.get("recorded") else 2
    print(json.dumps(list_notes(args.root, args.limit), ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
