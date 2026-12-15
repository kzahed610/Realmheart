"""Installer-only behavior registry keyed by shared stable component IDs."""
from __future__ import annotations

import os
import shutil
import stat
import subprocess
from dataclasses import dataclass, replace
from pathlib import Path
from typing import Any, Callable

from realmheart_maintenance.manifest import ManifestError, ManifestRegistry
from ..models import ComponentResult
from .models import HandlerStepResult

InstallCallable = Callable[[Any], ComponentResult]
VerifyCallable = Callable[[Any, ComponentResult], ComponentResult]
RollbackCallable = Callable[[Any, ComponentResult], HandlerStepResult]


@dataclass(frozen=True)
class InstallerComponentBinding:
    component_id: str
    install: InstallCallable
    verify_extra: VerifyCallable | None = None
    rollback: RollbackCallable | None = None


class InstallerBindingRegistry:
    def __init__(self, bindings: tuple[InstallerComponentBinding, ...] = ()) -> None:
        self._bindings: dict[str, InstallerComponentBinding] = {}
        for binding in bindings:
            if binding.component_id in self._bindings:
                raise ManifestError(f"duplicate installer binding: {binding.component_id}")
            self._bindings[binding.component_id] = binding

    def get(self, component_id: str) -> InstallerComponentBinding | None:
        return self._bindings.get(component_id)

    def validate(self, manifest: ManifestRegistry) -> None:
        missing = sorted(
            component.id for component in manifest.components.values()
            if component.requires_installer_binding and component.id not in self._bindings
        )
        if missing:
            raise ManifestError("required installer binding(s) missing: " + ", ".join(missing))
        unknown = sorted(set(self._bindings) - set(manifest.components))
        if unknown:
            raise ManifestError("installer binding(s) reference unknown component: " + ", ".join(unknown))


def _phase12_binding(component_id: str) -> InstallerComponentBinding:
    """Create the special-behavior binding for one canonical component.

    The manifest marks these components because generic artifact/service commit
    alone is insufficient. Their actual implementation now lives in the Phase-12
    handler layer rather than the old fail-closed reservation stub.
    """

    def install(context: Any) -> ComponentResult:
        from .handlers import ComponentHandlerContext, install_component
        if not isinstance(context, ComponentHandlerContext):
            raise TypeError(f"{component_id} requires a Phase-12 ComponentHandlerContext")
        if context.spec.component.id != component_id:
            raise ValueError(
                f"installer binding for {component_id} received context for {context.spec.component.id}"
            )
        return install_component(context)

    def rollback(context: Any, result: ComponentResult) -> HandlerStepResult:
        from .handlers import ComponentHandlerContext, rollback_component
        if not isinstance(context, ComponentHandlerContext):
            raise TypeError(f"{component_id} requires a Phase-12 ComponentHandlerContext")
        return rollback_component(context, result)

    return InstallerComponentBinding(component_id, install, rollback=rollback)


def _find_hermes() -> str | None:
    """Locate the hermes binary with planting resistance.

    `shutil.which` alone trusts the first PATH match; an attacker-
    writable directory ahead on PATH could plant a fake `hermes`.
    Accept only an absolute, user/right-owned, non-group/world-
    writable executable. Ownership/writability are checked on the
    *resolved* target and its parent (the object actually executed,
    returned below), and — when the PATH candidate is absolute — on
    the candidate's own parent directory as well, so a group/world-
    writable PATH entry is rejected even before resolution. A
    symlink swap between check and execution (same-uid attacker)
    remains a theoretical TOCTOU window. Anything failing a check
    is treated as absent (the caller records an honest warning
    instead of executing it).
    """
    candidate = shutil.which("hermes")
    if not candidate:
        return None
    path = Path(candidate)
    try:
        resolved = path.resolve(strict=True)
        if not resolved.is_absolute() or not resolved.is_file():
            return None
        allowed_uids = {os.getuid(), 0}
        checked_paths = [resolved, resolved.parent]
        if path.is_absolute():
            # L-19: the PATH entry that produced the candidate must
            # itself be user/root-owned and not group/world-writable.
            checked_paths.append(path.parent)
        for checked in checked_paths:
            info = checked.stat()
            if info.st_uid not in allowed_uids:
                return None
            if info.st_mode & (stat.S_IWGRP | stat.S_IWOTH):
                return None
        if not os.access(resolved, os.X_OK):
            return None
    except OSError:
        return None
    return str(resolved)


def _run_hermes_plugin_command(hermes: str, verb: str) -> tuple[bool, str]:
    """Bounded best-effort `hermes plugins <verb> realmheart-companion`.

    Returns (ok, detail). Never raises: the companion plugin files are
    already installed by the generic engine at this point, so an enable
    failure degrades to a recorded warning, not an install failure.
    """
    # Target the profile recorded at install time (default = no
    # flag; --profile default would fall through to the sticky
    # active_profile in Hermes' own pre-parse).
    from ..hermes_profiles import (
        DEFAULT_PROFILE,
        recorded_profile_name,
    )

    profile_args: list[str] = []
    try:
        recorded = recorded_profile_name(_proactivity_config_home())
    except Exception:  # best-effort: bindings never fail the install
        recorded = DEFAULT_PROFILE
    if recorded != DEFAULT_PROFILE:
        profile_args = ["--profile", recorded]
    try:
        completed = subprocess.run(
            [hermes, *profile_args, "plugins", verb, "realmheart-companion"],
            capture_output=True, text=True, timeout=30, check=False,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        return False, f"hermes plugins {verb} could not run: {exc}"
    output = (completed.stdout or "") + (completed.stderr or "")
    detail = output.strip()[-512:]
    if completed.returncode != 0:
        return False, detail or f"hermes plugins {verb} exited {completed.returncode}"
    return True, detail




def _proactivity_config_home() -> Path:
    """XDG config home (same rule the proactivity scripts use)."""
    import os as _os

    cfg = _os.environ.get("XDG_CONFIG_HOME")
    return Path(cfg) if cfg else Path.home() / ".config"


def _init_proactivity_best_effort(config_home: Path) -> str:
    """Seed the proactivity runtime tree (SS13 install wiring).

    Copy-if-absent via proactivity_init: user edits are never
    overwritten, nothing is started. Best-effort like the plugin
    enable step: failures degrade to a warning string ("" = ok).
    """
    try:
        from ..proactivity_init import init_proactivity_tree

        report = init_proactivity_tree(config_home)
        # M-32: zero-copy seeding (e.g. installed layout without the
        # templates tree) surfaces as a warning, never silent success.
        warning = report.get("warning") if isinstance(report, dict) else None
        if warning:
            return (
                f"proactivity runtime tree under {config_home} was created "
                f"without templates: {warning}. Companion plugin files were "
                "installed; copy assets/proactivity manually or reinstall."
            )
        return ""
    except Exception as exc:  # never fail the component install
        return (
            f"proactivity runtime tree could not be initialized under "
            f"{config_home}: {exc}. Companion plugin files were installed; "
            "run proactivity_init.init_proactivity_tree manually or reinstall."
        )


def _companion_binding() -> InstallerComponentBinding:
    """hermes-companion: generic artifact install + plugin enable step.

    The generic Phase-12 engine copies the plugin files into
    ~/.hermes/plugins/realmheart-companion (OWNED_FILE actions). The
    enable step then registers the plugin with Hermes when its binary
    is present; without Hermes the component still installs honestly
    and records a warning (Phase 7 staged-install exit criterion).
    No gateway restart is performed here — enable output noting a
    restart requirement is surfaced as a warning for the user.
    """

    def install(context: Any) -> ComponentResult:
        from .handlers import ComponentHandlerContext, install_component
        if not isinstance(context, ComponentHandlerContext):
            raise TypeError("hermes-companion requires a Phase-12 ComponentHandlerContext")
        if context.spec.component.id != "hermes-companion":
            raise ValueError(
                f"installer binding for hermes-companion received context for {context.spec.component.id}"
            )
        result = install_component(context)
        init_warning = _init_proactivity_best_effort(_proactivity_config_home())
        if init_warning:
            result.warnings += (init_warning,)
        hermes = _find_hermes()
        if hermes is None:
            result.warnings += (
                "Hermes binary not found: companion plugin files were installed "
                "but the plugin was not enabled. Install Hermes, then run "
                "'hermes plugins enable realmheart-companion'.",
            )
            return result
        ok, detail = _run_hermes_plugin_command(hermes, "enable")
        if not ok:
            result.warnings += (
                f"companion plugin files installed but 'hermes plugins enable' "
                f"failed: {detail}",
            )
        elif "restart" in detail.lower():
            result.warnings += (
                "companion plugin enabled; Hermes reports a gateway restart "
                "may be required before its tools load in new sessions.",
            )
        return result

    def rollback(context: Any, result: ComponentResult) -> HandlerStepResult:
        from .handlers import ComponentHandlerContext, rollback_component
        if not isinstance(context, ComponentHandlerContext):
            raise TypeError("hermes-companion requires a Phase-12 ComponentHandlerContext")
        hermes = _find_hermes()
        disable_warning = ""
        if hermes is not None:
            ok, detail = _run_hermes_plugin_command(hermes, "disable")
            if not ok:
                disable_warning = (
                    f"hermes plugins disable failed ({detail}); the plugin "
                    "registration may be stale — run 'hermes plugins disable "
                    "realmheart-companion' manually"
                )
        step = rollback_component(context, result)
        if disable_warning:
            step = replace(step, warnings=step.warnings + (disable_warning,))
        return step

    return InstallerComponentBinding("hermes-companion", install, rollback=rollback)


def default_installer_bindings() -> InstallerBindingRegistry:
    """Return custom behavior bindings required by the current manifest.

    Generic components are resolved by the Phase-12 handler engine directly.
    Only components whose canonical manifest declares
    ``requires_installer_binding`` are named here; this is the intentional
    installer-specific behavior registry described by the architecture.
    """

    return InstallerBindingRegistry((
        _phase12_binding("hypr-integration"),
        _phase12_binding("lockscreen-auth"),
        _phase12_binding("terminal"),
        _companion_binding(),
    ))
