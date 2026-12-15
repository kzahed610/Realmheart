"""Hermes profile detection + proactivity profile choice (hardening).

Contract: the installer recognises every Hermes profile (default at
$HERMES_HOME itself, named ones under profiles/<name>/ with a
config.yaml), defaults proactivity to the default profile, accepts
an explicit override, and records the choice for later
install/uninstall/wizard steps. Detection is pure filesystem — no
Hermes binary required.
"""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from . import _bootstrap  # noqa: F401
from realmheart_installer.hermes_profiles import (
    choose_profile,
    detect_profiles,
    hermes_home_for_name,
    hermes_root,
    profile_cli_args,
    recorded_profile_name,
    resolve_profile_choice,
)
from realmheart_installer.proactivity_init import (
    default_templates_dir,
    init_proactivity_tree,
    proactivity_root,
)


def _fake_home(root: Path, named: tuple[str, ...] = ("aurel", "luna")) -> Path:
    hermes = root / ".hermes"
    hermes.mkdir(parents=True)
    (hermes / "config.yaml").touch()
    for name in named:
        child = hermes / "profiles" / name
        child.mkdir(parents=True)
        (child / "config.yaml").touch()
    return root


def _detect(home: Path):
    # Explicit root keeps tests hermetic against an ambient
    # $HERMES_HOME in the test-runner environment.
    return detect_profiles(home, root=home / ".hermes")


class DetectionTests(unittest.TestCase):
    def test_default_only_when_no_profiles_dir(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            home = _fake_home(Path(temp), named=())
            detected = _detect(home)
            self.assertEqual([p.name for p in detected], ["default"])
            self.assertTrue(detected[0].is_default)
            self.assertEqual(detected[0].home, home / ".hermes")

    def test_named_profiles_sorted_and_default_first(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            home = _fake_home(Path(temp))
            detected = _detect(home)
            self.assertEqual(
                [p.name for p in detected], ["default", "aurel", "luna"]
            )
            self.assertEqual(
                detected[1].home, home / ".hermes" / "profiles" / "aurel"
            )

    def test_stray_dirs_without_config_are_ignored(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            home = _fake_home(Path(temp), named=())
            stray = home / ".hermes" / "profiles" / "half-made"
            stray.mkdir(parents=True)
            detected = _detect(home)
            self.assertEqual([p.name for p in detected], ["default"])

    def test_no_hermes_home_at_all_still_yields_default(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            detected = _detect(Path(temp))
            self.assertEqual([p.name for p in detected], ["default"])


class ChoiceTests(unittest.TestCase):
    def _detected(self, root: Path):
        return _detect(_fake_home(root))

    def test_none_resolves_to_default(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            profile = resolve_profile_choice(None, self._detected(Path(temp)))
            self.assertEqual(profile.name, "default")

    def test_explicit_valid_choice(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            profile = resolve_profile_choice("luna", self._detected(Path(temp)))
            self.assertEqual(profile.name, "luna")
            self.assertFalse(profile.is_default)

    def test_explicit_unknown_choice_lists_available(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            with self.assertRaises(ValueError) as ctx:
                resolve_profile_choice("ghost", self._detected(Path(temp)))
            message = str(ctx.exception)
            self.assertIn("ghost", message)
            self.assertIn("aurel", message)

    def test_interactive_prompt_empty_means_default(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            profile = choose_profile(
                self._detected(Path(temp)),
                interactive=True,
                input_fn=lambda _prompt: "",
            )
            self.assertEqual(profile.name, "default")

    def test_interactive_prompt_accepts_named_then_retries_garbage(self) -> None:
        answers = iter(["bogus", "aurel"])
        with tempfile.TemporaryDirectory() as temp:
            profile = choose_profile(
                self._detected(Path(temp)),
                interactive=True,
                input_fn=lambda _prompt: next(answers),
            )
            self.assertEqual(profile.name, "aurel")

    def test_noninteractive_ignores_prompt(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            def boom(_prompt: str) -> str:
                raise AssertionError("prompt must not be called")

            profile = choose_profile(
                self._detected(Path(temp)), interactive=False, input_fn=boom
            )
            self.assertEqual(profile.name, "default")

    def test_cli_args_omit_flag_for_default(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            detected = self._detected(Path(temp))
            by_name = {p.name: p for p in detected}
            self.assertEqual(profile_cli_args(by_name["default"]), [])
            self.assertEqual(
                profile_cli_args(by_name["aurel"]), ["--profile", "aurel"]
            )

    def test_hermes_home_for_name(self) -> None:
        root = Path("/tmp/hermes-home")
        self.assertEqual(hermes_home_for_name(root, "default"), root)
        self.assertEqual(
            hermes_home_for_name(root, "luna"), root / "profiles" / "luna"
        )


class PersistenceTests(unittest.TestCase):
    def test_init_records_profile_and_reads_back(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            cfg = Path(temp) / "cfg"
            report = init_proactivity_tree(
                cfg, default_templates_dir(), profile="aurel"
            )
            self.assertEqual(report["profile"], "aurel")
            recorded = (
                proactivity_root(cfg) / "state" / "proactivity-profile.txt"
            )
            self.assertEqual(recorded.read_text(encoding="utf-8"), "aurel\n")
            self.assertEqual(recorded_profile_name(cfg), "aurel")

    def test_recorded_defaults_when_absent(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            self.assertEqual(recorded_profile_name(Path(temp)), "default")

    def test_init_without_profile_leaves_record_untouched(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            cfg = Path(temp) / "cfg"
            init_proactivity_tree(cfg, default_templates_dir(), profile="luna")
            init_proactivity_tree(cfg, default_templates_dir())
            self.assertEqual(recorded_profile_name(cfg), "luna")


class PlannerExpansionTests(unittest.TestCase):
    def test_hermes_home_token_expands_per_profile(self) -> None:
        from realmheart_installer.planning.planner import InstallationPlanner

        planner = object.__new__(InstallationPlanner)
        with tempfile.TemporaryDirectory() as temp:
            home = _fake_home(Path(temp))
            planner.paths = type(
                "P",
                (),
                {
                    "home": home,
                    "config_home": home / "cfg",
                    "state_home": home / "state",
                },
            )()
            planner.prefix = Path(temp) / "prefix"
            planner.libexec = planner.prefix / "libexec"
            planner.sysconf = Path(temp) / "etc"
            import os
            from unittest import mock

            planner.hermes_profile = "luna"
            with mock.patch.dict(os.environ, {"HERMES_HOME": str(home / ".hermes")}):
                expanded = planner._expand_path(
                    "$HERMES_HOME/plugins/realmheart-companion/__init__.py"
                )
            self.assertEqual(
                expanded,
                str(home / ".hermes" / "profiles" / "luna"
                    / "plugins" / "realmheart-companion" / "__init__.py"),
            )
            planner.hermes_profile = "default"
            with mock.patch.dict(os.environ, {"HERMES_HOME": str(home / ".hermes")}):
                expanded_default = planner._expand_path("$HERMES_HOME/plugins/x.py")
            self.assertEqual(
                expanded_default, str(home / ".hermes" / "plugins" / "x.py")
            )

    def test_manifest_uses_hermes_home_token(self) -> None:
        text = (
            Path(__file__).resolve().parents[2]
            / "components"
            / "30-artifacts.toml"
        ).read_text(encoding="utf-8")
        self.assertIn("$HERMES_HOME/plugins/realmheart-companion/", text)
        self.assertNotIn("$HOME/.hermes/plugins/realmheart-companion/", text)


if __name__ == "__main__":
    unittest.main()
