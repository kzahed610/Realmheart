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


class EmptyDirCleanupTests(unittest.TestCase):
    """I-04: empty proactivity dirs removed after footprint execution."""

    def _helper(self):
        from realmheart_installer.uninstall.engine import (
            remove_empty_proactivity_dirs,
        )
        return remove_empty_proactivity_dirs

    def test_emptied_tree_including_root_removed(self) -> None:
        remove_empty = self._helper()
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "proactivity"
            deep = root / "scripts" / "gate"
            deep.mkdir(parents=True)
            victim = deep / "agenda.py"
            victim.write_text("x", encoding="utf-8")
            victim.unlink()
            removed = remove_empty(root, [str(victim)])
            self.assertFalse((root / "scripts").exists())
            self.assertFalse(root.exists())
            self.assertEqual(removed[0], str(deep))
            self.assertEqual(removed[-1], str(root))

    def test_preserved_file_keeps_parents(self) -> None:
        remove_empty = self._helper()
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "proactivity"
            kept_dir = root / "config"
            kept_dir.mkdir(parents=True)
            (kept_dir / "mine.yaml").write_text("user edits", encoding="utf-8")
            gone = root / "state" / "ledger.json"
            gone.parent.mkdir(parents=True)
            gone.write_text("[]", encoding="utf-8")
            gone.unlink()
            removed = remove_empty(root, [str(gone)])
            self.assertTrue((kept_dir / "mine.yaml").is_file())
            self.assertTrue(kept_dir.is_dir())
            self.assertTrue(root.is_dir())  # still holds config/
            self.assertFalse((root / "state").exists())
            self.assertEqual([str(root / "state")], removed)

    def test_symlink_dir_never_followed(self) -> None:
        remove_empty = self._helper()
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "proactivity"
            real = Path(temp) / "real"
            real.mkdir()
            (real / "f.txt").write_text("x", encoding="utf-8")
            link = root / "linkdir"
            link.parent.mkdir(parents=True)
            link.symlink_to(real, target_is_directory=True)
            victim = root / "state-dir" / "gone.txt"
            victim.parent.mkdir(parents=True)
            victim.write_text("x", encoding="utf-8")
            victim.unlink()
            remove_empty(root, [str(victim)])
            self.assertTrue(link.is_symlink())
            self.assertTrue((real / "f.txt").is_file())
            self.assertFalse((root / "state-dir").exists())

    def test_removed_path_equal_root_terminates_d_n01(self) -> None:
        # path == root used to climb past root to / forever
        # (Path('/').parent == '/'); now terminates and removes root.
        remove_empty = self._helper()
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "proactivity"
            root.mkdir(parents=True)
            removed = remove_empty(root, [str(root)])
            self.assertEqual(removed, [str(root)])
            self.assertFalse(root.exists())

    def test_executor_hook_removes_emptied_dirs_i04(self) -> None:
        # Integration: the executor's _cleanup_managed_footprint hook
        # (not just the helper) removes emptied proactivity dirs.
        from types import SimpleNamespace

        from realmheart_installer.uninstall.engine import (
            FootprintAction,
            UninstallConfigAction,
            UninstallExecutor,
            fingerprint_path,
        )
        with tempfile.TemporaryDirectory() as temp:
            config_home = Path(temp) / "config"
            pro = config_home / "realmheart" / "proactivity"
            victim = pro / "state" / "ledger.json"
            victim.parent.mkdir(parents=True)
            victim.write_text("[]", encoding="utf-8")
            entry = SimpleNamespace(
                target=str(victim),
                artifact_id="proactivity.tree.state",
                current_exists=True,
                baseline_existed=False,
                baseline_backup_path=None,
                keep_current_action=FootprintAction.REMOVE,
                current_fingerprint=fingerprint_path(victim),
                privileged=False,
            )
            executor = UninstallExecutor.__new__(UninstallExecutor)
            executor.plan = SimpleNamespace(
                footprint=[entry], preserved_paths=[], warnings=[])
            executor.paths = SimpleNamespace(config_home=config_home)
            executor.config_action = UninstallConfigAction.KEEP_CURRENT
            executor._removed = []
            executor._preserved = []
            executor._warnings = []
            executor._remove_unprivileged = (
                lambda current, expected=None, label=None: current.unlink())
            executor._cleanup_managed_footprint()
            self.assertFalse(victim.exists())
            self.assertFalse(pro.exists())
            self.assertIn(str(pro), executor._removed)

    def test_outside_paths_ignored(self) -> None:
        remove_empty = self._helper()
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp) / "proactivity"
            root.mkdir(parents=True)
            outside = Path(temp) / "elsewhere.txt"
            outside.write_text("x", encoding="utf-8")
            self.assertEqual(remove_empty(root, [str(outside)]), [])
            self.assertTrue(root.is_dir())


if __name__ == "__main__":
    unittest.main()
