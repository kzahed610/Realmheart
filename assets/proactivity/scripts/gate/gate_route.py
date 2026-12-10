#!/usr/bin/env python3
"""Proactivity gate route (Phase 8 slice 3, rules tier).

Receives event payloads (JSON on stdin or --payload-file):
  {"route": str, "title": str, "body": str, "urgency"?: str}

Verdict flow (all mechanical — zero model calls by construction):
  1. pause sentinel present        -> SILENT (reason: paused)
  2. same content hash seen within
     dedupe_hours                  -> SILENT (reason: duplicate)
  3. drop-pattern regex match
     (skipped for pass_routes)     -> SILENT (reason: rule:<i>)
  4. otherwise                     -> PASS: pending-approvals
     record + widget inbox card delivery attempt

Every verdict lands in logs/audit.jsonl. Drops write NO pending
record and NO card (step-3 exit criterion: dropped = zero
sessions/cards). --simulate computes the identical verdict but
writes only a simulate audit line.

Card delivery mirrors the realmheart-companion plugin protocol:
newline JSON {"tool":"inbox_card","id":...,"summary":...,
"urgency":...} over $XDG_RUNTIME_DIR/realmheart-companion.sock.
Widget absent -> graceful "unreachable" audit note, never a crash.

Stdout contract (webhook-friendly): "[SILENT]" on drop, else
"PASS <id>". Exit 0 normally, 2 on malformed payload.
Nothing here schedules, loops, or starts anything (ss20 R1).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import socket
import sys
import time
from pathlib import Path

LEDGER_PRUNE_SECONDS = 7 * 24 * 3600

# Failure-language guard: a payload mentioning failure is NEVER
# dropped by pattern, whatever else it also mentions (round-33:
# "backup FAILED ... last success yesterday" must pass).
DEFAULT_NEVER_DROP = [r"\b(fail|failed|failure|error|unhealthy|down|crash)\b"]


# ---------------------------------------------------------------- rules
def load_rules(root: Path) -> dict:
    """Tiny targeted parser for gate-rules.yaml (our own format):
    scalar `key: value` + string lists under `key:` with `- item`.
    Defaults: dedupe_hours=12, no patterns."""
    rules: dict = {
        "dedupe_hours": 12,
        "drop_patterns": [],
        "pass_routes": [],
        "never_drop_patterns": list(DEFAULT_NEVER_DROP),
    }
    cfg = root / "config" / "gate-rules.yaml"
    if not cfg.is_file():
        return rules
    current: str | None = None
    for raw in cfg.read_text(encoding="utf-8").splitlines():
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        if stripped.startswith("- ") and current in (
            "drop_patterns", "pass_routes", "never_drop_patterns",
        ):
            item = stripped[2:].strip()
            if len(item) >= 2 and item[0] == '"' and item[-1] == '"':
                # YAML double-quoted: unescape \\ (e.g. \\b -> \b regex)
                item = item[1:-1].replace("\\\\", "\\").replace('\\"', '"')
            elif len(item) >= 2 and item[0] == "'" and item[-1] == "'":
                item = item[1:-1]
            rules[current].append(item)
            continue
        if ":" in stripped:
            key, _, value = stripped.partition(":")
            key, value = key.strip(), value.strip()
            if key == "dedupe_hours":
                try:
                    rules["dedupe_hours"] = max(0, int(value))
                except ValueError:
                    pass
                current = None
            elif key in ("drop_patterns", "pass_routes", "never_drop_patterns"):
                if key == "never_drop_patterns":
                    rules[key] = []  # config replaces built-in defaults
                current = key
            else:
                current = None
    return rules


# ---------------------------------------------------------------- state
def _atomic_write_json(path: Path, payload) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False) + "\n", encoding="utf-8")
    tmp.replace(path)


def _read_json_array(path: Path) -> list:
    if not path.is_file():
        return []
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        return data if isinstance(data, list) else []
    except (ValueError, OSError):
        return []


def _append_audit(root: Path, entry: dict) -> None:
    try:
        logs = root / "logs"
        logs.mkdir(parents=True, exist_ok=True)
        with (logs / "audit.jsonl").open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(entry, ensure_ascii=False) + "\n")
    except OSError:
        pass  # audit is best-effort; never crash a verdict on logging


def _entry_ts(entry: dict) -> int:
    try:
        return int(entry.get("ts", 0))
    except (TypeError, ValueError):
        return 0


def content_hash(route: str, title: str, body: str) -> str:
    normalized_body = " ".join(body.lower().split())
    raw = f"{route}\n{title.strip().lower()}\n{normalized_body}"
    return hashlib.sha256(raw.encode("utf-8")).hexdigest()


# ---------------------------------------------------------------- card
def sock_path() -> Path:
    override = os.environ.get("REALMHEART_COMPANION_SOCK")
    if override:
        return Path(override)
    runtime = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    return Path(runtime) / "realmheart-companion.sock"


def deliver_card(notice_id: str, summary: str, urgency: str) -> str:
    """Returns 'delivered' or 'unreachable:<entry>'. Never raises."""
    payload = {"tool": "inbox_card", "id": notice_id, "summary": summary, "urgency": urgency}
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(5)
            sock.connect(str(sock_path()))
            sock.sendall((json.dumps(payload) + "\n").encode("utf-8"))
            data = b""
            while not data.endswith(b"\n") and len(data) < 65536:
                chunk = sock.recv(65536)
                if not chunk:
                    break
                data += chunk
        reply = json.loads(data.decode("utf-8"))
        return "delivered" if isinstance(reply, dict) and "result" in reply else "unreachable:bad-reply"
    except Exception as exc:  # widget absent is normal (testing phase)
        return f"unreachable:{type(exc).__name__}"


def _safe_search(pattern: str, text: str) -> bool:
    try:
        return re.search(pattern, text, re.IGNORECASE) is not None
    except re.error:
        return False


# ---------------------------------------------------------------- core
def process(payload: dict, root: Path, simulate: bool = False, now=time.time) -> dict:
    """Compute verdict and (unless simulate) persist. Returns verdict dict."""
    route = str(payload.get("route") or "manual-test")
    title = str(payload.get("title") or "")
    body = str(payload.get("body") or "")
    urgency = payload.get("urgency") if payload.get("urgency") in ("low", "normal", "urgent") else "normal"
    ts = int(now())
    digest = content_hash(route, title, body)
    rules = load_rules(root)
    result: dict = {"route": route, "hash": digest[:12], "simulate": simulate}

    paused = (root / "pause").exists()
    if paused:
        # Audit only: a paused drop must not poison the dedupe ledger.
        result.update(verdict="SILENT", reason="paused")
        _append_audit(root, {"ts": ts, **result})
        return result

    ledger_path = root / "state" / "ledger.json"
    ledger = [e for e in _read_json_array(ledger_path)
              if isinstance(e, dict) and ts - _entry_ts(e) <= LEDGER_PRUNE_SECONDS]
    window = int(rules["dedupe_hours"]) * 3600
    for entry in ledger:
        if entry.get("hash") == digest and ts - _entry_ts(entry) < window:
            result.update(verdict="SILENT", reason="duplicate")
            _append_audit(root, {"ts": ts, **result})
            return result

    haystack = f"{title} {body}"
    guarded = any(
        _safe_search(p, haystack) for p in rules["never_drop_patterns"]
    )
    if route not in rules["pass_routes"] and not guarded:
        for i, pattern in enumerate(rules["drop_patterns"]):
            try:
                if re.search(pattern, haystack, re.IGNORECASE):
                    result.update(verdict="SILENT", reason=f"rule:{i}")
                    if not simulate:
                        try:
                            ledger.append({"hash": digest, "ts": ts, "route": route, "verdict": "SILENT"})
                            _atomic_write_json(ledger_path, ledger)
                        except OSError:
                            pass
                    _append_audit(root, {"ts": ts, **result})
                    return result
            except re.error:
                continue  # broken pattern never drops: fail-open to PASS

    result.update(verdict="PASS", reason="rules-pass")
    if simulate:
        _append_audit(root, {"ts": ts, **result})
        return result

    # PASS side-effect order (round-33): pending FIRST, ledger only
    # after pending succeeds. A failed pending write must NOT poison
    # dedupe (retry stays possible) and must never crash the verdict.
    pending_path = root / "state" / "pending-approvals.json"
    pending = _read_json_array(pending_path)
    pending.append({
        "id": digest[:12], "ts": ts, "route": route, "title": title,
        "body": body[:2000], "urgency": urgency, "verdict": "PASS", "reason": "rules-pass",
    })
    try:
        _atomic_write_json(pending_path, pending)
    except OSError as exc:
        result["state_error"] = f"pending:{type(exc).__name__}"
        _append_audit(root, {"ts": ts, **result})
        return result

    try:
        ledger.append({"hash": digest, "ts": ts, "route": route, "verdict": "PASS"})
        _atomic_write_json(ledger_path, ledger)
    except OSError as exc:
        result["state_error"] = f"ledger:{type(exc).__name__}"

    summary = title or "(no title)"
    if body:
        summary = f"{summary}: {' '.join(body.split())[:160]}"
    result["card"] = deliver_card(f"gate-{digest[:12]}", summary, urgency)
    _append_audit(root, {"ts": ts, **result})
    return result


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--payload-file", type=Path)
    ap.add_argument("--simulate", action="store_true")
    args = ap.parse_args(argv)

    try:
        if args.payload_file:
            raw = args.payload_file.read_text(encoding="utf-8")
        elif not sys.stdin.isatty():
            raw = sys.stdin.read()
        else:
            print("error: no payload (use --payload-file or pipe JSON on stdin)", file=sys.stderr)
            return 2
        payload = json.loads(raw)
        if not isinstance(payload, dict):
            raise ValueError("payload must be a JSON object")
    except (ValueError, OSError) as exc:
        print(f"error: malformed payload: {exc}", file=sys.stderr)
        return 2

    try:
        result = process(payload, args.root, simulate=args.simulate)
    except Exception as exc:  # never lose an alert-turn silent-crash
        try:
            _append_audit(args.root, {
                "ts": int(time.time()), "verdict": "ERROR",
                "error": type(exc).__name__, "simulate": args.simulate,
            })
        except Exception:
            pass
        print("PASS error")
        return 0
    if result["verdict"] == "SILENT":
        print("[SILENT]")
    else:
        print(f"PASS {result['hash']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
