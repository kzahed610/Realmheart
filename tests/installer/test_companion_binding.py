"""Focused tests for the hermes-companion installer binding helpers."""
from __future__ import annotations

import stat
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from . import _bootstrap  # noqa: F401
from realmheart_installer.components.bindings import (
    _find_hermes,
    _run_hermes_plugin_command,
    default_installer_bindings,
)


def _fake_hermes(directory: Path, body: str) -> str:
    script = directory / "hermes"
    script.write_text(f"#!/bin/sh\n{body}\n", encoding="utf-8")
    script.chmod(script.stat().st_mode | stat.S_IEXEC)
    return str(script)


class CompanionBindingTests(unittest.TestCase):
    def test_binding_is_registered(self) -> None:
        binding = default_installer_bindings().get("hermes-companion")
        self.assertIsNotNone(binding)
        self.assertTrue(callable(binding.install))

    def test_enable_success(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            hermes = _fake_hermes(Path(temp), 'echo "plugin enabled"')
            ok, detail = _run_hermes_plugin_command(hermes, "enable")
            self.assertTrue(ok)
            self.assertIn("plugin enabled", detail)

    def test_enable_failure_reports_output(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            hermes = _fake_hermes(
                Path(temp), 'echo "unknown plugin" >&2; exit 3')
            ok, detail = _run_hermes_plugin_command(hermes, "enable")
            self.assertFalse(ok)
            self.assertIn("unknown plugin", detail)

    def test_missing_binary_never_raises(self) -> None:
        ok, detail = _run_hermes_plugin_command(
            "/nonexistent/hermes-binary", "enable")
        self.assertFalse(ok)
        self.assertIn("could not run", detail)

    def test_find_hermes_accepts_owned_executable(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            bindir = Path(temp) / "bin"
            bindir.mkdir()
            fake = _fake_hermes(bindir, 'echo ok')
            with patch.dict("os.environ", {"PATH": str(bindir)}):
                self.assertEqual(_find_hermes(), str(Path(fake).resolve()))

    def test_find_hermes_rejects_world_writable_parent(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            bindir = Path(temp) / "bin"
            bindir.mkdir()
            _fake_hermes(bindir, 'echo planted')
            bindir.chmod(0o777)
            with patch.dict("os.environ", {"PATH": str(bindir)}):
                self.assertIsNone(_find_hermes())


if __name__ == "__main__":
    unittest.main()
