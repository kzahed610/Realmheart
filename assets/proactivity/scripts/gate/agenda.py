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

Safety demotion: items asking for auto handling whose text
mentions sensitive actions (payment/delete/send/upload/
external/credentials) are demoted to consult automatically.
Rejection is by content hash (same formula as gate_route.py
content_hash — keep in sync). Nothing here schedules or sends.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys
import time
from pathlib import Path

SENSITIVE_WORDS = (
    "payment", "password", "credential", "delete", "upload",
    "send ", "publish", "external", ".env",
)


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


def _write_array(path: Path, items: list) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(items, ensure_ascii=False) + "\n", encoding="utf-8")
    tmp.replace(path)


def _demote(title: str, body: str, safety: str) -> tuple[str, bool]:
    if safety != "auto":
        return safety, False
    hay = f"{title} {body}".lower()
    if any(w in hay for w in SENSITIVE_WORDS):
        return "consult", True
    return safety, False


def add_item(root: Path, title: str, body: str, route: str, source: str,
             safety: str, now=time.time) -> dict:
    digest = content_hash(route, title, body)
    path = root / "state" / "agenda.json"
    items = _read_array(path)
    for it in items:
        if isinstance(it, dict) and it.get("hash") == digest and it.get("status") == "open":
            return {"created": False, "reason": "duplicate-open", "id": digest[:12]}
    # A rejected idea never becomes an agenda item.
    rejected = _read_array(root / "state" / "rejected.json")
    if any(isinstance(e, dict) and e.get("hash") == digest for e in rejected):
        return {"created": False, "reason": "rejected", "id": digest[:12]}
    final_safety, demoted = _demote(title, body, safety)
    item = {
        "id": digest[:12], "hash": digest, "ts": int(now()),
        "title": title, "body": body[:2000], "route": route,
        "provenance": {"source": source, "route": route, "hash": digest[:12]},
        "safety": final_safety, "demoted_from": "auto" if demoted else None,
        "status": "open",
    }
    items.append(item)
    _write_array(path, items)
    return {"created": True, "id": item["id"], "safety": final_safety, "demoted": demoted}


def set_status(root: Path, id_prefix: str, status: str) -> dict:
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
    digest = content_hash(route, title, body)
    path = root / "state" / "rejected.json"
    entries = _read_array(path)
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
    return {"rejected": True, "id": digest[:12]}


def is_rejected(root: Path, route: str, title: str, body: str) -> bool:
    digest = content_hash(route, title, body)
    return any(isinstance(e, dict) and e.get("hash") == digest
               for e in _read_array(root / "state" / "rejected.json"))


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

    p_list = sub.add_parser("list")
    p_list.add_argument("--status", default="open")

    for name in ("done", "drop"):
        p = sub.add_parser(name)
        p.add_argument("id")

    p_rej = sub.add_parser("reject")
    p_rej.add_argument("--route", required=True)
    p_rej.add_argument("--title", required=True)
    p_rej.add_argument("--body", default="")
    p_rej.add_argument("--reason", default="user-never-again")

    p_check = sub.add_parser("is-rejected")
    p_check.add_argument("--route", required=True)
    p_check.add_argument("--title", required=True)
    p_check.add_argument("--body", default="")

    args = ap.parse_args(argv)
    if args.cmd == "add":
        print(json.dumps(add_item(args.root, args.title, args.body, args.route,
                                  args.source, args.safety)))
    elif args.cmd == "list":
        items = [i for i in _read_array(args.root / "state" / "agenda.json")
                 if isinstance(i, dict) and i.get("status") == args.status]
        print(json.dumps(items, ensure_ascii=False, indent=1))
    elif args.cmd in ("done", "drop"):
        print(json.dumps(set_status(args.root, args.id,
                                    "done" if args.cmd == "done" else "dropped")))
    elif args.cmd == "reject":
        print(json.dumps(reject(args.root, args.route, args.title, args.body, args.reason)))
    elif args.cmd == "is-rejected":
        print("yes" if is_rejected(args.root, args.route, args.title, args.body) else "no")
    return 0


if __name__ == "__main__":
    sys.exit(main())
