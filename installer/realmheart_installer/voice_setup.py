"""Post-install voice engine setup (owner review 12-13v).

Local engines are recommended and auto-installed by driving the
realmheart binary's `--voice-setup` mode (single owner of download
pins and config rewiring). Cloud engines are user-configured:
endpoint + model + API key typed by the user, probed once before
anything is written. Wake word is ALWAYS local/offline (it pulls
the Parakeet server stack). Any failure is recorded to
``state/voice-setup-request-<engine>.json`` for Hermes to fix in
session — the installer never attempts repairs itself and never
fails the install over voice setup.
"""

from __future__ import annotations

import getpass
import json
import os
import shutil
import subprocess
import urllib.error
import urllib.request
from datetime import datetime, timezone
from pathlib import Path
from typing import Callable

from .proactivity_init import proactivity_root

ENGINES = ("stt", "tts")
_ENV_NAMES = {"stt": "REALMHEART_STT_API_KEY", "tts": "REALMHEART_TTS_API_KEY"}


def resolve_realmheart_binary(source_root: Path) -> Path | None:
    """Installed binary first, then source-tree build, then PATH."""
    candidates = [
        Path("/usr/local/bin/realmheart"),
        Path(source_root) / "build-hybrid" / "realmheart",
    ]
    which = shutil.which("realmheart")
    if which:
        candidates.append(Path(which))
    for candidate in candidates:
        if candidate.is_file() and os.access(candidate, os.X_OK):
            return candidate
    return None


def probe_cloud(endpoint: str, api_key: str, timeout: float = 10.0) -> tuple[bool, str]:
    """One-shot OpenAI-compatible probe: GET {endpoint}/models."""
    url = endpoint.rstrip("/") + "/models"
    request = urllib.request.Request(
        url, headers={"Authorization": f"Bearer {api_key}"}
    )
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            return response.status == 200, f"HTTP {response.status}"
    except urllib.error.HTTPError as exc:
        return False, f"HTTP {exc.code}: {exc.reason}"
    except (urllib.error.URLError, TimeoutError, OSError) as exc:
        return False, f"probe failed: {exc}"


def companion_env_path(state_home: Path) -> Path:
    return Path(state_home) / "realmheart" / "companion" / ".env"


def write_companion_env(state_home: Path, name: str, value: str) -> Path:
    """Write/replace one KEY= line in the companion .env (0600)."""
    path = companion_env_path(state_home)
    path.parent.mkdir(parents=True, exist_ok=True)
    lines: list[str] = []
    if path.is_file():
        lines = path.read_text(encoding="utf-8").splitlines()
    lines = [line for line in lines if not line.startswith(f"{name}=")]
    lines.append(f"{name}={value}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    os.chmod(path, 0o600)
    return path


def write_voice_request(
    config_home: Path, engine: str, backend: str, error: str
) -> Path:
    """Record a Hermes-fixable voice setup failure (latest per engine)."""
    path = (
        proactivity_root(Path(config_home))
        / "state"
        / f"voice-setup-request-{engine}.json"
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = {
        "engine": engine,
        "backend": backend,
        "error": error,
        "requested_at": datetime.now(timezone.utc).isoformat(),
        "status": "pending_hermes_fix",
        "note": (
            "Voice engine setup failed during install. Hermes agent: "
            "diagnose and fix this with the user in session "
            "(realmheart --voice-setup <engine> or voice_configure)."
        ),
    }
    path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    return path


def voice_json_path(state_home: Path) -> Path:
    return Path(state_home) / "realmheart" / "companion" / "voice.json"


def update_voice_json_cloud(
    state_home: Path, engine: str, endpoint: str, model: str, key_env: str
) -> Path:
    """Point one engine at a cloud backend in voice.json (key by env name)."""
    path = voice_json_path(state_home)
    data: dict = {}
    if path.is_file():
        try:
            loaded = json.loads(path.read_text(encoding="utf-8"))
            if isinstance(loaded, dict):
                data = loaded
        except (OSError, ValueError):
            data = {}
    section = data.get(engine)
    if not isinstance(section, dict):
        section = {}
    section["backend"] = "cloud"
    section["endpoint"] = endpoint
    section["cloud_model"] = model
    section["api_key_env"] = key_env
    data[engine] = section
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, indent=1) + "\n", encoding="utf-8")
    return path


def run_local_setup(binary: Path | None, engine: str, timeout: float = 900.0) -> tuple[bool, str, str]:
    """Drive `realmheart --voice-setup <engine> --json`. (ok, detail, error)."""
    if binary is None:
        return False, "", "realmheart binary not found (voice setup skipped)"
    try:
        completed = subprocess.run(
            [str(binary), "--voice-setup", engine, "--json"],
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        return False, "", f"voice setup could not run: {exc}"
    output = (completed.stdout or "").strip()
    payload = None
    for line in reversed(output.splitlines()):
        try:
            parsed = json.loads(line)
        except ValueError:
            continue
        if isinstance(parsed, dict) and "engines" in parsed:
            payload = parsed
            break
    if payload is None:
        detail = output[-512:]
        return False, "", detail or f"voice setup exited {completed.returncode}"
    engine_result = payload.get("engines", {}).get(engine, {})
    ok = bool(payload.get("ok")) and bool(engine_result.get("ok"))
    return (
        ok,
        str(engine_result.get("detail", "")),
        str(engine_result.get("error", "")) or f"exit {completed.returncode}",
    )


def _prompt_choice(
    engine: str, interactive: bool, input_fn: Callable[[str], str]
) -> str:
    if not interactive:
        return "local"
    for _ in range(5):
        answer = input_fn(
            f"{engine.upper()} engine: [L]ocal (recommended, offline) "
            f"or [C]loud (your endpoint+key)? [L] "
        ).strip().lower()
        if answer in ("", "l", "local"):
            return "local"
        if answer in ("c", "cloud"):
            return "cloud"
        print(f"Please answer L or C (got {answer!r}).")
    return "local"


def _place_linnet_adapter(state_home: Path) -> bool:
    """Copy the shipped Linnet adapter next to the models if absent.

    Destination mirrors the probe's candidates: the parent of a
    configured tts.local_model_path, else ~/.local/share/linnet-tts.
    Never overwrites an existing adapter (user-edited state).
    """
    dest_base = Path.home() / ".local/share/linnet-tts"
    cfg_path = voice_json_path(state_home)
    try:
        data = json.loads(cfg_path.read_text(encoding="utf-8"))
        configured = data.get("tts", {}).get("local_model_path", "")
        if configured:
            expanded = Path(configured).expanduser()
            dest_base = expanded.parent
    except (OSError, ValueError, AttributeError):
        pass
    dest = dest_base / "hermes_adapter.py"
    if dest.is_file():
        return True
    here = Path(__file__).resolve()
    candidates = [here.parents[2] / "assets" / "companion" / "linnet"]
    for ancestor in here.parents:
        candidates.append(
            ancestor / "share" / "realmheart" / "assets" / "companion" / "linnet"
        )
    for candidate in candidates:
        source = candidate / "hermes_adapter.py"
        if source.is_file():
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_bytes(source.read_bytes())
            return True
    return False


def run_install_voice_setup(
    binary: Path | None,
    config_home: Path,
    state_home: Path,
    *,
    interactive: bool = False,
    input_fn: Callable[[str], str] | None = None,
    getpass_fn: Callable[[str], str] | None = None,
    emit: Callable[[str], None] | None = None,
) -> dict:
    """Best-effort post-install voice setup. Never raises.

    Returns a summary dict {engine: {backend, ok, detail/error}}.
    Wake is always local (offline guarantee). Failures land in
    voice-setup-request-<engine>.json for Hermes to fix.
    """
    emit = emit or (lambda message: print(message))
    if input_fn is None:
        input_fn = input
    if getpass_fn is None:
        getpass_fn = getpass.getpass
    summary: dict = {}

    def record_failure(engine: str, backend: str, error: str) -> None:
        summary[engine] = {"backend": backend, "ok": False, "error": error}
        write_voice_request(config_home, engine, backend, error)
        emit(f"warning: {engine} voice setup needs attention: {error}")
        emit(f"  recorded for Hermes to fix: voice-setup-request-{engine}.json")

    for engine in ENGINES:
        backend = _prompt_choice(engine, interactive, input_fn)
        if backend == "local" and engine == "tts":
            _place_linnet_adapter(state_home)
        if backend == "local":
            ok, detail, error = run_local_setup(binary, engine)
            if ok:
                summary[engine] = {"backend": "local", "ok": True, "detail": detail}
                emit(f"voice {engine}: local ready ({detail})")
            else:
                record_failure(engine, "local", error or "local setup failed")
            continue
        # Cloud: endpoint + model + key from the user, probed once.
        endpoint = input_fn(f"{engine.upper()} cloud endpoint URL: ").strip()
        model = input_fn(f"{engine.upper()} cloud model: ").strip()
        api_key = getpass_fn(f"{engine.upper()} API key (hidden): ").strip()
        if not endpoint.startswith(("http://", "https://")) or not model or not api_key:
            record_failure(engine, "cloud", "endpoint/model/key incomplete")
            continue
        ok, detail = probe_cloud(endpoint, api_key)
        if not ok:
            record_failure(engine, "cloud", f"endpoint probe failed: {detail}")
            continue
        env_name = _ENV_NAMES[engine]
        write_companion_env(state_home, env_name, api_key)
        update_voice_json_cloud(state_home, engine, endpoint, model, env_name)
        summary[engine] = {"backend": "cloud", "ok": True, "detail": detail}
        emit(f"voice {engine}: cloud ready ({detail})")

    # Wake word: ALWAYS local/offline (pulls the Parakeet server stack).
    ok, detail, error = run_local_setup(binary, "wake")
    if ok:
        summary["wake"] = {"backend": "local", "ok": True, "detail": detail}
        emit(f"voice wake: local ready ({detail})")
    else:
        record_failure("wake", "local", error or "wake setup failed")
    return summary
