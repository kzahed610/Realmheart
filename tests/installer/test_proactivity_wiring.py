"""Slice 15: installer wiring — companion init step + uninstall footprint."""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from . import _bootstrap  # noqa: F401
from realmheart_maintenance.manifest import load_manifest
from realmheart_installer.components.bindings import (
    _init_proactivity_best_effort,
)
from realmheart_installer.uninstall import UninstallPlanner
from realmheart_installer.uninstall.models import FootprintAction
from tests.installer.test_uninstall import paths_for


class InitStepTests(unittest.TestCase):
    def test_creates_tree_in_temp_config_home(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            cfg = Path(temp) / "cfg"
            warning = _init_proactivity_best_effort(cfg)
            self.assertEqual(warning, "")
            root = cfg / "realmheart" / "proactivity"
            self.assertTrue((root / "config" / "gate-rules.yaml").is_file())
            self.assertTrue((root / "logs" / "audit.jsonl").is_file())
            self.assertFalse((root / "pause").exists())

    def test_failure_degrades_to_warning(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            blocker = Path(temp) / "a-file"
            blocker.write_text("x", encoding="utf-8")
            warning = _init_proactivity_best_effort(blocker)
            self.assertIn("could not be initialized", warning)


class UninstallFootprintTests(unittest.TestCase):
    def _plan(self, root: Path):
        paths = paths_for(root)
        registry = load_manifest(_bootstrap.REPO_ROOT / "components")
        planner = UninstallPlanner(
            paths=paths, source_root=_bootstrap.REPO_ROOT,
            transaction_id="RH-20261211-120000-INST", registry=registry)
        return planner.build()

    def test_proactivity_entries_classified(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            paths = paths_for(root)
            pro = paths.config_home / "realmheart" / "proactivity"
            # runtime data -> REMOVE
            (pro / "state").mkdir(parents=True)
            (pro / "state" / "ledger.json").write_text("[]", encoding="utf-8")
            (pro / "logs").mkdir(parents=True)
            (pro / "logs" / "audit.jsonl").write_text("", encoding="utf-8")
            # pristine template copy -> REMOVE
            (pro / "config").mkdir(parents=True)
            template = (_bootstrap.REPO_ROOT / "assets" / "proactivity"
                        / "config" / "gate-rules.yaml")
            (pro / "config" / "gate-rules.yaml").write_bytes(
                template.read_bytes())
            # user-edited -> PRESERVE_CONFLICT
            denied = _bootstrap.REPO_ROOT / "assets" / "proactivity" / "config" / "denylist.yaml"
            (pro / "config" / "denylist.yaml").write_bytes(
                denied.read_bytes() + b"\n# my edit\n")
            # symlink -> PRESERVE_CONFLICT
            (pro / "state" / "link").symlink_to("/etc/hostname")

            plan = self._plan(root)
            by_target = {e.target: e for e in plan.footprint
                         if e.artifact_id.startswith("proactivity.tree.")}
            self.assertEqual(
                by_target[str(pro / "state" / "ledger.json")].keep_current_action,
                FootprintAction.REMOVE)
            self.assertEqual(
                by_target[str(pro / "logs" / "audit.jsonl")].keep_current_action,
                FootprintAction.REMOVE)
            self.assertEqual(
                by_target[str(pro / "config" / "gate-rules.yaml")].keep_current_action,
                FootprintAction.REMOVE)
            self.assertEqual(
                by_target[str(pro / "config" / "denylist.yaml")].keep_current_action,
                FootprintAction.PRESERVE_CONFLICT)
            self.assertEqual(
                by_target[str(pro / "state" / "link")].keep_current_action,
                FootprintAction.PRESERVE_CONFLICT)

    def test_no_tree_no_entries(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            plan = self._plan(Path(temp))
            pro = [e for e in plan.footprint
                   if e.artifact_id.startswith("proactivity.tree.")]
            self.assertEqual(pro, [])


if __name__ == "__main__":
    unittest.main()
