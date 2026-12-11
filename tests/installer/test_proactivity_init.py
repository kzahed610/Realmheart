"""Phase 8 slice 1: proactivity runtime tree initialization.

Contract: creates ~/.config/realmheart/proactivity/ from shipped
templates with copy-if-absent semantics; never overwrites user
edits; never creates the pause sentinel; never starts anything.
"""

from __future__ import annotations

import tempfile
import unittest
from pathlib import Path

from . import _bootstrap  # noqa: F401
from realmheart_installer.proactivity_init import (
    default_templates_dir,
    init_proactivity_tree,
    proactivity_root,
)


class ProactivityInitTests(unittest.TestCase):
    def test_root_path_shape(self) -> None:
        root = proactivity_root(Path("/tmp/xdg-config"))
        self.assertEqual(root, Path("/tmp/xdg-config/realmheart/proactivity"))

    def test_creates_tree_and_copies_templates(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            config_home = Path(temp)
            report = init_proactivity_tree(config_home, default_templates_dir())
            root = proactivity_root(config_home)
            for sub in ("config", "state", "memory", "scripts", "logs"):
                self.assertTrue((root / sub).is_dir(), sub)
            self.assertTrue((root / "memory" / "session-handoffs").is_dir())
            self.assertTrue((root / "config" / "general.yaml").is_file())
            self.assertTrue((root / "config" / "privacy.yaml").is_file())
            self.assertTrue((root / "state" / "heartbeat-state.json").is_file())
            self.assertTrue((root / "state" / "ledger.json").is_file())
            self.assertTrue((root / "memory" / "decision-registry.md").is_file())
            self.assertTrue((root / "logs" / "audit.jsonl").is_file())
            self.assertEqual((root / "logs" / "audit.jsonl").read_text(), "")
            self.assertTrue((root / "README.md").is_file())
            # Nothing started: no pause sentinel, configs ship dormant.
            self.assertFalse((root / "pause").exists())
            general = (root / "config" / "general.yaml").read_text()
            self.assertIn("enabled: false", general)
            self.assertTrue(report["copied"])

    def test_copy_if_absent_preserves_user_edits(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            config_home = Path(temp)
            init_proactivity_tree(config_home, default_templates_dir())
            root = proactivity_root(config_home)
            cfg = root / "config" / "general.yaml"
            cfg.write_text("enabled: true  # user turned it on\n")
            audit = root / "logs" / "audit.jsonl"
            audit.write_text('{"event": "user-entry"}\n')
            report = init_proactivity_tree(config_home, default_templates_dir())
            self.assertTrue(cfg.read_text().startswith("enabled: true"))
            self.assertEqual(audit.read_text(), '{"event": "user-entry"}\n')
            self.assertIn(str(cfg), report["kept_existing"])
            self.assertFalse((root / "pause").exists())

    def test_idempotent(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            config_home = Path(temp)
            init_proactivity_tree(config_home, default_templates_dir())
            second = init_proactivity_tree(config_home, default_templates_dir())
            self.assertEqual(second["created_dirs"], [])
            self.assertEqual(second["created_files"], [])
            self.assertEqual(second["copied"], [])

    def test_missing_templates_dir_warns_m32(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            config_home = Path(temp)
            report = init_proactivity_tree(
                config_home, Path(temp) / "no-such-templates")
            self.assertIn("warning", report)
            self.assertEqual(report["copied"], [])

    def test_symlink_destination_never_written_through_l20(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            config_home = Path(temp)
            outside = Path(temp) / "outside-target.yaml"
            outside.write_text("mine\n", encoding="utf-8")
            root = proactivity_root(config_home)
            (root / "config").mkdir(parents=True)
            link = root / "config" / "general.yaml"
            link.symlink_to(outside)
            report = init_proactivity_tree(config_home, default_templates_dir())
            self.assertEqual(outside.read_text(), "mine\n")
            self.assertTrue(link.is_symlink())
            self.assertIn(str(link), report["kept_existing"])


if __name__ == "__main__":
    unittest.main()
