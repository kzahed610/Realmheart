#!/usr/bin/env python3
"""Agenda + rejected-file store (Phase 8 slice 7).

Mechanical CLI around state/agenda.json and state/rejected.json:
  agenda.py add --title T [--body B] [--route R] [--source S]
              [--safety auto|consult|never]
  agenda.py list [--status open|done|dropped]
  agenda.py done <id-prefix>
  agenda.py drop <id-prefix>
  agenda.py reject --route R --title T [--body B] [--reason X]
  agenda.py is-rejected --route R --title T [--body B]

Safety demotion (M-27, stricter allowlist semantics, owner
2026-12-30): an item may stay AUTO only when it is provably
safe-complete — a purely OBSERVATIONAL intent verb
(read/review/inspect/check/...), no sensitive or mutating
language anywhere in title/body (belt regex, so mixed intents
like "read the notes then wipe the cache" demote), and
inventoried provenance. Mutating verbs (fix/repair/prepare/
organize/...) are NOT auto-safe however benign they sound.
Anything else requested as auto demotes to consult.
Provenance is mandatory: empty/malformed source or route is
refused outright (no provenance, no agenda item).
Rejection is by content hash (same formula as gate_route.py
content_hash — keep in sync). Nothing here schedules or sends.

Pause (N-06): programmatic writes (add/set_status) refuse while
the pause sentinel exists. Explicit never-again rejects
(reject/reject-by-id — user taps) still land while paused: they
are user refusals whose §7 durability beats pause silence; the
§21B preference promotion stays pause-refused via
preferences.append_preference (documented asymmetry).

Provenance (N-12 residual, accepted): the CLI --source/--route
defaults ("manual") satisfy the format inventory by construction
for explicit CLI invocations. The check is format-only, not an
identity verification — recorded here as an accepted residual.
"""

from __future__ import annotations

import argparse
import fcntl
import hashlib
import json
import os
import re
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
try:
    import preferences as _preferences_mod
except Exception:  # §21B promotion is an enhancement, never a reject dependency
    _preferences_mod = None

SENSITIVE_WORDS = (
    "payment", "password", "credential", "delete", "upload",
    "send ", "publish", "external", ".env",
)

# M-27: AUTO requires a positive OBSERVATIONAL intent signal. The old
# denylist-only demotion passed any destructive phrasing that avoided
# nine words ("wipe the cache", "transmit logs", "chmod +x"); the
# allowlist inverts the burden of proof. The sensitive-word demotion
# stays as a belt over mixed intents ("check, then delete ..."), and
# the mutating-verb belt (owner stricter fix 2026-12-30) demotes any
# title/body containing an action verb — including formerly-allowed
# fix/repair/prepare — so AUTO means read-only, mechanically.
SAFE_AUTO_RE = re.compile(
    r"\b(read|review|inspect|check|audit|diagnose|investigate|"
    r"summarize|summarise|monitor|watch|list|show|explain)\b"
)
MUTATING_RE = re.compile(
    r"\b(wipe|wiped|delete|deleted|remove|removed|move|moved|rename|renamed|"
    r"write|written|edit|edited|modify|modified|overwrite|overwritten|"
    r"truncate|truncated|chmod|chown|kill|killed|stop|stopped|restart|"
    r"restarted|install|installed|uninstall|uninstalled|upgrade|upgraded|"
    r"upload|uploaded|publish|published|transmit|transmitted|deploy|"
    r"deployed|commit|committed|push|pushed|execute|executed|create|"
    r"created|append|appended|insert|inserted|patch|patched|migrate|"
    r"migrated|format|formatted|drop|dropped|destroy|destroyed|purge|"
    r"purged|clear|cleared|reset|replaced|fix|fixed|repair|repaired|"
    r"prepare|prepared|draft|drafted|organize|organised|organized|sort|"
    r"sorted|tidy|tidied|update|updated|change|changed|send|sent)\b"
)
_SOURCE_RE = re.compile(r"^[a-z][a-z0-9_-]*(:[A-Za-z0-9_.\-]+)?$")


def _source_inventoried(source: str) -> bool:
    return bool(source) and bool(_SOURCE_RE.match(source.strip()))


def content_hash(route: str, title: str, body: str) -> str:
    """Must match gate_route.content_hash exactly."""
    normalized_body = " ".join(body.lower().split())
    raw = f"{route}\n{title.strip().lower()}\n{normalized_body}"
    return hashlib.sha256(raw.encode("utf-8")).hexdigest()


def _read_array(path: Path) -> list:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        return data if isinstance(data, list) else []
    except (OSError, ValueError):
        return []


class _CorruptStore(Exception):
    pass


def _read_rejected(root: Path) -> list:
    """Strict rejected.json read (P8-F05): corrupt/unreadable is
    NOT an empty list. Callers fail closed (refuse add/reject,
    treat unknown as rejected) instead of fail-open []."""
    path = root / "state" / "rejected.json"
    if not path.is_file():
        return []
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError, UnicodeDecodeError) as exc:
        raise _CorruptStore(str(path)) from exc
    if not isinstance(data, list):
        raise _CorruptStore(str(path))
    return data


def _write_array(path: Path, items: list) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(items, ensure_ascii=False) + "\n", encoding="utf-8")
    tmp.replace(path)


def _demote(title: str, body: str, safety: str, source: str = "") -> tuple[str, bool]:
    """AUTO survives only when provably safe-complete (M-27 stricter):
    observational verb present, no sensitive/mutating language,
    inventoried source. Format-only provenance residual documented
    in the module docstring (accepted, owner-visible)."""
    if safety != "auto":
        return safety, False
    hay = f"{title} {body}".lower()
    if any(w in hay for w in SENSITIVE_WORDS):
        return "consult", True
    if MUTATING_RE.search(hay):
        return "consult", True
    if not _source_inventoried(source):
        return "consult", True
    if not SAFE_AUTO_RE.search(hay):
        return "consult", True
    return safety, False


class _StoreLock:
    """Exclusive flock on state/.agenda.lock for RMW sections
    (round-42 MINOR fold-in). Falls back unlocked if the lock
    file cannot be opened."""
    def __init__(self, root: Path):
        self.root = root
        self.handle = None
    def __enter__(self):
        try:
            (self.root / "state").mkdir(parents=True, exist_ok=True)
            self.handle = open(self.root / "state" / ".agenda.lock", "a+")
            fcntl.flock(self.handle, fcntl.LOCK_EX)
        except OSError:
            self.handle = None
        return self
    def __exit__(self, *exc):
        if self.handle is not None:
            try:
                fcntl.flock(self.handle, fcntl.LOCK_UN)
                self.handle.close()
            except OSError:
                pass
        return False


def add_item(root: Path, title: str, body: str, route: str, source: str,
             safety: str, now=time.time, expected_outcome: str = "",
             horizon: str = "", cost_estimate: str = "",
             checkpoint: str = "", proposal_path: str = "",
             proposal_command: str = "", proposal_permissions: str = "") -> dict:
    with _StoreLock(root):
        return _add_item_locked(root, title, body, route, source, safety, now,
                                expected_outcome, horizon, cost_estimate,
                                checkpoint, proposal_path, proposal_command,
                                proposal_permissions)


def _add_item_locked(root: Path, title: str, body: str, route: str, source: str,
                     safety: str, now=time.time,
                     expected_outcome: str = "", horizon: str = "",
                     cost_estimate: str = "", checkpoint: str = "",
                     proposal_path: str = "", proposal_command: str = "",
                     proposal_permissions: str = "") -> dict:
    # M-27: provenance is mandatory — no provenance, no agenda item.
    digest = content_hash(route, title, body)
    if (root / "pause").exists():
        return {"created": False, "reason": "paused", "id": digest[:12]}
    if not _source_inventoried(source) or not route.strip():
        return {"created": False, "reason": "provenance_required",
                "id": digest[:12]}
    path = root / "state" / "agenda.json"
    items = _read_array(path)
    for it in items:
        if isinstance(it, dict) and it.get("hash") == digest and it.get("status") == "open":
            return {"created": False, "reason": "duplicate-open", "id": digest[:12]}
    # A rejected idea never becomes an agenda item.
    try:
        rejected = _read_rejected(root)
    except _CorruptStore:
        return {"created": False, "reason": "rejected_unreadable",
                "id": digest[:12]}
    if any(isinstance(e, dict) and e.get("hash") == digest for e in rejected):
        return {"created": False, "reason": "rejected", "id": digest[:12]}
    # M-26 (§21A): at most 3 open long-horizon seeds (mechanically
    # enforced here; the wake template instructs the same cap).
    if horizon.strip().lower() == "long":
        long_open = sum(
            1 for it in items
            if isinstance(it, dict) and it.get("status") == "open"
            and str(it.get("horizon", "")).strip().lower() == "long")
        if long_open >= 3:
            return {"created": False, "reason": "horizon_long_cap",
                    "id": digest[:12]}
    final_safety, demoted = _demote(title, body, safety, source)
    item = {
        "id": digest[:12], "hash": digest, "ts": int(now()),
        "title": title, "body": body[:2000], "route": route,
        "provenance": {"source": source, "route": route, "hash": digest[:12]},
        "expected_outcome": expected_outcome[:500],
        # §21A long-horizon seeding fields (M-26): note-first items carry
        # horizon/cost/checkpoint so a later resumed pass can pick them
        # up; empty for ordinary items.
        "horizon": horizon[:40], "cost_estimate": cost_estimate[:200],
        "checkpoint": checkpoint[:500],
        "safety": final_safety, "demoted_from": "auto" if demoted else None,
        "status": "open",
    }
    # L-15: structured scaffold-proposal fields (§5: exact path,
    # command, permissions). Present only when a proposal supplied
    # any of them — ordinary items keep their exact legacy shape.
    if proposal_path or proposal_command or proposal_permissions:
        item["proposal"] = {
            "path": proposal_path[:500],
            "command": proposal_command[:500],
            "permissions": proposal_permissions[:200],
        }
    items.append(item)
    _write_array(path, items)
    return {"created": True, "id": item["id"], "safety": final_safety, "demoted": demoted}


def set_status(root: Path, id_prefix: str, status: str) -> dict:
    with _StoreLock(root):
        return _set_status_locked(root, id_prefix, status)


def _set_status_locked(root: Path, id_prefix: str, status: str) -> dict:
    if (root / "pause").exists():
        return {"updated": None, "reason": "paused"}
    path = root / "state" / "agenda.json"
    items = _read_array(path)
    for it in items:
        if isinstance(it, dict) and it.get("id", "").startswith(id_prefix):
            it["status"] = status
            _write_array(path, items)
            return {"updated": it["id"], "status": status}
    return {"updated": None, "reason": "not-found"}


def reject(root: Path, route: str, title: str, body: str, reason: str,
           now=time.time) -> dict:
    with _StoreLock(root):
        return _reject_locked(root, route, title, body, reason, now)


def _reject_locked(root: Path, route: str, title: str, body: str, reason: str,
                   now=time.time) -> dict:
    digest = content_hash(route, title, body)
    path = root / "state" / "rejected.json"
    try:
        entries = _read_rejected(root)
    except _CorruptStore:
        return {"rejected": False, "reason": "rejected_unreadable",
                "id": digest[:12]}
    if any(isinstance(e, dict) and e.get("hash") == digest for e in entries):
        return {"rejected": False, "reason": "already-rejected", "id": digest[:12]}
    entries.append({"hash": digest, "title": title, "route": route,
                    "ts": int(now()), "reason": reason})
    _write_array(path, entries)
    # Drop any matching open agenda item.
    agenda_path = root / "state" / "agenda.json"
    items = _read_array(agenda_path)
    changed = False
    for it in items:
        if isinstance(it, dict) and it.get("hash") == digest and it.get("status") == "open":
            it["status"] = "dropped"
            changed = True
    if changed:
        _write_array(agenda_path, items)
    # M-26 (§21B): an explicit never-again tap is also a live preference
    # — promote it (confidence 1.0; live overrides mined priors).
    # Best-effort: promotion failure never breaks the §7 reject record.
    # While paused, append_preference refuses and the reject still lands.
    if _preferences_mod is not None:
        try:
            _preferences_mod.append_preference(
                root, action_class="never-again", user_response="rejected",
                inferred=f"never re-propose: {title}",
                confidence=1.0, source="agenda:reject",
                agenda_id=digest[:12],
                provenance=f"rejected route={route} hash={digest[:12]}",
                now=now)
        except Exception:
            pass
    return {"rejected": True, "id": digest[:12]}


def reject_by_id(root: Path, notice_id: str, now=time.time) -> dict:
    """Reject using the pending-approvals record for a card id
    (widget Never-again button). Looks up route/title/body.
    Card ids carry a "gate-" prefix; pending ids are bare hashes."""
    wanted = notice_id.removeprefix("gate-")
    pending = _read_array(root / "state" / "pending-approvals.json")
    for entry in pending:
        if isinstance(entry, dict) and entry.get("id") == wanted:
            return reject(root, str(entry.get("route", "manual")),
                          str(entry.get("title", "")), str(entry.get("body", "")),
                          "user-never-again", now=now)
    return {"rejected": False, "reason": "not-found", "id": notice_id}


def is_rejected(root: Path, route: str, title: str, body: str) -> bool:
    digest = content_hash(route, title, body)
    try:
        entries = _read_rejected(root)
    except _CorruptStore:
        return True  # fail closed: unknown state counts as rejected
    return any(isinstance(e, dict) and e.get("hash") == digest
               for e in entries)


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_add = sub.add_parser("add")
    p_add.add_argument("--title", required=True)
    p_add.add_argument("--body", default="")
    p_add.add_argument("--route", default="manual")
    p_add.add_argument("--source", default="manual")
    p_add.add_argument("--safety", choices=("auto", "consult", "never"), default="consult")
    p_add.add_argument("--expected-outcome", default="")
    p_add.add_argument("--horizon", default="")
    p_add.add_argument("--cost-estimate", default="")
    p_add.add_argument("--checkpoint", default="")

    p_list = sub.add_parser("list")
    p_list.add_argument("--status", default="open")

    for name in ("done", "drop", "consulted"):
        p = sub.add_parser(name)
        p.add_argument("id")

    p_rej = sub.add_parser("reject")
    p_rej.add_argument("--route", required=True)
    p_rej.add_argument("--title", required=True)
    p_rej.add_argument("--body", default="")
    p_rej.add_argument("--reason", default="user-never-again")

    p_byid = sub.add_parser("reject-by-id")
    p_byid.add_argument("id")

    p_check = sub.add_parser("is-rejected")
    p_check.add_argument("--route", required=True)
    p_check.add_argument("--title", required=True)
    p_check.add_argument("--body", default="")

    args = ap.parse_args(argv)
    try:
        return _dispatch(args)
    except OSError as exc:
        print(json.dumps({"error": type(exc).__name__}))
        return 1


def _dispatch(args) -> int:
    if args.cmd == "add":
        print(json.dumps(add_item(args.root, args.title, args.body, args.route,
                                  args.source, args.safety,
                                  expected_outcome=args.expected_outcome,
                                  horizon=args.horizon,
                                  cost_estimate=args.cost_estimate,
                                  checkpoint=args.checkpoint)))
    elif args.cmd == "list":
        items = [i for i in _read_array(args.root / "state" / "agenda.json")
                 if isinstance(i, dict) and i.get("status") == args.status]
        print(json.dumps(items, ensure_ascii=False, indent=1))
    elif args.cmd in ("done", "drop", "consulted"):
        print(json.dumps(set_status(args.root, args.id,
                                    {"done": "done", "drop": "dropped",
                                     "consulted": "consulted"}[args.cmd])))
    elif args.cmd == "reject":
        print(json.dumps(reject(args.root, args.route, args.title, args.body, args.reason)))
    elif args.cmd == "reject-by-id":
        print(json.dumps(reject_by_id(args.root, args.id)))
    elif args.cmd == "is-rejected":
        print("yes" if is_rejected(args.root, args.route, args.title, args.body) else "no")
    return 0


if __name__ == "__main__":
    sys.exit(main())
