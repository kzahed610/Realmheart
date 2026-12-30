#!/usr/bin/env python3
"""Session-mining scope selector (Phase 8 slice 10, script tier).

Picks eligible Hermes sessions for review mining (§18):
ended within the configured window, not tiny, not running,
not title-denylisted, and new/changed since last review
(ledger last_message_id vs MAX(messages.id)). Selected
sessions are marked scoped at selection; reviewed is earned
only when --record ok results land (M-29), so an abandoned
pass stays eligible next run instead of being lost.

Owns the ledger (state/session-mining-ledger.json):
reviewed marks, review_failed attempts (retry <=2 passes,
then parked), validated result recording. --simulate
selects without writing. --record <file> validates and
applies agent-reported pass results; denylist-matching
candidate titles are dropped (backstop).

Config (schedules.yaml `mining:` block, wizard-set at first
heartbeat): window_days (30), per_pass_cap (10),
leaf_model ("" = verified-free guard; user may set a model
or allow_paid_override: true to override).

Wake instruction rendered here (single owner, like other
wakes); this script never POSTs — delivery is the caller's
(nightly enable step or manual run).
"""

from __future__ import annotations

import argparse
import fcntl
import json
import os
import sqlite3
import sys
import time
import uuid
from pathlib import Path

WAKE_TEMPLATE = """[PROACTIVITY MINING — session review pass {pass_id}]
Eligible sessions (script-selected; marked scoped — record outcomes with --record, unrecorded sessions reappear next pass): {session_list}. Budget this pass: <= {max_calls} helper calls.
Window: sessions ended within {window_days} days; depth chosen at first heartbeat.
For each session: delegate_task ONE disposable leaf, pinned to a verified :free/local model, with the extraction prompt (scripts/gate/mining_extract_prompt.md).
{model_rule}
Collect candidates; drop anything already in rejected.json, existing agendas, or open loops (silently).
Survivors -> consult agendas with provenance (session id + message ref).
Record pass results/failures via session_mine_scope.py --record <file> before replying. If nothing survives, reply exactly MINING_OK."""

FREE_RULE = ("If no free leaf model is configured, STOP and report — "
             "never spend paid calls on mining.")
OVERRIDE_RULE = ("Leaf model per user config ({leaf_model}); paid override "
                 "enabled by user choice.")
# M-29: a configured leaf is only trusted when it is explicitly free by
# name (:free suffix) or local (local: prefix) — mere presence of a
# leaf_model string no longer authorizes anything.
# N-12 accepted residual: leaf trust is name-based only (no OpenRouter
# metadata verification as in gate H-08); recorded as an accepted §18
# deviation — leaves are governor-counted disposable calls.
FREE_LEAF_RULE = ("Leaf model per user config ({leaf_model}); free/local "
                  "by name — never substitute a paid model.")
CANDIDATE_TYPES = {"open_question", "pending_decision", "dropped_thread"}


def _read_json(path: Path, default):
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return default


def _atomic_write_json(path: Path, payload) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False) + "\n", encoding="utf-8")
    tmp.replace(path)


def _load_ledger(root: Path) -> dict:
    data = _read_json(root / "state" / "session-mining-ledger.json", {})
    if not isinstance(data, dict) or not isinstance(data.get("entries"), dict):
        return {"entries": {}, "passes": []}
    if not isinstance(data.get("passes"), list):
        data["passes"] = []
    return data


def load_mining_config(root: Path) -> dict:
    cfg = {"window_days": 30, "per_pass_cap": 10,
           "leaf_model": "", "allow_paid_override": False}
    path = root / "config" / "schedules.yaml"
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError:
        return cfg
    in_mining = False
    for line in lines:
        stripped = line.strip()
        if stripped.startswith("mining:"):
            in_mining = True
            continue
        if in_mining:
            if line and not line[0].isspace() and stripped:
                break
            if ":" in stripped:
                key, _, val = stripped.partition(":")
                key, val = key.strip(), val.strip().strip('"').strip("'")
                if key == "window_days":
                    try:
                        cfg["window_days"] = max(1, int(val))
                    except ValueError:
                        pass
                elif key == "per_pass_cap":
                    try:
                        cfg["per_pass_cap"] = max(1, int(val))
                    except ValueError:
                        pass
                elif key == "leaf_model":
                    cfg["leaf_model"] = val
                elif key == "allow_paid_override":
                    cfg["allow_paid_override"] = val.lower() in ("true", "yes", "on")
    return cfg


def load_title_denylist(root: Path) -> list[str]:
    path = root / "config" / "denylist.yaml"
    subs: list[str] = []
    try:
        lines = path.read_text(encoding="utf-8").splitlines()
    except OSError:
        return subs
    in_block = False
    for line in lines:
        stripped = line.strip()
        if stripped.startswith(("title_substrings:", "deny_title_substrings:")):
            in_block = True
            continue
        if in_block:
            if stripped.startswith("-"):
                subs.append(stripped[1:].strip().strip('"').strip("'").lower())
            elif stripped and not line[0].isspace():
                break
    return [s for s in subs if s]


def select_sessions(db_path: Path, ledger: dict, cfg: dict,
                    denied_subs: list[str], now_ts: int) -> list[dict]:
    window_start = now_ts - cfg["window_days"] * 86400
    entries = ledger.get("entries", {})
    con = sqlite3.connect(f"file:{db_path}?mode=ro", uri=True)
    try:
        rows = con.execute(
            "SELECT id, title, ended_at, message_count FROM sessions "
            "WHERE ended_at IS NOT NULL AND ended_at >= ? "
            "AND message_count >= 5 ORDER BY ended_at DESC LIMIT 500",
            (window_start,),
        ).fetchall()
        eligible: list[dict] = []
        for sid, title, ended_at, count in rows:
            title_l = (title or "").lower()
            if any(s in title_l for s in denied_subs):
                continue
            entry = entries.get(sid)
            state = entry.get("state") if isinstance(entry, dict) else None
            attempts = int(entry.get("attempts", 0)) if isinstance(entry, dict) else 0
            if state == "parked":
                continue
            if state == "review_failed" and attempts >= 3:
                continue
            row = con.execute(
                "SELECT MAX(id) FROM messages WHERE session_id = ?", (sid,)
            ).fetchone()
            last_msg = int(row[0]) if row and row[0] is not None else 0
            if isinstance(entry, dict) and entry.get("last_message_id") == last_msg \
                    and state == "reviewed":
                continue  # unchanged and properly reviewed (recorded)
            # M-29: "scoped" (selected by an earlier pass that never
            # recorded) and "review_failed" both stay eligible — an
            # abandoned pass must not permanently skip sessions.
            eligible.append({
                "session_id": sid,
                "title": (title or "")[:80],
                "ended_at": int(ended_at),
                "message_count": int(count),
                "last_message_id": last_msg,
            })
            if len(eligible) >= cfg["per_pass_cap"]:
                break
        return eligible
    finally:
        con.close()


def render_wake(pass_id: str, eligible: list[dict], cfg: dict) -> str:
    listing = "; ".join(
        f"{e['session_id']} ({e['message_count']} msgs)" for e in eligible)
    leaf = str(cfg.get("leaf_model") or "")
    if cfg.get("allow_paid_override"):
        rule = OVERRIDE_RULE.format(leaf_model=leaf or "(configured)")
    elif leaf.endswith(":free") or leaf.startswith("local:"):
        rule = FREE_LEAF_RULE.format(leaf_model=leaf)
    else:
        # M-29: unconfigured OR merely-named (possibly paid) leaf_model
        # falls back to the stop-and-report rule.
        rule = FREE_RULE
    return (WAKE_TEMPLATE
            .replace("{pass_id}", pass_id)
            .replace("{session_list}", listing or "(none)")
            .replace("{max_calls}", str(len(eligible)))
            .replace("{window_days}", str(cfg["window_days"]))
            .replace("{model_rule}", rule))


def _paused(root: Path) -> bool:
    # H-09: line-one pause sentinel (collection tier). While paused,
    # mining must not select/mark sessions — a mark made while the user
    # believes sensing is off would permanently skip those sessions.
    return (root / "pause").exists()


def run_scope(root: Path, db_path: Path, simulate: bool = False,
              now=time.time) -> dict:
    ts = int(now())
    pass_id = "mine-" + uuid.uuid4().hex[:8]
    if _paused(root) and not simulate:
        # Simulate stays available: it is a read-only preview that
        # marks nothing. A real pass refuses outright.
        return {"ts": ts, "pass_id": pass_id, "paused": True,
                "eligible": [], "marked": 0, "instruction": ""}
    cfg = load_mining_config(root)
    denied = load_title_denylist(root)
    if simulate:
        ledger = _load_ledger(root)
        eligible = select_sessions(db_path, ledger, cfg, denied, ts)
        return {"ts": ts, "pass_id": pass_id, "simulate": True,
                "window_days": cfg["window_days"], "eligible": eligible,
                "instruction": render_wake(pass_id, eligible, cfg)}
    # Select+mark+write serialized under the ledger flock (same lock
    # as run_record): concurrent passes cannot double-mark or lose
    # updates — the section-18 mark-before-emit guarantee.
    lock_path = root / "state" / "session-mining-ledger.json.lock"
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    with open(lock_path, "a+", encoding="utf-8") as lock_fh:
        fcntl.flock(lock_fh.fileno(), fcntl.LOCK_EX)
        ledger = _load_ledger(root)
        eligible = select_sessions(db_path, ledger, cfg, denied, ts)
        entries = ledger.setdefault("entries", {})
        for e in eligible:
            prev = entries.get(e["session_id"], {}) if isinstance(entries.get(e["session_id"]), dict) else {}
            # M-29: scope marks "scoped", NOT "reviewed" — reviewed is
            # earned only when run_record lands the pass outcome. An
            # abandoned pass therefore re-offers its sessions next time.
            entries[e["session_id"]] = {
                "state": "scoped",
                "last_message_id": e["last_message_id"],
                "scoped_at": ts,
                "attempts": int(prev.get("attempts", 0)),
                "candidates": prev.get("candidates", []),
            }
        ledger.setdefault("passes", []).append(
            {"pass_id": pass_id, "ts": ts, "sessions": [e["session_id"] for e in eligible]})
        _atomic_write_json(root / "state" / "session-mining-ledger.json", ledger)
    return {"ts": ts, "pass_id": pass_id, "simulate": False,
            "window_days": cfg["window_days"], "eligible": eligible,
            "marked": len(eligible),
            "instruction": render_wake(pass_id, eligible, cfg)}


def run_record(root: Path, record_path: Path, now=time.time) -> dict:
    ts = int(now())
    if _paused(root):
        return {"ts": ts, "action": "record_refused_paused",
                "applied": 0, "dropped": 0}
    payload = _read_json(record_path, None)
    if not isinstance(payload, dict) or not isinstance(payload.get("results"), list):
        return {"ts": ts, "action": "record_invalid", "reason": "bad_shape"}
    denied = load_title_denylist(root)
    lock_path = root / "state" / "session-mining-ledger.json.lock"
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    dropped = 0
    applied = 0
    with open(lock_path, "a+", encoding="utf-8") as lock_fh:
        fcntl.flock(lock_fh.fileno(), fcntl.LOCK_EX)
        ledger = _load_ledger(root)
        entries = ledger.setdefault("entries", {})
        for item in payload["results"]:
            if not isinstance(item, dict):
                continue
            sid = item.get("session_id")
            if sid not in entries:
                dropped += 1
                continue
            entry = entries[sid]
            if item.get("status") == "failed":
                attempts = int(entry.get("attempts", 0)) + 1
                entry["attempts"] = attempts
                entry["state"] = "parked" if attempts >= 3 else "review_failed"
                entry["failed_at"] = ts
            elif item.get("status") == "ok":
                cands = item.get("candidates")
                clean = []
                if isinstance(cands, list):
                    for c in cands[:5]:
                        if not isinstance(c, dict):
                            continue
                        # M-29: candidate types are a closed enum (the
                        # extraction prompt's three values); anything
                        # else — including a MISSING or non-string type
                        # (N-12: no silent dropped_thread default) —
                        # is dropped, never stored.
                        raw_type = c.get("type")
                        ctype = str(raw_type)[:32] if isinstance(raw_type, str) else ""
                        if ctype not in CANDIDATE_TYPES:
                            dropped += 1
                            continue
                        title = str(c.get("title", ""))[:80]
                        if any(s in title.lower() for s in denied):
                            dropped += 1
                            continue
                        clean.append({
                            "type": ctype,
                            "title": title,
                            "why": str(c.get("why", ""))[:200],
                            "message_ref": str(c.get("message_ref", ""))[:64],
                        })
                entry["state"] = "reviewed"
                entry["candidates"] = clean
                entry["recorded_at"] = ts
            else:
                dropped += 1
                continue
            applied += 1
        _atomic_write_json(root / "state" / "session-mining-ledger.json", ledger)
    return {"ts": ts, "action": "recorded", "applied": applied, "dropped": dropped}


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--db", type=Path,
                    default=Path.home() / ".hermes" / "state.db")
    ap.add_argument("--simulate", action="store_true")
    ap.add_argument("--record", type=Path, default=None,
                    help="apply agent-reported pass results from this JSON file")
    args = ap.parse_args(argv)
    if args.record:
        out = run_record(args.root, args.record)
        print(json.dumps(out, ensure_ascii=False))
        return 2 if out.get("action") in ("record_invalid", "record_refused_paused") else 0
    print(json.dumps(run_scope(args.root, args.db, simulate=args.simulate),
                     ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
