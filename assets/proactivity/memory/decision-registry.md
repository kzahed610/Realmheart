# Decision registry

Durable record of proactivity decisions (approvals, rejections,
threshold changes). One entry per decision, newest first:

## 2026-12-12 — R3 prompt registry populated (I-03)
- Trigger: internal audit audit I-03 — prompt approvals existed only as code
  comments + plan prose; no hash-verifiable record distinguished
  approved-current text from edited-since-approval text.
- Decision: registry below records sha256 of every in-repo prompt
  text, verified by `tests/proactivity/test_r3_registry.py` (any
  prompt edit without a registry update fails the suite).
- Rationale: R3 (ARCHITECTURE §20) is a process gate; the registry
  is its evidence artifact.

## Prompt approval hashes (sha256 of exact text)

| Prompt | Source | sha256 | Approver / origin |
|---|---|---|---|
| DECIDE_PROMPT | `scripts/gate/gate_route.py` | `f39f40b8d86ae2289c19a058fe20d527bd561436e62153463d542ff0fe766b8f` | owner, R3 slice 4; {rejected_digest} line amended 2026-12-12 (M-31, owner instruction) |
| ESCALATE_WAKE_TEMPLATE | `scripts/gate/gate_route.py` | `535df8a3171dec1fe8f4fb46ccfcc3602f6a6129092011bdb4625ad244104d3b` | owner, Option A slice 4b |
| Agenda paragraph (canonical in ESCALATE_WAKE_TEMPLATE; synced copy in `scripts/gate/agenda_prompt.md`) | `scripts/gate/gate_route.py` line 6 | `92fc75678354503536d869c8d3a4fe65b5dab4cb8796fdf13f2d6914ff83b2ea` | Slice 7 agenda block wired; de-duplicated 2026-12-12 (I-03) |
| HEARTBEAT WAKE_TEMPLATE | `scripts/gate/heartbeat_check.py` | `7458655b8cc1df3a93e3f7ddbd478005b5c7cc5f0fb86ef6cd9b98ff90f7e900` | Slice 9; §21A/§21B paragraphs added 2026-12-12 (M-26, owner instruction); Lane B noticing block added 2026-12-12 (owner approved design); schedule-burden check added 2026-12-13 (owner direction: suggest-only burden reduction, goal-preserving); conversation-first/user-context rewrite 2026-12-29 (5984267); reschedule-ts instruction + registry re-hash 2026-12-30 (REG-01) |
| MINING WAKE_TEMPLATE | `scripts/gate/session_mine_scope.py` | `29f3279c5d0b4d0e3c7330a4ff757e2e37c5c9ecd5c01dc3233e5166c8454bf8` | Mining slice (plan slice 10) |
| mining_extract_prompt.md (file bytes) | `scripts/gate/mining_extract_prompt.md` | `7a3ab57e83187354ef51ec7528ca6009b5ab8cfd00d94f65ac40241924385816` | Plan slice 10 ("approved") |
| wizard_prompt.md (file bytes) | `scripts/onboarding/wizard_prompt.md` | `85370da523b0674f9d0146a1a39c0aa8c4a5261eea281e0105a3ac04abdf1830` | Onboarding wizard (slice 1–3); doctrine tooling line amended 2026-12-12 (owner instruction); profile-targeting paragraph added 2026-12-13 (installer hardening) |
| Boot-briefing route prompt | Hermes `proactivity-boot-briefing` route config (EXTERNAL, outside repo) | — (external-owner; in-repo canonical payload is `boot_briefing.post_wake` in `scripts/gate/boot_briefing.py`) | External route registration |

## YYYY-MM-DD — <short title>
- Trigger:
- Decision:
- Rationale:
