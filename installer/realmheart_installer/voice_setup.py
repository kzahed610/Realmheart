"""Post-install voice engine setup (owner review 12-13v).

Consent first (N-01/H-04, owner 2026-12-30): nothing downloads
until the user explicitly says yes — interactive installs ask a
plain Y/N gate before any engine question; scripted installs
must pass consented=True (the CLI wires its --yes flag to it).
Declining skips voice setup entirely (text-only install, setup
can run later from Settings/Hermes in session).

Local engines are recommended and auto-installed by driving the
realmheart binary's `--voice-setup` mode (single owner of download
pins and config rewiring; TTS is Pocket TTS English 18.2M).
Cloud engines are user-configured:
endpoint + model + API key typed by the user, probed once first;
on a successful probe the key is then written to the companion
.env (0600, env-var name only recorded in voice.json — the key
value itself is never embedded in repo/binary artifacts). Wake
word is ALWAYS local/offline (it pulls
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
VOICE_CONSENT_PROMPT = (
    "Install the companion widget feature with voice? Local engines "
    "download models (STT, TTS, wake word); cloud engines ask for "
    "your endpoint and key per engine. [y/N] "
)

# Disclosure before any local pull (owner spec 2026-12-31): what will
# be downloaded, approximate sizes, approximate RAM/CPU character.
LOCAL_SETUP_DISCLAIMERS = {
    "stt": (
        "Local STT: Parakeet 110M — downloads ~215 MB (runtime + GGUF "
        "model), offline afterwards; a few hundred MB RAM while "
        "transcribing, CPU bursts per utterance."
    ),
    "tts": (
        "Local TTS: PocketTTS English 18.2M — downloads ~9 MB binary "
        "plus ~80 MB voice weights on first run, offline afterwards; "
        "roughly 200 MB RAM while speaking."
    ),
    "wake": (
        "Wake word: sherpa-onnx gigaspeech KWS model (~18 MB download; "
        "the int8 set it spots with is ~5 MB, ~110 MB RAM, ~4% CPU) "
        "plus the Parakeet confirm stack above."
    ),
}
GEMINI_LIVE_DEFAULT_MODEL = "gemini-4-live"
GEMINI_PROACTIVITY_DEFAULT_MODEL = "gemini-3.5-flash-lite"
WAKE_KWS_DIR_NAME = "sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01"


def _consent_declined(emit) -> dict:
    emit("companion widget voice feature skipped: user declined "
         "(no downloads made). You can run it later from the widget "
         "Settings or Hermes.")
    return {"voice_setup": {"backend": "none", "ok": False,
                             "detail": "skipped: voice setup consent declined"}}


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


def _cloud_base(endpoint: str) -> str:
    """Base URL for an OpenAI-compatible endpoint: accepts either the
    base (…/v1) or a full per-engine URL (…/v1/audio/transcriptions)."""
    base = endpoint.rstrip("/")
    for suffix in ("/audio/transcriptions", "/audio/speech"):
        if base.endswith(suffix):
            return base[: -len(suffix)]
    return base


def _cloud_full_endpoint(endpoint: str, engine: str) -> str:
    """Full POST URL the runtime uses (stored in voice.json): the
    configured endpoint verbatim when already full, else base+path."""
    cleaned = endpoint.rstrip("/")
    suffix = "/audio/transcriptions" if engine == "stt" else "/audio/speech"
    if cleaned.endswith(suffix):
        return cleaned
    return _cloud_base(cleaned) + suffix


def fetch_cloud_models(endpoint: str, api_key: str,
                       timeout: float = 10.0) -> tuple[bool, list[str], str]:
    """GET {base}/models -> (ok, model ids, detail). Bounded list."""
    url = _cloud_base(endpoint) + "/models"
    request = urllib.request.Request(
        url, headers={"Authorization": f"Bearer {api_key}"}
    )
    try:
        with urllib.request.urlopen(request, timeout=timeout) as response:
            payload = json.loads(response.read().decode("utf-8", errors="replace"))
    except urllib.error.HTTPError as exc:
        return False, [], f"HTTP {exc.code}: {exc.reason}"
    except (urllib.error.URLError, TimeoutError, OSError, ValueError) as exc:
        return False, [], f"model list fetch failed: {exc}"
    ids: list[str] = []
    data = payload.get("data") if isinstance(payload, dict) else None
    if isinstance(data, list):
        for item in data[:100]:
            if isinstance(item, dict) and isinstance(item.get("id"), str) and item["id"]:
                ids.append(item["id"])
    return True, ids, f"{len(ids)} model(s) listed"


def test_cloud_engine(engine: str, endpoint: str, model: str, api_key: str,
                      timeout: float = 30.0) -> tuple[bool, str]:
    """One small live test request against the configured engine
    endpoint (STT: 0.5 s silence transcription; TTS: one short phrase).
    The caller warns the user before this runs."""
    import wave as wavlib

    headers = {"Authorization": f"Bearer {api_key}"}
    try:
        if engine == "stt":
            import io as _io
            buf = _io.BytesIO()
            with wavlib.open(buf, "wb") as wf:
                wf.setnchannels(1); wf.setsampwidth(2); wf.setframerate(16000)
                wf.writeframes(b"\x00\x00" * 8000)
            boundary = "realmheart-voice-test"
            body = (
                f"--{boundary}\r\n"
                'Content-Disposition: form-data; name="model"\r\n\r\n'
                f"{model}\r\n"
                f"--{boundary}\r\n"
                'Content-Disposition: form-data; name="file"; '
                'filename="test.wav"\r\n'
                "Content-Type: audio/wav\r\n\r\n"
            ).encode() + buf.getvalue() + f"\r\n--{boundary}--\r\n".encode()
            headers["Content-Type"] = f"multipart/form-data; boundary={boundary}"
            request = urllib.request.Request(endpoint, data=body, headers=headers,
                                             method="POST")
        else:
            body = json.dumps({"model": model, "voice": "alloy",
                               "input": "Voice setup test."}).encode()
            headers["Content-Type"] = "application/json"
            request = urllib.request.Request(endpoint, data=body, headers=headers,
                                             method="POST")
        with urllib.request.urlopen(request, timeout=timeout) as response:
            payload = response.read(1024 * 1024)
            status = response.status
    except urllib.error.HTTPError as exc:
        return False, f"HTTP {exc.code}: {exc.reason}"
    except (urllib.error.URLError, TimeoutError, OSError) as exc:
        return False, f"test request failed: {exc}"
    if status != 200:
        return False, f"HTTP {status}"
    if engine == "stt":
        try:
            parsed = json.loads(payload.decode("utf-8", errors="replace"))
        except ValueError:
            return False, "STT test response was not JSON"
        if not isinstance(parsed, dict) or "text" not in parsed:
            return False, "STT test response has no text field"
        return True, "STT test transcription accepted"
    if len(payload) <= 100:
        return False, "TTS test returned no audio"
    return True, "TTS test audio received"


def _read_voice_json(state_home: Path) -> dict:
    path = voice_json_path(state_home)
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        return data if isinstance(data, dict) else {}
    except (OSError, ValueError):
        return {}


def verify_local_engine(state_home: Path, engine: str) -> tuple[bool, str]:
    """Artifact verification after a local pull (files the binary
    setup claimed to install actually exist and look sane)."""
    data = _read_voice_json(state_home)
    section = data.get(engine)
    models_root = Path(state_home) / "realmheart" / "companion" / "voice-models"
    if engine == "tts":
        model = str(section.get("model", "")) if isinstance(section, dict) else ""
        candidate = Path(model).expanduser() if model else None
        if candidate is not None and candidate.is_file() and os.access(candidate, os.X_OK):
            return True, f"pocket-tts binary present ({candidate.name})"
        found = list(models_root.glob("tts/**/pocket-tts")) if models_root.exists() else []
        if found:
            return True, "pocket-tts binary present"
        return False, "pocket-tts binary not found after setup"
    if engine == "stt":
        model = str(section.get("model", "")) if isinstance(section, dict) else ""
        candidate = Path(model).expanduser() if model else None
        if candidate is not None and candidate.is_file() and candidate.stat().st_size > 1024 * 1024:
            return True, "parakeet GGUF present"
        return False, "parakeet GGUF not found after setup"
    if engine == "wake":
        kws_dir = models_root / "wake" / WAKE_KWS_DIR_NAME
        if (kws_dir / "tokens.txt").is_file():
            return True, "KWS model present"
        servers = list(models_root.glob("stt/**/parakeet-server*")) if models_root.exists() else []
        if servers:
            return True, "parakeet-server present (KWS model absent: window spotting)"
        return False, "no wake model/server found after setup"
    return False, f"unknown engine {engine}"


def update_voice_json_live_model(state_home: Path, model: str,
                                 endpoint: str = "") -> Path:
    """Set live.model (+ optional live.endpoint) in voice.json,
    preserving every other section."""
    data = _read_voice_json(state_home)
    live = data.get("live")
    if not isinstance(live, dict):
        live = {}
    live["model"] = model
    if endpoint:
        live["endpoint"] = endpoint
    data["live"] = live
    path = voice_json_path(state_home)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, indent=1) + "\n", encoding="utf-8")
    return path


def update_gate_rules_model(config_home: Path, model: str,
                            endpoint: str = "") -> Path:
    """Set decision_tier.model (+ optional endpoint) in gate-rules.yaml."""
    path = proactivity_root(Path(config_home)) / "config" / "gate-rules.yaml"
    lines: list[str] = []
    if path.is_file():
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
    in_tier = False
    replaced = False
    for idx, line in enumerate(lines):
        stripped = line.strip()
        if stripped.startswith("decision_tier:"):
            in_tier = True
            continue
        if in_tier:
            if stripped.startswith("model:"):
                indent = line[: len(line) - len(line.lstrip())]
                lines[idx] = f"{indent}model: {model}"
                replaced = True
                break
            if stripped and not line[0].isspace():
                break
    if not replaced:
        if lines and lines[-1].strip():
            lines.append("")
        # Minimal valid block when the shipped file is absent/odd.
        lines += ["decision_tier:", f"  model: {model}"]
    if endpoint:
        # Insert/replace endpoint right after the model line.
        done = False
        for idx, line in enumerate(lines):
            if line.strip().startswith("endpoint:"):
                indent = line[: len(line) - len(line.lstrip())]
                lines[idx] = f"{indent}endpoint: {endpoint}"
                done = True
                break
        if not done:
            for idx, line in enumerate(lines):
                if line.strip().startswith("model:"):
                    lines.insert(idx + 1, f"  endpoint: {endpoint}")
                    break
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return path


def write_verification_report(config_home: Path, detail: str) -> Path:
    """Final-verification failure report for Hermes (latest only)."""
    path = (
        proactivity_root(Path(config_home))
        / "state"
        / "voice-setup-request-final-verification.json"
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    payload = {
        "engine": "final-verification",
        "backend": "local+cloud",
        "error": detail,
        "requested_at": datetime.now(timezone.utc).isoformat(),
        "status": "pending_hermes_fix",
        "note": (
            "Installer voice setup finished downloads but final "
            "verification found problems. Hermes agent: diagnose "
            "with the user in session (realmheart-doctor doctor "
            "--explain, voice_status, --voice-setup <engine>)."
        ),
    }
    path.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
    return path


def run_install_voice_setup(
    binary: Path | None,
    config_home: Path,
    state_home: Path,
    *,
    interactive: bool = False,
    consented: bool = False,
    input_fn: Callable[[str], str] | None = None,
    getpass_fn: Callable[[str], str] | None = None,
    emit: Callable[[str], None] | None = None,
) -> dict:
    """Best-effort post-install voice setup. Never raises.

    Flow (owner spec 2026-12-31): widget-feature consent gate ->
    per-engine local/cloud choice (mixable) -> cloud model-list fetch
    with custom-model override + one warned test request, or local
    pull with size/RAM disclosure -> artifact verification -> wake
    model explanation + check -> Gemini key ask (Live + proactivity
    models) -> final verification with a Hermes-readable report on
    any failure. Returns {engine: {backend, ok, detail/error}}.
    """
    emit = emit or (lambda message: print(message))
    if input_fn is None:
        input_fn = input
    if getpass_fn is None:
        getpass_fn = getpass.getpass
    if interactive:
        answer = input_fn(VOICE_CONSENT_PROMPT).strip().lower()
        if answer not in ("y", "yes"):
            return _consent_declined(emit)
    elif not consented:
        return _consent_declined(emit)
    summary: dict = {}

    def record_failure(engine: str, backend: str, error: str) -> None:
        summary[engine] = {"backend": backend, "ok": False, "error": error}
        write_voice_request(config_home, engine, backend, error)
        emit(f"warning: {engine} voice setup needs attention: {error}")
        emit("  The installer tried its best; the full log is recorded "
             "for the Hermes agent to complete this setup and check "
             "what is wrong: voice-setup-request-" + engine + ".json")

    def run_local(engine: str) -> None:
        emit(LOCAL_SETUP_DISCLAIMERS[engine])
        ok, detail, error = run_local_setup(binary, engine)
        if not ok:
            record_failure(engine, "local", error or "local setup failed")
            return
        verified, vdetail = verify_local_engine(state_home, engine)
        entry = {"backend": "local", "ok": True, "detail": detail,
                 "verified": verified, "verify_detail": vdetail}
        summary[engine] = entry
        emit(f"voice {engine}: local ready ({detail}); "
             f"verification: {vdetail}")

    for engine in ENGINES:
        backend = _prompt_choice(engine, interactive, input_fn)
        if backend == "local":
            run_local(engine)
            continue
        # Cloud (interactive only reaches here; non-interactive never
        # chooses cloud): endpoint + key, model list fetch, custom
        # model allowed, then one warned test request.
        endpoint = input_fn(
            f"{engine.upper()} cloud endpoint (OpenAI-compatible base "
            f"URL, e.g. https://api.example.com/v1): ").strip()
        api_key = getpass_fn(f"{engine.upper()} API key (hidden): ").strip()
        if not endpoint.startswith(("http://", "https://")) or not api_key:
            record_failure(engine, "cloud", "endpoint/key incomplete")
            continue
        emit(f"Testing {engine.upper()} cloud endpoint now: fetching "
             f"the model list, then sending one small test request "
             f"({engine} may use a little of your provider quota)...")
        models_ok, model_ids, models_detail = fetch_cloud_models(endpoint, api_key)
        model = ""
        if models_ok and model_ids:
            emit(f"{engine.upper()} models available:")
            for idx, mid in enumerate(model_ids[:20], start=1):
                emit(f"  {idx}. {mid}")
            answer = input_fn(
                "Model number, or type a custom model name "
                "(empty = first listed): ").strip()
            if not answer:
                model = model_ids[0]
            elif answer.isdigit() and 1 <= int(answer) <= min(20, len(model_ids)):
                model = model_ids[int(answer) - 1]
            else:
                model = answer
        else:
            emit(f"warning: could not list models ({models_detail}); "
                 f"type the model name manually.")
            model = input_fn(f"{engine.upper()} custom model name: ").strip()
        if not model:
            record_failure(engine, "cloud", "no model selected")
            continue
        full_endpoint = _cloud_full_endpoint(endpoint, engine)
        ok, detail = test_cloud_engine(engine, full_endpoint, model, api_key)
        if not ok:
            record_failure(engine, "cloud", f"endpoint test failed: {detail}")
            continue
        env_name = _ENV_NAMES[engine]
        write_companion_env(state_home, env_name, api_key)
        update_voice_json_cloud(state_home, engine, full_endpoint, model, env_name)
        summary[engine] = {"backend": "cloud", "ok": True, "detail": detail}
        emit(f"voice {engine}: cloud ready ({detail})")

    # Wake word: explained, then pulled + checked like the engines.
    emit(LOCAL_SETUP_DISCLAIMERS["wake"])
    run_local("wake")

    # Gemini keys: Live voice + proactivity decider share one key.
    summary["gemini"] = {"backend": "cloud", "ok": False,
                         "detail": "not asked (non-interactive)"}
    if interactive:
        emit("Gemini API key: used for Gemini Live voice and the "
             "Gemini 3.5 Flash-Lite proactivity decider. A free-tier "
             "key is enough; note data sent to Google may be used "
             "by Google per their terms for free-tier requests.")
        gemini_key = getpass_fn(
            "Gemini API key (hidden, leave empty to skip): ").strip()
        if gemini_key:
            gemini_endpoint = input_fn(
                "Gemini API endpoint (empty = Google default "
                "https://generativelanguage.googleapis.com): ").strip()
            emit("Testing the Gemini key now (one small models-list "
                 "request)...")
            key_ok, _, key_detail = fetch_cloud_models(
                (gemini_endpoint or "https://generativelanguage.googleapis.com")
                + "/v1beta", gemini_key)
            if not key_ok:
                record_failure("gemini", "cloud",
                               f"Gemini key test failed: {key_detail}")
            else:
                write_companion_env(state_home, "GEMINI_API_KEY", gemini_key)
                live_model = input_fn(
                    f"Gemini Live model (empty = {GEMINI_LIVE_DEFAULT_MODEL}): "
                ).strip() or GEMINI_LIVE_DEFAULT_MODEL
                update_voice_json_live_model(state_home, live_model,
                                             gemini_endpoint)
                pro_model = input_fn(
                    "Proactivity model (empty = "
                    f"{GEMINI_PROACTIVITY_DEFAULT_MODEL}): ").strip() \
                    or GEMINI_PROACTIVITY_DEFAULT_MODEL
                update_gate_rules_model(config_home, pro_model,
                                        gemini_endpoint)
                summary["gemini"] = {"backend": "cloud", "ok": True,
                                     "detail": f"key stored; live={live_model}, "
                                               f"proactivity={pro_model}"}
                emit(f"gemini: key ready (live={live_model}, "
                     f"proactivity={pro_model})")
        else:
            summary["gemini"] = {"backend": "cloud", "ok": False,
                                 "detail": "skipped by user (no key entered)"}
            emit("gemini: skipped (no key entered)")

    # Final verification: every engine that reported ok must have its
    # artifacts/config in place; failures produce one Hermes report.
    problems: list[str] = []
    for engine in ("stt", "tts", "wake"):
        entry = summary.get(engine)
        if isinstance(entry, dict) and entry.get("ok"):
            if entry.get("backend") == "local" and not entry.get("verified", True):
                problems.append(f"{engine}: {entry.get('verify_detail', 'unverified')}")
            elif entry.get("backend") == "cloud":
                data = _read_voice_json(state_home)
                section = data.get(engine) if isinstance(data.get(engine), dict) else {}
                env_ok = False
                key_env = str(section.get("api_key_env", ""))
                env_path = companion_env_path(state_home)
                if key_env and env_path.is_file():
                    env_ok = any(line.startswith(key_env + "=")
                                 for line in env_path.read_text(
                                     encoding="utf-8", errors="replace").splitlines())
                if not (section.get("endpoint") and section.get("cloud_model") and env_ok):
                    problems.append(f"{engine}: cloud config incomplete after setup")
    verification_ok = not problems
    summary["verification"] = {
        "ok": verification_ok,
        "detail": "all configured engines verified" if verification_ok
                  else "; ".join(problems),
    }
    if verification_ok:
        emit("voice setup: final verification passed")
    else:
        detail = "final verification failed: " + "; ".join(problems)
        write_verification_report(config_home, detail)
        emit(f"warning: {detail}")
        emit("  The installer tried its best; the full report is "
             "recorded for Hermes to read and debug with you: "
             "voice-setup-request-final-verification.json")
    return summary
