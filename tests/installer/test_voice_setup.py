"""Post-install voice setup (owner review 12-13v).

Contract: local engines (Parakeet STT / Linnet TTS) are recommended
and driven through the realmheart binary's --voice-setup mode;
cloud engines ask the user for endpoint+model+key, probe the
endpoint once before writing anything, and store the key by
env-var name only (companion .env, 0600); wake word is always
local/offline. Failures never fail the install — they land in
voice-setup-request-<engine>.json for Hermes to fix.
"""

from __future__ import annotations

import json
import os
import stat
import tempfile
import threading
import unittest
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path

from . import _bootstrap  # noqa: F401
from realmheart_installer.voice_setup import (
    companion_env_path,
    probe_cloud,
    run_install_voice_setup,
    update_voice_json_cloud,
    voice_json_path,
    write_companion_env,
    write_voice_request,
)


class _Handler(BaseHTTPRequestHandler):
    def do_GET(self):  # noqa: N802 (http.server API)
        if self.headers.get("Authorization") == "Bearer test-key":
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b'{"data":[]}')
        else:
            self.send_response(401)
            self.end_headers()

    def log_message(self, *args):  # silence test server
        pass


class CloudProbeTests(unittest.TestCase):
    def _serve(self):
        server = HTTPServer(("127.0.0.1", 0), _Handler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        self.addCleanup(server.shutdown)
        return f"http://127.0.0.1:{server.server_port}/v1"

    def test_probe_ok_with_key(self) -> None:
        ok, detail = probe_cloud(self._serve(), "test-key")
        self.assertTrue(ok, detail)

    def test_probe_fails_with_wrong_key(self) -> None:
        ok, detail = probe_cloud(self._serve(), "wrong")
        self.assertFalse(ok)
        self.assertIn("401", detail)

    def test_probe_fails_unreachable(self) -> None:
        ok, detail = probe_cloud("http://127.0.0.1:1/v1", "k", timeout=2.0)
        self.assertFalse(ok)
        self.assertIn("failed", detail)


class CompanionEnvTests(unittest.TestCase):
    def test_write_replace_and_mode_0600(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            state = Path(temp) / "state"
            write_companion_env(state, "REALMHEART_STT_API_KEY", "first")
            write_companion_env(state, "OTHER_KEY", "keepme")
            path = write_companion_env(state, "REALMHEART_STT_API_KEY", "second")
            text = path.read_text(encoding="utf-8")
            self.assertIn("REALMHEART_STT_API_KEY=second", text)
            self.assertNotIn("first", text)
            self.assertIn("OTHER_KEY=keepme", text)
            mode = stat.S_IMODE(os.stat(path).st_mode)
            self.assertEqual(mode, 0o600)


class VoiceJsonCloudTests(unittest.TestCase):
    def test_cloud_fields_written_others_preserved(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            state = Path(temp) / "state"
            path = voice_json_path(state)
            path.parent.mkdir(parents=True)
            path.write_text(
                json.dumps({"tts": {"backend": "local", "voice": "linnet-en-f1"}}),
                encoding="utf-8",
            )
            update_voice_json_cloud(
                state, "stt", "https://api.example.test/v1", "whisper-1",
                "REALMHEART_STT_API_KEY",
            )
            data = json.loads(path.read_text(encoding="utf-8"))
            self.assertEqual(data["stt"]["backend"], "cloud")
            self.assertEqual(data["stt"]["endpoint"], "https://api.example.test/v1")
            self.assertEqual(data["stt"]["cloud_model"], "whisper-1")
            self.assertEqual(
                data["stt"]["api_key_env"], "REALMHEART_STT_API_KEY"
            )
            self.assertEqual(data["tts"]["voice"], "linnet-en-f1")


class _FakeBinary:
    """Executable fake realmheart recording invocations, JSON per engine."""

    def __init__(self, root: Path, fail_engines: tuple[str, ...] = ()) -> None:
        self.calls: list[str] = []
        self.log = root / "calls.log"
        self.path = root / "realmheart"
        self.path.write_text(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            f"open({str(self.log)!r}, 'a').write(sys.argv[2] + '\\n')\n"
            "engine = sys.argv[2]\n"
            f"fail = {set(fail_engines)!r}\n"
            "ok = engine not in fail\n"
            "print(json.dumps({'ok': ok, 'engines': {engine: {\n"
            "  'ok': ok, 'detail': 'ready' if ok else '',\n"
            "  'error': '' if ok else 'boom', 'installed_path': ''}}}))\n"
            "raise SystemExit(0 if ok else 1)\n",
            encoding="utf-8",
        )
        self.path.chmod(0o755)


class InstallVoiceSetupTests(unittest.TestCase):
    def _run(self, root: Path, binary, answers: dict, interactive=True):
        cfg = root / "cfg"
        state = root / "state"
        prompts = iter(answers.pop("_order", []))

        def fake_input(prompt: str) -> str:
            return answers.get(prompt, next(prompts, ""))

        summary = run_install_voice_setup(
            binary,
            cfg,
            state,
            interactive=interactive,
            input_fn=fake_input,
            getpass_fn=lambda _p: answers.get("key", ""),
            emit=lambda _m: None,
        )
        return summary, cfg, state

    def test_local_defaults_and_wake_always_local(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            binary = _FakeBinary(root)
            summary, _, _ = self._run(root, binary.path, {}, interactive=False)
            self.assertTrue(summary["stt"]["ok"])
            self.assertTrue(summary["tts"]["ok"])
            self.assertTrue(summary["wake"]["ok"])
            calls = binary.log.read_text(encoding="utf-8").split()
            self.assertEqual(calls, ["stt", "tts", "wake"])

    def test_local_failure_records_request_for_hermes(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            binary = _FakeBinary(root, fail_engines=("tts",))
            summary, cfg, _ = self._run(root, binary.path, {}, interactive=False)
            self.assertFalse(summary["tts"]["ok"])
            request = (
                cfg / "realmheart" / "proactivity" / "state"
                / "voice-setup-request-tts.json"
            )
            payload = json.loads(request.read_text(encoding="utf-8"))
            self.assertEqual(payload["engine"], "tts")
            self.assertEqual(payload["status"], "pending_hermes_fix")
            self.assertIn("boom", payload["error"])

    def test_missing_binary_records_request(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            summary, cfg, _ = self._run(root, None, {}, interactive=False)
            self.assertFalse(summary["stt"]["ok"])
            self.assertTrue(
                (
                    cfg / "realmheart" / "proactivity" / "state"
                    / "voice-setup-request-stt.json"
                ).is_file()
            )

    def test_cloud_probe_ok_writes_env_and_config(self) -> None:
        server = HTTPServer(("127.0.0.1", 0), _Handler)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        self.addCleanup(server.shutdown)
        endpoint = f"http://127.0.0.1:{server.server_port}/v1"
        answers = {
            "_order": ["c", endpoint, "whisper-1", "l"],
            "key": "test-key",
        }
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            binary = _FakeBinary(root)
            summary, cfg, state = self._run(root, binary.path, answers)
            self.assertTrue(summary["stt"]["ok"])
            self.assertEqual(summary["stt"]["backend"], "cloud")
            env_text = companion_env_path(state).read_text(encoding="utf-8")
            self.assertIn("REALMHEART_STT_API_KEY=test-key", env_text)
            data = json.loads(voice_json_path(state).read_text(encoding="utf-8"))
            self.assertEqual(data["stt"]["backend"], "cloud")
            self.assertEqual(data["stt"]["api_key_env"], "REALMHEART_STT_API_KEY")
            # wake still local even with cloud STT
            self.assertEqual(summary["wake"]["backend"], "local")
            self.assertIn("wake", binary.log.read_text(encoding="utf-8").split())

    def test_cloud_probe_failure_writes_nothing(self) -> None:
        answers = {
            "_order": ["c", "http://127.0.0.1:1/v1", "whisper-1", "l"],
            "key": "test-key",
        }
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            binary = _FakeBinary(root)
            summary, _, state = self._run(root, binary.path, answers)
            self.assertFalse(summary["stt"]["ok"])
            self.assertFalse(voice_json_path(state).exists())
            self.assertFalse(companion_env_path(state).exists())


if __name__ == "__main__":
    unittest.main()
