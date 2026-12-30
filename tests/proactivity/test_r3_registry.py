"""I-03: R3 registry drift checks.

Every in-repo prompt text's sha256 must appear in
assets/proactivity/memory/decision-registry.md, and the synced
agenda_prompt.md copy must match the canonical escalate paragraph
byte-for-byte (after its header). Editing a prompt without updating
the registry fails here — that is the point of the registry.

Run: python3 -m unittest tests.proactivity.test_r3_registry
"""

from __future__ import annotations

import hashlib
import importlib.util
import re
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
ASSETS = REPO / "assets/proactivity"


def _load(name: str, rel: str):
    spec = importlib.util.spec_from_file_location(name, ASSETS / rel)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _sha(data) -> str:
    if isinstance(data, str):
        data = data.encode("utf-8")
    return hashlib.sha256(data).hexdigest()


class R3RegistryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.registry = (ASSETS / "memory/decision-registry.md").read_text(
            encoding="utf-8")
        cls.gate = _load("gate_route", "scripts/gate/gate_route.py")
        cls.hb = _load("heartbeat_check", "scripts/gate/heartbeat_check.py")
        cls.mine = _load("session_mine_scope",
                         "scripts/gate/session_mine_scope.py")

    def _registry_hash(self, label_prefix: str) -> str | None:
        # N-12: label-bound rows — a hash registered under the WRONG
        # label must fail (containment-only checks let permuted
        # hashes pass). Label cell is column 1, sha column 3.
        for line in self.registry.splitlines():
            cells = [c.strip() for c in line.split("|")]
            if len(cells) > 3 and cells[1].startswith(label_prefix):
                m = re.search(r"[0-9a-f]{64}", cells[3])
                return m.group(0) if m else None
        return None

    def test_code_prompt_hashes_registered(self) -> None:
        for label, text in (
            ("DECIDE_PROMPT", self.gate.DECIDE_PROMPT),
            ("ESCALATE_WAKE_TEMPLATE", self.gate.ESCALATE_WAKE_TEMPLATE),
            ("HEARTBEAT WAKE_TEMPLATE", self.hb.WAKE_TEMPLATE),
            ("MINING WAKE_TEMPLATE", self.mine.WAKE_TEMPLATE),
        ):
            self.assertEqual(self._registry_hash(label), _sha(text),
                             f"{label} row hash missing/stale in decision-registry.md")

    def test_file_prompt_hashes_registered(self) -> None:
        for rel in ("scripts/gate/mining_extract_prompt.md",
                    "scripts/onboarding/wizard_prompt.md"):
            digest = _sha((ASSETS / rel).read_bytes())
            label = Path(rel).name
            self.assertEqual(self._registry_hash(label), digest,
                             f"{rel} row hash missing/stale in decision-registry.md")

    def test_agenda_prompt_synced_to_canonical(self) -> None:
        canonical = self.gate.ESCALATE_WAKE_TEMPLATE.split("\n")[5]
        self.assertTrue(canonical.startswith("When your investigation surfaces"))
        self.assertEqual(self._registry_hash("Agenda paragraph"), _sha(canonical))
        body = (ASSETS / "scripts/gate/agenda_prompt.md").read_text(
            encoding="utf-8")
        marker = "<!-- canonical:"
        self.assertIn(marker, body)
        synced = body.split(marker, 1)[1].split("-->", 1)[1].strip()
        self.assertEqual(synced, canonical.strip())

    def test_boot_briefing_external_recorded(self) -> None:
        self.assertIn("EXTERNAL", self.registry)
        self.assertIn("proactivity-boot-briefing", self.registry)


if __name__ == "__main__":
    unittest.main()
