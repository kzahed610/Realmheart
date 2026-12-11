#!/usr/bin/env python3
"""Routine sweep (Phase 8 slice 5b) — metadata-only dig-in.

Walks the user's home (top levels only) collecting NAMES,
mtimes and counts — never file contents, never follows
symlinks, never reads shell/browser history. Denylist is
enforced INSIDE this script before anything is recorded:
denied paths contribute a count only; their names never
enter the digest. Built-in hard skips (.env*, *secret*,
*password*, *credential*, .ssh, .gnupg) apply even with an
empty user denylist.

Output digest (state/routine-digest.json):
  hour_histogram[24], per-directory aggregates (depth<=2),
  top extensions, totals, skipped-denied count.

Run on demand during onboarding only. Nothing schedules this.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
import time
from pathlib import Path

BUILTIN_SKIP_PATTERNS = [
    r"(^|/)\.env(\..*)?$",
    r"secret",
    r"password",
    r"credential",
    r"(^|/)\.ssh(/|$)",
    r"(^|/)\.gnupg(/|$)",
]


def load_deny_patterns(root: Path) -> list[str]:
    cfg = root / "config" / "denylist.yaml"
    patterns: list[str] = []
    if not cfg.is_file():
        return patterns
    current = False
    for raw in cfg.read_text(encoding="utf-8").splitlines():
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        if stripped.startswith("- ") and current:
            item = stripped[2:].strip()
            if len(item) >= 2 and item[0] == '"' and item[-1] == '"':
                item = item[1:-1].replace("\\\\", "\\")
            elif len(item) >= 2 and item[0] == "'" and item[-1] == "'":
                item = item[1:-1]
            patterns.append(item)
            continue
        if ":" in stripped:
            current = stripped.partition(":")[0].strip() == "deny_path_patterns"
    return patterns


def _matches(patterns: list[str], rel: str) -> bool:
    for pat in patterns:
        try:
            if re.search(pat, rel, re.IGNORECASE):
                return True
        except re.error:
            if pat.lower() in rel.lower():
                return True
    return False


def sweep(scan_root: Path, deny_patterns: list[str], max_depth: int = 2,
          max_entries: int = 20000, now=time.time) -> dict:
    patterns = BUILTIN_SKIP_PATTERNS + list(deny_patterns)
    histogram = [0] * 24
    ext_counts: dict[str, int] = {}
    dirs: dict[str, dict] = {}
    totals = {"files": 0, "dirs": 0, "skipped_denied": 0,
              "skipped_symlink": 0, "errors": 0}
    scanned = 0

    def record_file(parent_rel: str, name: str, mtime: float) -> None:
        totals["files"] += 1
        hour = time.localtime(mtime).tm_hour
        histogram[hour] += 1
        suffix = Path(name).suffix.lower() or "[none]"
        ext_counts[suffix] = ext_counts.get(suffix, 0) + 1
        agg = dirs.setdefault(parent_rel, {"path": parent_rel, "files": 0,
                                           "newest": 0, "oldest": 0})
        agg["files"] += 1
        agg["newest"] = max(agg["newest"], int(mtime))
        agg["oldest"] = int(mtime) if agg["oldest"] == 0 else min(agg["oldest"], int(mtime))

    def walk(dir_path: Path, rel: str, depth: int) -> None:
        nonlocal scanned
        if scanned > max_entries:
            return
        try:
            entries = sorted(os.scandir(dir_path), key=lambda e: e.name)
        except OSError:
            totals["errors"] += 1
            return
        for entry in entries:
            if scanned > max_entries:
                return
            scanned += 1
            child_rel = entry.name if not rel else f"{rel}/{entry.name}"
            # Denylist first: denied names are never recorded.
            if _matches(patterns, child_rel):
                totals["skipped_denied"] += 1
                continue
            try:
                if entry.is_symlink():
                    totals["skipped_symlink"] += 1
                    continue
                if entry.is_dir(follow_symlinks=False):
                    totals["dirs"] += 1
                    if depth < max_depth:
                        walk(Path(entry.path), child_rel, depth + 1)
                    continue
                if entry.is_file(follow_symlinks=False):
                    record_file(rel, entry.name, entry.stat(follow_symlinks=False).st_mtime)
            except OSError:
                totals["errors"] += 1

    walk(scan_root, "", 0)
    top_ext = sorted(ext_counts.items(), key=lambda kv: (-kv[1], kv[0]))[:5]
    return {
        "generated_at": int(now()),
        "scan_root": str(scan_root),
        "totals": totals,
        "hour_histogram": histogram,
        "top_extensions": [{"ext": e, "count": c} for e, c in top_ext],
        "dirs": [dirs[k] for k in sorted(dirs)],
    }


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--scan-root", type=Path, default=Path.home())
    ap.add_argument("--out", type=Path, default=None)
    ap.add_argument("--max-depth", type=int, default=2)
    args = ap.parse_args(argv)

    # H-09: line-one pause sentinel. The sweep walks the home tree;
    # while paused it must not run at all. (Read-only exceptions that
    # stay available while paused: gate/heartbeat/briefing audit-only
    # drops, friction/reports/simulate/agenda reads — nothing that
    # senses, marks, or rewrites state.)
    if (args.root / "pause").exists():
        print("refused: proactivity paused", file=sys.stderr)
        return 2
    digest = sweep(args.scan_root, load_deny_patterns(args.root),
                   max_depth=args.max_depth)
    out = args.out or (args.root / "state" / "routine-digest.json")
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_suffix(out.suffix + ".tmp")
    tmp.write_text(json.dumps(digest, ensure_ascii=False, indent=1) + "\n", encoding="utf-8")
    tmp.replace(out)
    print(f"digest -> {out} (files={digest['totals']['files']} "
          f"skipped_denied={digest['totals']['skipped_denied']})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
