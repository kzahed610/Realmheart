"""Slice 7: agenda store + rejected-file gate integration tests."""

from __future__ import annotations

import importlib.util
import json
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]


def _load(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(
        name, REPO / "assets/proactivity/scripts/gate" / rel)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


agenda = _load("agenda", "agenda.py")
gate = _load("gate_route_agenda", "gate_route.py")


class AgendaTests(unittest.TestCase):
    def test_corrupt_rejected_fails_closed(self) -> None:
        # P8-F05: corrupt rejected.json must refuse, not []-open.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "state").mkdir(parents=True, exist_ok=True)
            (root / "state" / "rejected.json").write_text("{corrupt", encoding="utf-8")
            r = agenda.add_item(root, "Some idea", "body", "manual",
                                "manual", "consult", now=lambda: 10)
            self.assertFalse(r["created"])
            self.assertEqual(r["reason"], "rejected_unreadable")
            self.assertTrue(agenda.is_rejected(root, "manual", "Some idea", "body"))
            rj = agenda.reject(root, "manual", "Other", "", "why", now=lambda: 11)
            self.assertFalse(rj["rejected"])
            self.assertEqual(rj["reason"], "rejected_unreadable")

    def test_add_demote_and_dedupe(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            r = agenda.add_item(root, "Review backup failure", "rsync exit 23",
                                "backup-sync", "escalate", "auto", now=lambda: 10)
            self.assertTrue(r["created"])
            self.assertEqual(r["safety"], "auto")
            # M-27 stricter: mutating intent ("fix") demotes even with a
            # benign tone — AUTO is observational-only now.
            r = agenda.add_item(root, "Fix backup failure", "rsync exit 23",
                                "backup-sync", "escalate", "auto", now=lambda: 10)
            self.assertTrue(r["created"])
            self.assertEqual(r["safety"], "consult")
            self.assertTrue(r["demoted"])
            # sensitive word demotes auto -> consult
            r = agenda.add_item(root, "Delete old snapshots", "cleanup payment archive",
                                "manual", "manual", "auto", now=lambda: 11)
            self.assertTrue(r["created"])
            self.assertEqual(r["safety"], "consult")
            self.assertTrue(r["demoted"])
            # duplicate open item refused
            r = agenda.add_item(root, "Review backup failure", "rsync exit 23",
                                "backup-sync", "escalate", "auto", now=lambda: 12)
            self.assertFalse(r["created"])
            self.assertEqual(r["reason"], "duplicate-open")

    def test_safe_complete_allowlist_and_provenance_m27(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            # Destructive phrasing with no safe verb: demotes (the old
            # nine-word denylist passed all of these as AUTO).
            for title in ("Wipe the cache", "rm old snapshots",
                          "Transmit the logs", "chmod the script",
                          "Read the notes then wipe the cache",
                          "Check the config and update it",
                          "Prepare a summary draft"):
                r = agenda.add_item(root, title, "details", "manual",
                                    "manual", "auto", now=lambda: 10)
                self.assertTrue(r["created"], title)
                self.assertEqual(r["safety"], "consult", title)
                self.assertTrue(r["demoted"], title)
            # Safe verb but malformed provenance: demotes, never AUTO.
            r = agenda.add_item(root, "Review the build log", "", "manual",
                                "", "auto", now=lambda: 10)
            self.assertFalse(r["created"])
            self.assertEqual(r["reason"], "provenance_required")
            # Safe verb + inventoried source: stays AUTO.
            r = agenda.add_item(root, "Review the build log", "", "manual",
                                "session:abc123", "auto", now=lambda: 10,
                                expected_outcome="summary posted")
            self.assertTrue(r["created"])
            self.assertEqual(r["safety"], "auto")
            items = agenda._read_array(root / "state" / "agenda.json")
            item = [i for i in items if i["title"] == "Review the build log"][0]
            self.assertEqual(item["expected_outcome"], "summary posted")
            # consulted transition exists.
            out = agenda.set_status(root, item["id"], "consulted")
            self.assertEqual(out["status"], "consulted")

    def test_reject_blocks_readd_and_gate(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "config").mkdir(parents=True)
            (root / "config" / "gate-rules.yaml").write_text(
                "dedupe_hours: 12\ndrop_patterns: []\npass_routes: []\n", encoding="utf-8")
            agenda.add_item(root, "Weekly report", "digest", "manual-test",
                            "manual", "consult", now=lambda: 10)
            out = agenda.reject(root, "manual-test", "Weekly report", "digest",
                                "user-never-again", now=lambda: 11)
            self.assertTrue(out["rejected"])
            # agenda item dropped by rejection
            items = agenda._read_array(root / "state" / "agenda.json")
            self.assertEqual(items[0]["status"], "dropped")
            # re-add refused
            r = agenda.add_item(root, "Weekly report", "digest", "manual-test",
                                "manual", "consult", now=lambda: 12)
            self.assertFalse(r["created"])
            self.assertEqual(r["reason"], "rejected")
            # gate drops the identical payload as rejected, no ledger
            gr = gate.process({"route": "manual-test", "title": "Weekly report", "body": "digest"},
                              root, now=lambda: 1_700_000_000)
            self.assertEqual((gr["verdict"], gr["reason"]), ("SILENT", "rejected"))
            self.assertFalse((root / "state" / "ledger.json").exists())

    def test_status_transitions(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            r = agenda.add_item(root, "Task one", "", "manual", "manual", "consult",
                                now=lambda: 10)
            out = agenda.set_status(root, r["id"], "done")
            self.assertEqual(out["status"], "done")
            items = agenda._read_array(root / "state" / "agenda.json")
            self.assertEqual(items[0]["status"], "done")

    def test_wake_template_carries_doctrine(self) -> None:
        t = gate.ESCALATE_WAKE_TEMPLATE
        for fragment in ("COPY of the original", "Never expose user data",
                         "silence is success", "Never infer or resurrect",
                         "agenda.py add", "CONSULT"):
            self.assertIn(fragment, t)

    def test_drop_writes_dropped_status(self) -> None:
        # CLI verb "drop" maps to status "dropped" (not "drop").
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            r = agenda.add_item(root, "Task two", "", "manual", "manual", "consult",
                                now=lambda: 10)
            out = agenda.set_status(root, r["id"], "dropped")
            self.assertEqual(out["status"], "dropped")

    def test_drop_verb_end_to_end(self) -> None:
        # Round-43: main() drop verb must write "dropped".
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            r = agenda.add_item(root, "Task three", "", "manual", "manual", "consult",
                                now=lambda: 10)
            agenda.main(["--root", str(root), "drop", r["id"]])
            items = agenda._read_array(root / "state" / "agenda.json")
            self.assertEqual(items[0]["status"], "dropped")

    def test_escalate_payload_carries_rendered_doctrine(self) -> None:
        # Round-43: the wake body itself must carry the doctrine,
        # rendered by post_escalate from the canonical template.
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            env = root / "companion.env"
            env.write_text("PROACTIVITY_WEBHOOK_SECRET=sekret\n", encoding="utf-8")
            captured: list[bytes] = []

            class Resp:
                status = 202
                def __enter__(self):
                    return self
                def __exit__(self, *a):
                    return False

            def opener(req, timeout=None):
                captured.append(req.data)
                return Resp()

            detail = gate.post_escalate(
                {"route": "manual-test", "title": "CrashTitle", "body": "CrashBody",
                 "context": "ctx-here", "pending_id": "x1"},
                root, dict(gate.DECIDE_DEFAULTS), now=lambda: 1_700_000_000,
                env_file=env, opener=opener)
            self.assertEqual(detail, "escalate_posted")
            self.assertEqual(len(captured), 1)
            body = captured[0]
            self.assertIn(b"agenda.py add", body)
            self.assertIn(b"COPY of the original", body)
            self.assertIn(b"Event: CrashTitle :: CrashBody", body)
            self.assertIn(b"Context: ctx-here", body)

    def test_reject_by_id_from_pending(self) -> None:
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            state = root / "state"
            state.mkdir(parents=True)
            (state / "pending-approvals.json").write_text(json.dumps([
                {"id": "abc123", "route": "backup-sync", "title": "Backup FAILED", "body": "exit 23"},
            ]), encoding="utf-8")
            # card ids carry the gate- prefix; pending ids are bare
            out = agenda.reject_by_id(root, "gate-abc123", now=lambda: 42)
            self.assertTrue(out["rejected"])
            self.assertTrue(agenda.is_rejected(root, "backup-sync", "Backup FAILED", "exit 23"))
            # unknown id is a clean no-op
            out = agenda.reject_by_id(root, "nope", now=lambda: 43)
            self.assertFalse(out["rejected"])

    def test_hash_matches_gate_formula(self) -> None:
        self.assertEqual(
            agenda.content_hash("backup-sync", "Backup FAILED", "rsync  exit   23"),
            gate.content_hash("backup-sync", "Backup FAILED", "rsync  exit   23"),
        )


if __name__ == "__main__":
    unittest.main()
