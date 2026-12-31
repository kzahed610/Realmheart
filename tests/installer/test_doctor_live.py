from __future__ import annotations

import json
import tempfile
import unittest
from pathlib import Path

from realmheart_doctor.health import HealthCheckExecutor, HealthStatus
from realmheart_maintenance.fingerprint import PathObservation
from realmheart_maintenance.manifest import load_manifest

from . import _bootstrap  # noqa: F401


class FakeOperations:
    def __init__(self) -> None:
        self.paths: dict[Path, PathObservation] = {}
        self.files: dict[Path, bytes] = {}

    def observe_path(self, path: Path, **kwargs) -> PathObservation:
        return self.paths.get(Path(path), PathObservation(False, None, None))

    def read_regular_file(self, path: Path, **kwargs) -> bytes:
        return self.files[Path(path)]

    def run(self, argv, **kwargs):  # pragma: no cover - unused by these checks
        raise AssertionError("command execution must not be used")

    def socket_reachable(self, endpoint, **kwargs):  # pragma: no cover
        raise AssertionError("socket operations must not be used")


def _fnv(data: bytes) -> str:
    digest = 1469598103934665603
    for byte in data:
        digest ^= byte
        digest = (digest * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return format(digest, "x")


class LiveDoctorChecksTest(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        self.env_path = self.root / "companion" / ".env"
        self.store_dir = self.root / "companion" / "live"
        self.profile_path = self.store_dir / "profile.txt"
        self.source_path = self.root / ".hermes" / "SOUL.md"
        self.kws_dir = (self.root / "voice-models" / "wake"
                        / "sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01")
        self.kws_tokens = self.kws_dir / "tokens.txt"
        components = self.root / "components"
        components.mkdir(parents=True)
        body = f'''schema_version = 1
release_version = "0.8.0"

[[components]]
id = "demo"
name = "Demo"
component_version = "release"
category = "core"
stage = "foundation"

[[artifacts]]
id = "demo.env"
component_id = "demo"
path = "{self.env_path}"
type = "file"
required = false
ownership = "user"
managed = false

[[artifacts]]
id = "demo.profile"
component_id = "demo"
path = "{self.profile_path}"
type = "file"
required = false
ownership = "user"
managed = false

[[health_checks]]
id = "check.env_key"
component_id = "demo"
check = "env_key_present"
artifact_id = "demo.env"
contexts = ["doctor_background"]
[health_checks.args]
key = "GEMINI_API_KEY"

[[artifacts]]
id = "demo.kws.tokens"
component_id = "demo"
path = "{self.kws_tokens}"
type = "file"
required = false
ownership = "user"
managed = false

[[health_checks]]
id = "check.wake_kws"
component_id = "demo"
check = "wake_kws_state"
artifact_id = "demo.kws.tokens"
contexts = ["doctor_background"]

[[health_checks]]
id = "check.store_state"
component_id = "demo"
check = "live_store_state"
artifact_id = "demo.profile"
contexts = ["doctor_background"]
'''
        (components / "demo.toml").write_text(body, encoding="utf-8")
        self.registry = load_manifest(components)
        self.ops = FakeOperations()
        self.source_content = b"persona source content"

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def _add_file(self, path: Path, content: bytes) -> None:
        self.ops.paths[path] = PathObservation(True, 0o600, "file")
        self.ops.files[path] = content

    def _run(self, check_id: str):
        return HealthCheckExecutor(self.ops).execute(
            self.registry, check_ids=(check_id,)
        ).result_for(check_id)

    # env_key_present -------------------------------------------------------

    def test_env_key_present_never_leaks_value(self) -> None:
        secret = b"GEMINI_API_KEY=super-secret-value-123\nOTHER=1\n"
        self._add_file(self.env_path, secret)
        result = self._run("check.env_key")
        self.assertEqual(result.status, HealthStatus.PASS)
        self.assertNotIn("super-secret-value-123", result.detail or "")
        self.assertNotIn("super-secret-value-123", str(result.value))

    def test_env_key_empty_value_fails(self) -> None:
        self._add_file(self.env_path, b"GEMINI_API_KEY=\n")
        result = self._run("check.env_key")
        self.assertEqual(result.status, HealthStatus.FAIL)
        self.assertEqual(result.reason_code, "key_missing")

    def test_env_file_missing_fails(self) -> None:
        result = self._run("check.env_key")
        self.assertEqual(result.status, HealthStatus.FAIL)
        self.assertEqual(result.reason_code, "artifact_missing")

    # live_store_state --------------------------------------------------------

    def _seed_current_store(self) -> None:
        self._add_file(self.profile_path, b"profile body")
        self._add_file(self.source_path, self.source_content)
        meta = {
            "generated_ts": 1,
            "token_estimate": 10,
            "sources": [
                {
                    "path": str(self.source_path),
                    "size": len(self.source_content),
                    "mtime_ticks": 0,
                    "hash": _fnv(self.source_content),
                }
            ],
        }
        self._add_file(
            self.store_dir / "profile-meta.json",
            json.dumps(meta).encode(),
        )
        self._add_file(
            self.store_dir / "summary-meta.json",
            json.dumps({"epoch": 3, "last_turn_id": "e3-t2"}).encode(),
        )
        transcript = "\n".join(
            [
                json.dumps({"epoch": 3, "turn_id": "e3-t1", "role": "user", "text": "hi"}),
                json.dumps(
                    {"epoch": 3, "turn_id": "e3-t2", "role": "assistant", "text": "hello"}
                ),
            ]
        )
        self._add_file(self.store_dir / "transcript.jsonl", transcript.encode())

    def test_store_absent_not_applicable(self) -> None:
        result = self._run("check.store_state")
        self.assertEqual(result.status, HealthStatus.NOT_APPLICABLE)
        self.assertEqual(result.reason_code, "live_store_absent")

    def test_store_current_passes(self) -> None:
        self._seed_current_store()
        result = self._run("check.store_state")
        self.assertEqual(result.status, HealthStatus.PASS, result.detail)
        self.assertEqual(result.value["pending_records"], 0)
        self.assertFalse(result.value["profile_stale"])

    def test_store_stale_profile_warns(self) -> None:
        self._seed_current_store()
        self.ops.files[self.source_path] = b"changed source content"
        result = self._run("check.store_state")
        self.assertEqual(result.status, HealthStatus.WARNING)
        self.assertEqual(result.reason_code, "profile_stale")

    def test_store_pending_summary_warns_without_content(self) -> None:
        self._seed_current_store()
        extra = (
            json.dumps(
                {
                    "epoch": 4,
                    "turn_id": "e4-t1",
                    "role": "user",
                    "text": "SECRET-RECORD-TEXT",
                }
            )
            + "\n"
        )
        self.ops.files[self.store_dir / "transcript.jsonl"] += extra.encode()
        result = self._run("check.store_state")
        self.assertEqual(result.status, HealthStatus.WARNING)
        self.assertEqual(result.reason_code, "summary_pending")
        self.assertEqual(result.value["pending_records"], 1)
        self.assertNotIn("SECRET-RECORD-TEXT", result.detail or "")

    # wake_kws_state -----------------------------------------------------

    def _seed_kws(self, complete: bool = True, venv: bool = True) -> None:
        self._add_file(self.kws_tokens, b"<blk> 0\n")
        if complete:
            for name in (
                "encoder-epoch-12-avg-2-chunk-16-left-64.int8.onnx",
                "decoder-epoch-12-avg-2-chunk-16-left-64.int8.onnx",
                "joiner-epoch-12-avg-2-chunk-16-left-64.int8.onnx",
            ):
                self._add_file(self.kws_dir / name, b"x")
        if venv:
            wake_root = self.kws_dir.parent
            self._add_file(wake_root / "venv" / "bin" / "python", b"")
            self.ops.paths[wake_root / "venv" / "lib" / "python3.14"
                           / "site-packages" / "sherpa_onnx"] = PathObservation(
                True, 0o755, "directory")

    def test_kws_absent_not_applicable(self) -> None:
        result = self._run("check.wake_kws")
        self.assertEqual(result.status, HealthStatus.NOT_APPLICABLE)
        self.assertEqual(result.reason_code, "wake_kws_absent")

    def test_kws_complete_passes_with_venv(self) -> None:
        self._seed_kws(complete=True, venv=True)
        result = self._run("check.wake_kws")
        self.assertEqual(result.status, HealthStatus.PASS, result.detail)
        self.assertTrue(result.value["sherpa_package"])

    def test_kws_incomplete_fails(self) -> None:
        self._seed_kws(complete=False, venv=False)
        result = self._run("check.wake_kws")
        self.assertEqual(result.status, HealthStatus.FAIL)
        self.assertEqual(result.reason_code, "wake_kws_incomplete")
        self.assertIn("encoder", result.detail or "")


if __name__ == "__main__":
    unittest.main()
