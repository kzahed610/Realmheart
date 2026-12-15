"""Hermes profile detection + proactivity profile choice (hardening).

Hermes supports multiple profiles: the default profile lives at
``$HERMES_HOME`` (``~/.hermes``) itself, named profiles at
``$HERMES_HOME/profiles/<name>/``. Proactivity (cron jobs, the
companion plugin) must target ONE profile consistently or installs
collide across profiles. The installer detects what exists, picks
``default`` unless the user overrides (``--proactivity-profile`` or
an interactive prompt), and records the choice at
``<proactivity_root>/state/proactivity-profile.txt`` where the
onboarding wizard and later installs/uninstalls read it back.
"""

from __future__ import annotations

import os
from dataclasses import dataclass
from pathlib import Path
from typing import Callable

DEFAULT_PROFILE = "default"


@dataclass(frozen=True)
class HermesProfile:
    name: str
    home: Path
    is_default: bool = False


def hermes_root(home: Path) -> Path:
    """Root Hermes home for a user home dir (honors $HERMES_HOME)."""
    override = os.environ.get("HERMES_HOME", "").strip()
    if override:
        return Path(override).expanduser()
    return Path(home) / ".hermes"


def hermes_home_for_name(root: Path, name: str) -> Path:
    if name == DEFAULT_PROFILE:
        return Path(root)
    return Path(root) / "profiles" / name


def detect_profiles(home: Path, root: Path | None = None) -> list[HermesProfile]:
    """Default profile first, then named profiles by directory order.

    A named profile is a ``profiles/<name>/`` directory containing a
    ``config.yaml`` (the marker Hermes itself writes per profile);
    stray directories are ignored so half-created leftovers never
    become selectable.
    """
    root = Path(root) if root is not None else hermes_root(home)
    detected = [HermesProfile(DEFAULT_PROFILE, root, is_default=True)]
    profiles_dir = root / "profiles"
    if profiles_dir.is_dir():
        for child in sorted(profiles_dir.iterdir(), key=lambda p: p.name):
            if not child.is_dir() or child.name == DEFAULT_PROFILE:
                continue
            if (child / "config.yaml").is_file():
                detected.append(HermesProfile(child.name, child))
    return detected


def resolve_profile_choice(
    requested: str | None, detected: list[HermesProfile]
) -> HermesProfile:
    """Validate an explicit choice or fall back to the default."""
    if requested is None or requested == "":
        for profile in detected:
            if profile.is_default:
                return profile
        return detected[0]
    for profile in detected:
        if profile.name == requested:
            return profile
    available = ", ".join(p.name for p in detected)
    raise ValueError(
        f"unknown Hermes profile {requested!r}; available: {available}"
    )


def choose_profile(
    detected: list[HermesProfile],
    requested: str | None = None,
    *,
    interactive: bool = False,
    input_fn: Callable[[str], str] | None = None,
) -> HermesProfile:
    """Resolve the proactivity profile: explicit > prompt > default."""
    if requested is not None:
        return resolve_profile_choice(requested, detected)
    if interactive and input_fn is not None and len(detected) > 1:
        names = ", ".join(p.name for p in detected)
        for _ in range(5):
            answer = input_fn(
                f"Hermes profile for proactivity [{DEFAULT_PROFILE}] "
                f"(available: {names}): "
            ).strip()
            if not answer:
                return resolve_profile_choice(None, detected)
            try:
                return resolve_profile_choice(answer, detected)
            except ValueError:
                print(f"Unknown profile {answer!r}; available: {names}")
    return resolve_profile_choice(None, detected)


def profile_cli_args(profile: HermesProfile) -> list[str]:
    """Hermes global profile args for a subprocess invocation.

    The default profile is selected by omitting the flag entirely:
    ``--profile default`` falls through to the sticky
    ``active_profile`` in Hermes' own pre-parse, which could silently
    retarget a different profile than the installer chose.
    """
    if profile.is_default or profile.name == DEFAULT_PROFILE:
        return []
    return ["--profile", profile.name]


def recorded_profile_name(config_home: Path) -> str:
    """Profile recorded by a previous install (default when absent)."""
    from .proactivity_init import proactivity_root

    path = proactivity_root(Path(config_home)) / "state" / "proactivity-profile.txt"
    try:
        text = path.read_text(encoding="utf-8").strip()
    except (OSError, UnicodeDecodeError):
        return DEFAULT_PROFILE
    return text or DEFAULT_PROFILE


def write_recorded_profile(config_home: Path, name: str) -> Path:
    from .proactivity_init import proactivity_root

    root = proactivity_root(Path(config_home)) / "state"
    root.mkdir(parents=True, exist_ok=True)
    path = root / "proactivity-profile.txt"
    path.write_text(name + "\n", encoding="utf-8")
    return path
