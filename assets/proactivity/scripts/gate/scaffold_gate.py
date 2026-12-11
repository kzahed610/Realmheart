#!/usr/bin/env python3
"""Scaffold gate (Phase 8 slice 13, SS5 consent classes).

The agent MUST run this before installing any hook, watcher,
cron job or webhook route it creates. Two locks, both required:
  1. class approval  (config/consent-classes.yaml, user-set)
  2. signal inventory (config/signal-inventory.yaml, hard
     allowlist; changes need explicit user action)
Verdicts: ALLOW (both locks pass), REFUSE_CLASS (known class,
not approved -> consult agenda), REFUSE_INVENTORY (source not
inventoried -> hard refuse), REFUSE_UNKNOWN (class unknown).
Every decision appends to the reports feed (kind=scaffold)
unless --simulate. Exit codes: 0 allow, 3 refuse-class,
4 refuse-inventory/unknown. This is an advisory gate enforced
by agent discipline + prompts; Hermes-level hard enforcement
is out of scope by design (see SS5).
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import reports as reports_mod  # noqa: E402


def load_classes(root: Path) -> dict:
    path = root / "config" / "consent-classes.yaml"
    classes: dict[str, dict] = {}
    current: str | None = None
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except (OSError, UnicodeDecodeError):
        return classes
    for raw in lines:
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        if raw.startswith("  ") and not raw.startswith("    ") \
                and stripped.endswith(":"):
            current = stripped[:-1].strip()
            classes[current] = {"approved": False}
            continue
        if current and stripped.startswith("approved:"):
            classes[current]["approved"] = \
                stripped.split(":", 1)[1].strip().lower() in ("true", "yes", "on")
    return classes


def load_inventory(root: Path) -> list[dict]:
    path = root / "config" / "signal-inventory.yaml"
    sources: list[dict] = []
    current: dict | None = None
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except (OSError, UnicodeDecodeError):
        return sources
    for raw in lines:
        stripped = raw.strip()
        if stripped.startswith("- kind:"):
            current = {"kind": stripped.split(":", 1)[1].strip().strip('"').strip("'")}
            sources.append(current)
        elif current is not None and stripped.startswith("selector:"):
            current["selector"] = \
                stripped.split(":", 1)[1].strip().strip('"').strip("'")
    return [s for s in sources if s.get("kind") and s.get("selector")]


def _matches(selector_pattern: str, selector: str) -> bool:
    if selector_pattern.endswith("*"):
        return selector.startswith(selector_pattern[:-1])
    return selector == selector_pattern


def evaluate(root: Path, cls: str, kind: str, selector: str) -> dict:
    classes = load_classes(root)
    if cls not in classes:
        return {"verdict": "REFUSE_UNKNOWN",
                "reason": f"unknown consent class: {cls}"}
    for src in load_inventory(root):
        if src["kind"] == kind and _matches(src["selector"], selector):
            break
    else:
        return {"verdict": "REFUSE_INVENTORY",
                "reason": f"source not in signal inventory: {kind}:{selector} "
                          "(inventory changes require explicit user action)"}
    if not classes[cls].get("approved"):
        return {"verdict": "REFUSE_CLASS",
                "reason": f"class not approved: {cls} "
                          "(propose as consult agenda instead)"}
    return {"verdict": "ALLOW",
            "reason": f"class approved and source inventoried: {cls} {kind}:{selector}"}


def run_gate(root: Path, cls: str, kind: str, selector: str,
             action: str = "install", detail: str = "",
             simulate: bool = False, now=time.time) -> dict:
    result = evaluate(root, cls, kind, selector)
    result.update({"ts": int(now()), "class": cls, "kind": kind,
                   "selector": selector, "action": action,
                   "simulate": simulate})
    if not simulate:
        title = {
            "ALLOW": f"Installed: {kind}:{selector}",
            "REFUSE_CLASS": f"Proposal needs approval ({cls})",
            "REFUSE_INVENTORY": f"Refused (not inventoried): {kind}:{selector}",
            "REFUSE_UNKNOWN": f"Refused (unknown class {cls})",
        }[result["verdict"]]
        reports_mod.append_report(
            root, "scaffold", title,
            detail or result["reason"],
            ref={"class": cls, "kind": kind, "selector": selector,
                 "verdict": result["verdict"], "action": action},
            now=now)
    return result


EXIT_CODES = {"ALLOW": 0, "REFUSE_CLASS": 3,
              "REFUSE_INVENTORY": 4, "REFUSE_UNKNOWN": 4}


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--class", dest="cls", required=True)
    ap.add_argument("--kind", required=True,
                    choices=["hypr_event", "cron_job", "webhook_route",
                             "path_watch"])
    ap.add_argument("--selector", required=True)
    ap.add_argument("--action", default="install",
                    choices=["install", "proposed"])
    ap.add_argument("--detail", default="")
    ap.add_argument("--simulate", action="store_true")
    args = ap.parse_args(argv)
    result = run_gate(args.root, args.cls, args.kind, args.selector,
                      action=args.action, detail=args.detail,
                      simulate=args.simulate)
    print(json.dumps(result, ensure_ascii=False))
    return EXIT_CODES[result["verdict"]]


if __name__ == "__main__":
    sys.exit(main())
