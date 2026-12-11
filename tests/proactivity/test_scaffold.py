"""Slice 13: scaffold gate + reports backend tests."""

from __future__ import annotations

import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


def _load(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


import sys
sys.path.insert(0, str(REPO / "assets/proactivity/scripts/gate"))
sg = _load("scaffold_gate", REPO / "assets/proactivity/scripts/gate/scaffold_gate.py")
rp = _load("reports", REPO / "assets/proactivity/scripts/gate/reports.py")

NOW = 1_700_000_000


def _setup(root: Path, approved: str = "") -> None:
    (root / "config").mkdir(parents=True, exist_ok=True)
    (root / "config" / "consent-classes.yaml").write_text(
        "classes:\n"
        "  hypr_socket_hooks:\n"
        f"    approved: {approved == 'hypr_socket_hooks'}\n"
        "  cron_jobs:\n"
        f"    approved: {approved == 'cron_jobs'}\n"
        "    description: \"x\"\n",
        encoding="utf-8")
    (root / "config" / "signal-inventory.yaml").write_text(
        "sources:\n"
        "  - kind: hypr_event\n"
        "    selector: \"workspace\"\n"
        "  - kind: cron_job\n"
        "    selector: \"proactivity-*\"\n",
        encoding="utf-8")


class ScaffoldGateTests(unittest.TestCase):
    def test_allow_requires_both_locks(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            _setup(root, approved="hypr_socket_hooks")
            r = sg.run_gate(root, "hypr_socket_hooks", "hypr_event",
                            "workspace", now=lambda: NOW)
            self.assertEqual(r["verdict"], "ALLOW")
            self.assertEqual(sg.EXIT_CODES[r["verdict"]], 0)

    def test_refuse_class_when_not_approved(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            _setup(root)  # nothing approved
            r = sg.run_gate(root, "hypr_socket_hooks", "hypr_event",
                            "workspace", now=lambda: NOW)
            self.assertEqual(r["verdict"], "REFUSE_CLASS")

    def test_refuse_inventory_even_when_approved(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            _setup(root, approved="cron_jobs")
            r = sg.run_gate(root, "cron_jobs", "cron_job", "evil-job",
                            now=lambda: NOW)
            self.assertEqual(r["verdict"], "REFUSE_INVENTORY")
            # prefix glob matches
            r2 = sg.run_gate(root, "cron_jobs", "cron_job", "proactivity-x",
                             now=lambda: NOW)
            self.assertEqual(r2["verdict"], "ALLOW")

    def test_unknown_class_and_reports_written(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            _setup(root)
            r = sg.run_gate(root, "nope", "hypr_event", "workspace",
                            now=lambda: NOW)
            self.assertEqual(r["verdict"], "REFUSE_UNKNOWN")
            entries, corrupt = rp.list_reports(root, kind="scaffold")
            self.assertEqual((len(entries), corrupt), (1, 0))
            self.assertEqual(entries[0]["ref"]["verdict"], "REFUSE_UNKNOWN")

    def test_invalid_utf8_config_refuses_not_crashes(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "config").mkdir(parents=True, exist_ok=True)
            (root / "config" / "consent-classes.yaml").write_bytes(b"\xff\xfe garbage")
            (root / "config" / "signal-inventory.yaml").write_bytes(b"\xff\xfe")
            r = sg.run_gate(root, "hypr_socket_hooks", "hypr_event",
                            "workspace", now=lambda: NOW)
            self.assertEqual(r["verdict"], "REFUSE_UNKNOWN")

    def test_simulate_writes_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            _setup(root, approved="hypr_socket_hooks")
            sg.run_gate(root, "hypr_socket_hooks", "hypr_event", "workspace",
                        simulate=True, now=lambda: NOW)
            self.assertFalse((root / "state" / "reports.jsonl").exists())


class ReportsTests(unittest.TestCase):
    def test_append_list_filter_and_corrupt_tolerance(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            rp.append_report(root, "scaffold", "T1", "d", now=lambda: NOW)
            rp.append_report(root, "friction", "T2", now=lambda: NOW)
            path = root / "state" / "reports.jsonl"
            with path.open("a", encoding="utf-8") as fh:
                fh.write("not json\n")
                fh.write("[1,2]\n")
            all_entries, corrupt = rp.list_reports(root)
            self.assertEqual(len(all_entries), 2)
            self.assertEqual(corrupt, 2)
            scaffold, _ = rp.list_reports(root, kind="scaffold")
            self.assertEqual(len(scaffold), 1)
            limited, _ = rp.list_reports(root, limit=1)
            self.assertEqual(len(limited), 1)


if __name__ == "__main__":
    unittest.main()
