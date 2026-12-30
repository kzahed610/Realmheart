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
    """Shipped templates dir, resolved for both layouts (M-32).

    Repo layout: ``<repo>/assets/proactivity`` (parents[2]).
    Installed layout: the installer package lives under the prefix's
    site-packages while assets install to ``<prefix>/share/realmheart/
    assets/proactivity`` — walk ancestors looking for either shape so
    a packaged install never silently seeds zero templates.
    """
    here = Path(__file__).resolve()
    candidates = [here.parents[2] / "assets" / "proactivity"]
    # D-N02: bound the walk to the package's own install prefix
    # (parents[:5] reaches <prefix> in site-packages layouts and
    # ~/.local in user-site layouts) — climbing to $HOME or /
    # could silently pick an unrelated assets/proactivity tree.
    for ancestor in here.parents[:5]:
        candidates.append(ancestor / "share" / "realmheart" / "assets" / "proactivity")
        candidates.append(ancestor / "assets" / "proactivity")
    for candidate in candidates:
        if candidate.is_dir():
            return candidate
    return candidates[0]


def init_proactivity_tree(
    config_home: Path,
    templates_dir: Path | None = None,
    profile: str | None = None,
) -> dict:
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
            # L-20: never write through a symlink — a dangling or
            # outside-pointing link counts as existing user state.
            if dest.is_symlink() or dest.exists():
                report["kept_existing"].append(str(dest))
                continue
            # D-N03: symlinked PARENT components are never followed
            # either (mkdir/copy2 would write outside the tree).
            blocked = False
            probe = dest.parent
            while probe != root and probe.parent != probe:
                if probe.is_symlink():
                    blocked = True
                    break
                probe = probe.parent
            if blocked:
                report.setdefault("warnings", []).append(
                    f"symlinked parent skipped: {dest}")
                report["kept_existing"].append(str(dest))
                continue
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dest)
            report["copied"].append(str(dest))
    elif not tdir.exists():
        # M-32: a missing templates dir must surface, never silently
        # "succeed" with an empty tree (the installed-layout failure).
        report["warning"] = f"templates dir not found: {tdir}"
    if not report["copied"] and not report["kept_existing"]:
        report["warning"] = (
            "no proactivity templates were copied (templates dir: "
            f"{tdir}); runtime tree left empty except dirs/logs"
        )

    if profile is not None:
        from .hermes_profiles import write_recorded_profile

        profile_path = write_recorded_profile(Path(config_home), profile)
        report["profile"] = profile
        report["profile_path"] = str(profile_path)
    audit = root / "logs" / "audit.jsonl"
    if not audit.exists():
        audit.touch()
        report["created_files"].append(str(audit))
    return report
