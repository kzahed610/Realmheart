"""Proactivity runtime tree initializer (Phase 8 slice 1).

Creates ``<config_home>/realmheart/proactivity/`` from the shipped
templates (``assets/proactivity/`` in the repo) with copy-if-absent
semantics: existing user files (edited configs, state, logs) are
NEVER overwritten. Creates an empty ``logs/audit.jsonl`` if absent.
Deliberately does NOT create the ``pause`` sentinel (absence means
not paused) and does NOT start anything — no jobs, no heartbeats.
The runtime tree lives outside the repo and outside the Hermes
install tree, so neither git nor ``hermes update`` can touch it.
"""

from __future__ import annotations

import shutil
from pathlib import Path

SUBDIRS = (
    "config",
    "state",
    "memory",
    "memory/session-handoffs",
    "scripts",
    "logs",
)


def proactivity_root(config_home: Path) -> Path:
    """Runtime root for a given XDG config home."""
    return Path(config_home) / "realmheart" / "proactivity"


def default_templates_dir() -> Path:
    """Shipped templates dir (repo ``assets/proactivity/``)."""
    return Path(__file__).resolve().parents[2] / "assets" / "proactivity"


def init_proactivity_tree(config_home: Path, templates_dir: Path | None = None) -> dict:
    """Create the runtime tree, copying templates copy-if-absent.

    Returns a report dict: root, created_dirs, copied,
    kept_existing, created_files (all string paths).
    """
    root = proactivity_root(config_home)
    report: dict = {
        "root": str(root),
        "created_dirs": [],
        "copied": [],
        "kept_existing": [],
        "created_files": [],
    }
    for sub in SUBDIRS:
        d = root / sub
        if not d.exists():
            d.mkdir(parents=True, exist_ok=True)
            report["created_dirs"].append(str(d))

    tdir = Path(templates_dir) if templates_dir is not None else default_templates_dir()
    if tdir.is_dir():
        for src in sorted(tdir.rglob("*")):
            if not src.is_file():
                continue
            rel = src.relative_to(tdir)
            if rel.parts and rel.parts[0] == "logs":
                continue  # audit log is runtime-created, never templated
            if "__pycache__" in rel.parts or src.suffix == ".pyc":
                continue  # bytecode is never a template
            dest = root / rel
            if dest.exists():
                report["kept_existing"].append(str(dest))
            else:
                dest.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(src, dest)
                report["copied"].append(str(dest))

    audit = root / "logs" / "audit.jsonl"
    if not audit.exists():
        audit.touch()
        report["created_files"].append(str(audit))
    return report
