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
import hmac as _hmac
import math
import json
import os
import re
import socket
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path

LEDGER_PRUNE_SECONDS = 7 * 24 * 3600

# Approved tier-2 prompt (user R3 review). Tokens are
# substituted via str.replace (values are plain text, no format).
# M-31 (R3 amendment, owner 2026-12-12): the {rejected_digest}
# line — §7 read-first: the decider sees a bounded digest of the
# rejected file (sha + count + capped titles/reasons), not counts
# only, so it can avoid re-proposing near-duplicates semantically.
# Exact-hash dedupe in process() remains the hard layer.
DECIDE_PROMPT = """You are the triage layer for a personal proactive assistant.
Decide ONE verdict for the payload below. Rules:
- SILENT: routine, expected, or already-handled; surfacing it
  would be noise. (E.g. successful routine backups, heartbeats.)
- INBOX: worth showing the user as a glanceable card, no action
  needed from them right now.
- APPROVAL: needs the user's decision/action, OR you are unsure.
  When in doubt, choose APPROVAL.
- ESCALATE: needs the main agent to investigate autonomously.
Reply with exactly three lines:
VERDICT: <SILENT|INBOX|APPROVAL|ESCALATE>
REASON: <one line, plain words>
CONFIDENCE: <0.0-1.0>
Context (metadata only): {context_snapshot}
Previously rejected ideas (never re-propose these or close variants): {rejected_digest}
Route: {route}
Payload: {title} :: {body}"""

sys.path.insert(0, str(Path(__file__).resolve().parent))
try:
    import friction as _friction_mod
    import reports as _reports_mod
except Exception:  # friction is an enhancement, never a gate dependency
    _friction_mod = None
    _reports_mod = None


DECIDE_DEFAULTS = {
    "enabled": False,
    "model": "gemini-3.5-flash-lite",
    "api_key_env": "GEMINI_API_KEY",
    "daily_limit": 20,
    "max_retries": 5,
    "escalate_daily_limit": 6,
    "circuit_threshold": 5,
    "circuit_cooldown_hours": 24,
    "allowed_models": [],
    "allow_paid_override": False,
}

# H-08 (Proactivity §0.3/§11): the one shipped free-tier pin, kept as a
# code constant so editing gate-rules.yaml can never redefine what
# "trusted free" means. DECIDE_DEFAULTS["model"] merely *starts* from
# this value; trust comes from here.
TRUSTED_FREE_DEFAULT_MODEL = "gemini-3.5-flash-lite"
FREE_MODEL_CACHE_SECONDS = 24 * 3600
RETRYABLE_STATUSES = {500, 502, 503, 504}
LOW_CONFIDENCE = 0.4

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
        "decision_tier": dict(DECIDE_DEFAULTS),
        "interrupt_budget": {"max_cards_per_day": 10},
        "friction": {"decay_ratio": 0.8, "decay_min_shown": 5},
    }
    cfg = root / "config" / "gate-rules.yaml"
    if not cfg.is_file():
        return rules
    current: str | None = None
    section: str | None = None
    for raw in cfg.read_text(encoding="utf-8").splitlines():
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        if stripped.startswith("- ") and current in (
            "drop_patterns", "pass_routes", "never_drop_patterns",
            "allowed_models",
        ):
            item = stripped[2:].strip()
            if len(item) >= 2 and item[0] == '"' and item[-1] == '"':
                # YAML double-quoted: unescape \\ (e.g. \\b -> \b regex)
                item = item[1:-1].replace("\\\\", "\\").replace('\\"', '"')
            elif len(item) >= 2 and item[0] == "'" and item[-1] == "'":
                item = item[1:-1]
            if current == "allowed_models":
                rules["decision_tier"]["allowed_models"].append(item)
            else:
                rules[current].append(item)
            continue
        if ":" in stripped:
            key, _, value = stripped.partition(":")
            key, value = key.strip(), value.strip()
            if raw.startswith((" ", "\t")) and section == "interrupt_budget":
                if key == "max_cards_per_day":
                    try:
                        rules["interrupt_budget"]["max_cards_per_day"] = max(0, int(value))
                    except ValueError:
                        pass
                continue
            if raw.startswith((" ", "\t")) and section == "friction":
                if key == "decay_ratio":
                    try:
                        rules["friction"]["decay_ratio"] = float(value)
                    except ValueError:
                        pass
                elif key == "decay_min_shown":
                    try:
                        rules["friction"]["decay_min_shown"] = max(1, int(value))
                    except ValueError:
                        pass
                continue
            if raw.startswith((" ", "\t")) and section == "decision_tier":
                tier = rules["decision_tier"]
                if key == "enabled":
                    tier["enabled"] = value.lower() in ("true", "yes", "on")
                elif key in ("daily_limit", "max_retries", "escalate_daily_limit",
                             "circuit_threshold", "circuit_cooldown_hours"):
                    try:
                        tier[key] = max(0, int(value))
                    except ValueError:
                        pass
                elif key == "allowed_models":
                    tier["allowed_models"] = []
                    current = "allowed_models"
                elif key == "allow_paid_override":
                    tier["allow_paid_override"] = value.lower() in ("true", "yes", "on")
                elif key in ("model", "api_key_env") and value:
                    tier[key] = value
                continue
            section = key if key in ("decision_tier", "interrupt_budget", "friction") else None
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


def load_denylist_patterns(root: Path) -> list[str]:
    """User denylist path patterns (config/denylist.yaml). Payloads
    referencing denied paths are dropped WITHOUT ledger writes
    (same no-poison rule as the pause sentinel)."""
    cfg = root / "config" / "denylist.yaml"
    if not cfg.is_file():
        return []
    patterns: list[str] = []
    current = False
    for raw in cfg.read_text(encoding="utf-8").splitlines():
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        if stripped.startswith("- ") and current:
            item = stripped[2:].strip()
            if len(item) >= 2 and item[0] == '"' and item[-1] == '"':
                item = item[1:-1].replace("\\\\", "\\").replace('\\"', '"')
            elif len(item) >= 2 and item[0] == "'" and item[-1] == "'":
                item = item[1:-1]
            patterns.append(item)
            continue
        if ":" in stripped:
            current = stripped.partition(":")[0].strip() == "deny_path_patterns"
    return patterns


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


def _corrupt_array_digest(path: Path) -> str | None:
    """L-14: sha256[:12] of a state file that exists but does not parse
    as a JSON array; None when absent or healthy. Lets callers audit a
    corrupt-state reset once per distinct corrupt content instead of
    silently treating the store as empty on every event."""
    if not path.is_file():
        return None
    try:
        raw = path.read_bytes()
        data = json.loads(raw.decode("utf-8"))
    except (OSError, ValueError, UnicodeDecodeError):
        try:
            return hashlib.sha256(path.read_bytes()).hexdigest()[:12]
        except OSError:
            return "unreadable"
    if not isinstance(data, list):
        return hashlib.sha256(raw).hexdigest()[:12]
    return None


def _append_audit(root: Path, entry: dict) -> None:
    try:
        logs = root / "logs"
        logs.mkdir(parents=True, exist_ok=True)
        with (logs / "audit.jsonl").open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(entry, ensure_ascii=False) + "\n")
    except OSError as exc:
        # L-14: audit loss must be visible (stderr), never silent —
        # but never crash a verdict on logging either.
        print(f"gate_route: audit append failed: {exc}", file=sys.stderr)


def _entry_ts(entry: dict) -> int:
    try:
        return int(entry.get("ts", 0))
    except (TypeError, ValueError):
        return 0


def content_hash(route: str, title: str, body: str, dedupe_key: str = "") -> str:
    normalized_body = " ".join(body.lower().split())
    raw = f"{route}\n{title.strip().lower()}\n{normalized_body}"
    if dedupe_key:
        # Occurrence-scoped identity (slice 11 reminders): same
        # text at a different occurrence is a different event.
        # Empty key keeps every pre-existing hash byte-identical.
        raw += f"\n{dedupe_key}"
    return hashlib.sha256(raw.encode("utf-8")).hexdigest()


# ---------------------------------------------------------------- decider
def companion_env_file() -> Path:
    state = os.environ.get("XDG_STATE_HOME") or str(Path.home() / ".local" / "state")
    return Path(state) / "realmheart" / "companion" / ".env"


def read_env_value(path: Path, name: str) -> str | None:
    """Values never logged; process env wins over the file."""
    if os.environ.get(name):
        return os.environ[name]
    try:
        for line in path.read_text(encoding="utf-8").splitlines():
            if line.startswith(name + "="):
                return line.split("=", 1)[1].strip().strip('"').strip("'") or None
    except OSError:
        return None
    return None


def context_snapshot_text(root: Path) -> str:
    """Bounded metadata-only context from the slice-2 collector.
    Titles are never included (privacy flag lives in the snapshot
    itself; class names + workspace only)."""
    try:
        ctx = json.loads((root / "state" / "context.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return "unknown"
    if not isinstance(ctx, dict):
        ctx = {}
    focused_raw = ctx.get("focused")
    focused = (focused_raw.get("class") if isinstance(focused_raw, dict) else None) or "none"
    classes = []
    windows_raw = ctx.get("windows")
    for w in (windows_raw if isinstance(windows_raw, list) else [])[:12]:
        cls = w.get("class") if isinstance(w, dict) else None
        if cls and cls not in classes:
            classes.append(cls)
    agenda_open = 0
    rejected_count = 0
    try:
        agenda = json.loads((root / "state" / "agenda.json").read_text(encoding="utf-8"))
        if isinstance(agenda, list):
            agenda_open = sum(1 for a in agenda if isinstance(a, dict) and a.get("status") == "open")
    except (OSError, ValueError):
        pass
    try:
        rej = json.loads((root / "state" / "rejected.json").read_text(encoding="utf-8"))
        if isinstance(rej, list):
            rejected_count = len(rej)
    except (OSError, ValueError):
        pass
    return (f"workspace={ctx.get('workspace')} focused={focused} "
            f"windows={','.join(classes) or 'none'} "
            f"agenda_open={agenda_open} rejected={rejected_count}")


def rejected_digest_text(root: Path) -> str:
    """M-31 (§7 read-first): bounded rejected-file digest for the
    decider prompt — file sha256[:12] + count + most recent titles/
    reasons, single-line scrubbed, per-field and total caps applied,
    denylist-matching entries omitted entirely. Exact-hash dedupe
    in process() stays the hard layer; this is the semantic layer."""
    path = root / "state" / "rejected.json"
    if not path.is_file():
        return "sha=none count=0"
    try:
        raw = path.read_bytes()
    except OSError:
        return "sha=unreadable count=unknown"
    sha = hashlib.sha256(raw).hexdigest()[:12]
    try:
        entries = json.loads(raw.decode("utf-8"))
    except (ValueError, UnicodeDecodeError):
        return f"sha={sha} count=unknown (unreadable)"
    if not isinstance(entries, list):
        return f"sha={sha} count=unknown (unreadable)"
    deny = load_denylist_patterns(root)
    parts: list[str] = []
    total = 0
    for e in entries[-12:]:
        if not isinstance(e, dict):
            continue
        title = " ".join(str(e.get("title") or "").split())[:80]
        reason = " ".join(str(e.get("reason") or "").split())[:80]
        if deny and any(_deny_search(p, f"{title} {reason}") for p in deny):
            continue
        item = f"{title} ({reason})" if reason else title
        if not item.strip():
            continue
        if total + len(item) > 1200:
            break
        parts.append(item)
        total += len(item) + 2
    suffix = "; ".join(parts) if parts else "none"
    return f"sha={sha} count={len(entries)}: {suffix}"


def gemini_transport(prompt: str, model: str, api_key: str,
                     endpoint_root: str | None = None) -> tuple[int, str]:
    """One generateContent POST. Returns (status, reply_text).
    Non-200 bodies are NOT returned (may echo request material).

    M-28 (recorded deviation, Proactivity §11 amendment 2026-12-10 +
    §13 amendment 2026-12-12): tiers 1+2 are collapsed into this one
    generative call by owner decision, and this transport speaks ONLY
    to the Gemini endpoint — `model` must be a Gemini id. A non-Gemini
    `:free` id passes the cost guard, then fails here (404-class) and
    the gate falls back to the rules verdict. Generalising the
    transport (or building the Decisions API tier-1) is future work,
    not silent drift."""
    root = (endpoint_root or "https://generativelanguage.googleapis.com").rstrip("/")
    url = f"{root}/v1beta/models/{model}:generateContent"
    payload = {
        "contents": [{"parts": [{"text": prompt}]}],
        "generationConfig": {"temperature": 0, "maxOutputTokens": 200},
    }
    req = urllib.request.Request(
        url,
        data=json.dumps(payload).encode("utf-8"),
        headers={"Content-Type": "application/json", "x-goog-api-key": api_key},
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=30) as resp:
            data = json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        return exc.code, ""
    except (urllib.error.URLError, TimeoutError, ValueError):
        return 503, ""  # transport trouble: retryable class
    parts = []
    try:
        for cand in data.get("candidates", []):
            for part in cand.get("content", {}).get("parts", []):
                if part.get("text"):
                    parts.append(part["text"])
    except AttributeError:
        return 502, ""
    return 200, "\n".join(parts)


def _quiet_active(root: Path, now) -> bool:
    """H-01: collector snapshot quiet verdict (fullscreen/game). The
    widget-side §6.3 producer is authoritative for surfacing; the gate
    mirrors it so wakes/cards are never *sent* into a quiet context
    either (Proactivity §10: alert tier never in quiet contexts)."""
    try:
        ctx = json.loads((root / "state" / "context.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return False
    if not isinstance(ctx, dict):
        return False
    quiet = ctx.get("quiet")
    return isinstance(quiet, dict) and quiet.get("active") is True


def _pacific_today(now) -> str:
    """Decider/escalate budget reset zone (M-25, §11): Pacific midnight
    aligns with Google quota resets. Falls back to UTC if tzdata is
    unavailable (still one consistent, documented zone)."""
    ts = now()
    try:
        from datetime import datetime
        from zoneinfo import ZoneInfo

        return datetime.fromtimestamp(ts, ZoneInfo("America/Los_Angeles")).strftime("%Y-%m-%d")
    except Exception:
        return time.strftime("%Y-%m-%d", time.gmtime(ts))


def _local_today(now) -> str:
    """Card-budget reset zone (M-25): local midnight — the user-facing
    interrupt budget follows the user's own day."""
    return time.strftime("%Y-%m-%d", time.localtime(now()))


def _counter_read(path: Path, key: str, today: str) -> int:
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
        if isinstance(data, dict) and data.get("date") == today:
            return int(data.get(key, 0))
    except (OSError, ValueError, TypeError):
        pass
    return 0


def _counter_charge(root: Path, filename: str, key: str, today: str,
                    limit: int) -> bool:
    """Flocked check-and-charge (M-25): True when this caller's unit
    was reserved under the cap. Concurrent webhook deliveries cannot
    both pass the pre-check and overshoot the daily limit."""
    import fcntl as _fcntl

    path = root / "state" / filename
    lock_path = root / "state" / (filename + ".lock")
    try:
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        with open(lock_path, "a+", encoding="utf-8") as fh:
            _fcntl.flock(fh.fileno(), _fcntl.LOCK_EX)
            current = _counter_read(path, key, today)
            if current >= limit:
                return False
            _atomic_write_json(path, {"date": today, key: current + 1})
            return True
    except OSError:
        return False  # cannot prove headroom -> do not dispatch


def _counter_release(root: Path, filename: str, key: str, today: str) -> None:
    """Roll back a reservation (failed POST/delivery) under flock."""
    import fcntl as _fcntl

    path = root / "state" / filename
    lock_path = root / "state" / (filename + ".lock")
    try:
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        with open(lock_path, "a+", encoding="utf-8") as fh:
            _fcntl.flock(fh.fileno(), _fcntl.LOCK_EX)
            current = _counter_read(path, key, today)
            if current > 0:
                _atomic_write_json(path, {"date": today, key: current - 1})
    except OSError:
        pass


def _budget_state(root: Path, now) -> dict:
    path = root / "state" / "decision-budget.json"
    today = _pacific_today(now)
    return {"path": path, "date": today,
            "calls": _counter_read(path, "calls", today)}


def _note_rate_limit(root: Path, route: str, model: str, ts: int) -> None:
    """429s are noted for the next heartbeat to notice (R3/D7)."""
    try:
        notes = root / "state" / "rate-limit-notes.jsonl"
        notes.parent.mkdir(parents=True, exist_ok=True)
        with notes.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps({"ts": ts, "route": route, "model": model, "status": 429}) + "\n")
    except OSError:
        pass


def parse_verdict(reply: str) -> tuple[str, float]:
    verdict = "APPROVAL"
    confidence = 0.0
    for line in reply.splitlines():
        up = line.strip().upper()
        if up.startswith("VERDICT:"):
            word = up.split(":", 1)[1].strip().split()[0] if up.split(":", 1)[1].strip() else ""
            if word in ("SILENT", "INBOX", "APPROVAL", "ESCALATE"):
                verdict = word
        elif up.startswith("CONFIDENCE:"):
            try:
                parsed = float(up.split(":", 1)[1].strip().split()[0])
                # NaN/Inf/out-of-range count as zero (round-35):
                # NaN comparisons are always False and would
                # otherwise bypass the low-confidence floor.
                confidence = parsed if math.isfinite(parsed) and 0.0 <= parsed <= 1.0 else 0.0
            except (ValueError, IndexError):
                pass
    if confidence < LOW_CONFIDENCE:
        verdict = "APPROVAL"
    return verdict, confidence




# -- Circuit breaker (slice 12, SS11): N consecutive tier failures
# auto-pause the decider for a cooldown instead of hammering a
# dead endpoint. Rules verdict still carries every event.
def _circuit_load(root: Path) -> dict:
    try:
        data = json.loads(
            (root / "state" / "tier-circuit.json").read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}


def _circuit_state(root: Path) -> tuple[dict, bool]:
    """(state, corrupt). M-30: corrupt = the file exists but cannot be
    read/parsed into a dict — distinct from a legitimately absent file,
    so callers can fail closed instead of silently resetting the streak."""
    path = root / "state" / "tier-circuit.json"
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except FileNotFoundError:
        return {}, False
    except (OSError, ValueError):
        return {}, True
    return (data, False) if isinstance(data, dict) else ({}, True)


def _pending_append(root: Path, entry: dict) -> None:
    """Append one pending notice under the pending flock (M-30: the
    circuit-trip notice and gate PASS writes share this lock so their
    read-modify-writes cannot lose each other's records). Raises OSError."""
    import fcntl as _fcntl

    pending_path = root / "state" / "pending-approvals.json"
    lock_path = root / "state" / "pending-approvals.json.lock"
    lock_path.parent.mkdir(parents=True, exist_ok=True)
    with open(lock_path, "a+", encoding="utf-8") as fh:
        _fcntl.flock(fh.fileno(), _fcntl.LOCK_EX)
        pending = _read_json_array(pending_path)
        pending.append(entry)
        _atomic_write_json(pending_path, pending)


def _circuit_decider(state: dict) -> dict:
    dec = state.get("decider")
    if not isinstance(dec, dict):
        dec = {"failures": 0, "paused_until": 0}
        state["decider"] = dec
    return dec


def _circuit_save_locked(root: Path, state: dict) -> None:
    path = root / "state" / "tier-circuit.json"
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(state, ensure_ascii=False) + "\n", encoding="utf-8")
    tmp.replace(path)


def _circuit_corrupt_audit_once(root: Path, ts: int, event: str = "corrupt_state") -> None:
    """N-08: audit corrupt circuit state once per distinct corrupt
    content (marker file), mirroring the ledger-corrupt pattern —
    never audit-spam per consult, never silent."""
    path = root / "state" / "tier-circuit.json"
    try:
        digest = hashlib.sha256(path.read_bytes()).hexdigest()[:16]
    except OSError:
        return
    marker = root / "state" / "circuit-corrupt.json"
    seen = None
    try:
        seen = json.loads(marker.read_text(encoding="utf-8")).get("sha")
    except (OSError, ValueError, AttributeError):
        pass
    if seen != digest:
        _append_audit(root, {"ts": ts, "route": "circuit-breaker",
                             "event": event, "circuit_sha": digest})
        try:
            _atomic_write_json(marker, {"sha": digest, "ts": ts})
        except OSError:
            pass


def _circuit_record_failure(root: Path, ts: int, threshold: int,
                            cooldown_hours: int, detail: str) -> bool:
    """Returns True exactly when this failure trips the breaker."""
    import fcntl as _fcntl

    lock_path = root / "state" / "tier-circuit.json.lock"
    try:
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        with open(lock_path, "a+", encoding="utf-8") as fh:
            _fcntl.flock(fh.fileno(), _fcntl.LOCK_EX)
            state, corrupt = _circuit_state(root)
            if corrupt:
                # N-08: never overwrite-heal corruption (the failure
                # streak would silently reset); preserve the file,
                # audit once per distinct corrupt content.
                _circuit_corrupt_audit_once(root, ts, event="corrupt_record_failure")
                return False
            dec = _circuit_decider(state)
            dec["failures"] = int(dec.get("failures", 0)) + 1
            dec["last_failure_ts"] = ts
            dec["last_error"] = detail[:120]
            tripped = False
            if dec["failures"] >= max(1, threshold) and int(dec.get("paused_until", 0)) <= ts:
                dec["paused_until"] = ts + max(0, cooldown_hours) * 3600
                tripped = True
            _circuit_save_locked(root, state)
    except OSError:
        # M-30: a flock/write failure must not vanish silently.
        try:
            _append_audit(root, {"ts": ts, "route": "circuit-breaker",
                                 "event": "record_failure_failed",
                                 "error": detail[:120]})
        except OSError:
            pass
        return False
    if tripped:
        _append_audit(root, {"ts": ts, "route": "circuit-breaker",
                             "event": "trip", "failures": dec["failures"],
                             "paused_until": dec["paused_until"],
                             "error": detail[:120]})
        _circuit_notify(root, ts, dec)
    return tripped


def _circuit_record_success(root: Path) -> None:
    import fcntl as _fcntl

    lock_path = root / "state" / "tier-circuit.json.lock"
    try:
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        with open(lock_path, "a+", encoding="utf-8") as fh:
            _fcntl.flock(fh.fileno(), _fcntl.LOCK_EX)
            state = _circuit_load(root)
            dec = _circuit_decider(state)
            if int(dec.get("failures", 0)) > 0:
                dec["failures"] = 0
                _circuit_save_locked(root, state)
    except OSError:
        pass


def _circuit_is_open(root: Path, ts: int) -> str:
    """Flocked open-check (M-30): 'open' | 'corrupt' | 'closed'.
    An elapsed cooldown resumes (clear + audit) inside the same lock,
    so concurrent consults cannot dispatch past a trip that lands
    between an unlocked read and the transport call."""
    import fcntl as _fcntl

    lock_path = root / "state" / "tier-circuit.json.lock"
    try:
        lock_path.parent.mkdir(parents=True, exist_ok=True)
        with open(lock_path, "a+", encoding="utf-8") as fh:
            _fcntl.flock(fh.fileno(), _fcntl.LOCK_EX)
            state, corrupt = _circuit_state(root)
            if corrupt:
                return "corrupt"
            dec = _circuit_decider(state)
            paused_until = int(dec.get("paused_until", 0))
            if paused_until > ts:
                return "open"
            if paused_until:
                dec["paused_until"] = 0
                dec["failures"] = 0
                _circuit_save_locked(root, state)
                _append_audit(root, {"ts": ts, "route": "circuit-breaker",
                                     "event": "resume"})
            return "closed"
    except OSError:
        return "corrupt"  # cannot prove closed -> fail closed (rules carry)


def _circuit_notify(root: Path, ts: int, dec: dict) -> None:
    """One pending notice per trip (surfaces in briefing/heartbeat).
    M-30: appended under the shared pending flock (_pending_append)."""
    try:
        _pending_append(root, {
            "id": f"circuit-{ts}", "ts": ts, "route": "circuit-breaker",
            "title": "AI decider paused (repeated failures)",
            "body": (f"{dec.get('failures', 0)} consecutive tier failures "
                     f"(last: {dec.get('last_error', '')}). Rules-only "
                     f"gate carries events until auto-resume."),
            "urgency": "normal", "verdict": "PASS",
            "reason": "circuit-trip",
        })
    except OSError:
        pass


def _fetch_openrouter_models() -> list | None:
    """Metadata-only GET (never a prompt POST): OpenRouter's public
    model list carries per-token pricing; genuine :free variants
    report "0" for prompt and completion. Returns None on any
    transport/parse failure (callers deny — fail-closed)."""
    try:
        req = urllib.request.Request(
            "https://openrouter.ai/api/v1/models",
            headers={"User-Agent": "realmheart-proactivity"})
        with urllib.request.urlopen(req, timeout=15) as resp:
            data = json.loads(resp.read().decode("utf-8"))
    except Exception:
        return None
    models = data.get("data") if isinstance(data, dict) else None
    return models if isinstance(models, list) else None


def _model_is_free_by_metadata(model: str, models: list) -> bool:
    for entry in models or []:
        if isinstance(entry, dict) and entry.get("id") == model:
            pricing = entry.get("pricing") or {}
            return (str(pricing.get("prompt", "")) == "0"
                    and str(pricing.get("completion", "")) == "0")
    return False


def _verify_free_model(model: str, root: Path, now, fetcher) -> bool:
    """§11 metadata verification for :free ids, cached 24h in
    state/model-free-cache.json. The :free suffix alone is never
    sufficient; absent/stale/unverifiable metadata denies."""
    ts = int(now())
    cache_path = root / "state" / "model-free-cache.json"
    cache: dict = {}
    try:
        loaded = json.loads(cache_path.read_text(encoding="utf-8"))
        if isinstance(loaded, dict):
            cache = loaded
    except (OSError, ValueError):
        pass
    verified = cache.get("models") if isinstance(cache.get("models"), dict) else {}
    # N-02: freshness is PER MODEL. Legacy entries (bare bools under a
    # global verified_at) migrate by inheriting the global timestamp
    # until individually re-verified; expired entries prune on write.
    legacy_ts = cache.get("verified_at", 0)
    legacy_ts = int(legacy_ts) if isinstance(legacy_ts, (int, float)) else 0

    def _entry_ts(entry) -> int:
        if isinstance(entry, dict):
            t = entry.get("verified_at", 0)
            return int(t) if isinstance(t, (int, float)) else 0
        return legacy_ts

    entry = verified.get(model)
    if isinstance(entry, dict) and isinstance(entry.get("free"), bool):
        if ts - _entry_ts(entry) < FREE_MODEL_CACHE_SECONDS:
            return bool(entry["free"])
    elif isinstance(entry, bool):
        if ts - legacy_ts < FREE_MODEL_CACHE_SECONDS:
            return entry
    models = fetcher()
    if models is None:
        return False  # deny on absence of metadata
    free = _model_is_free_by_metadata(model, models)
    verified[model] = {"free": free, "verified_at": ts}
    verified = {k: v for k, v in verified.items()
                if ts - _entry_ts(v) < FREE_MODEL_CACHE_SECONDS}
    try:
        _atomic_write_json(cache_path, {"models": verified})
    except OSError:
        pass
    return free


def _allowed_models_blocked(model: str, allowed: list, override: bool,
                            root: Path | None = None, now=time.time,
                            fetcher=None) -> bool:
    """Mechanical free-model guard (Proactivity §0.3/§11, H-08): True
    when the configured model must NOT be dispatched. Dispatch is
    allowed only when (a) the user explicitly set allow_paid_override,
    (b) the model is the pinned shipped free-tier default constant, or
    (c) the model is a :free id whose cost:0 metadata verifies.
    `allowed` no longer grants trust by itself — an allowlist entry is
    a naming convention, not a cost check — and the config-editable
    default no longer defines the trusted pin."""
    if override:
        return False
    if model == TRUSTED_FREE_DEFAULT_MODEL:
        return False
    if model.endswith(":free") and root is not None:
        return not _verify_free_model(model, root, now,
                                      fetcher or _fetch_openrouter_models)
    return True


def consult_decider(payload: dict, root: Path, tier: dict, now,
                    transport=gemini_transport, sleep=time.sleep,
                    env_file: Path | None = None, models_fetcher=None) -> dict:
    """Returns {outcome: verdict|None, detail: str, attempts: int}.
    outcome None = tier unavailable/failed; caller falls back to
    the rules verdict. 503/500-class: up to max_retries retries
    with exponential delays (1,2,4,8,16s...). 429: noted, no retry."""
    route = str(payload.get("route") or "manual-test")
    title = str(payload.get("title") or "")
    body = str(payload.get("body") or "")
    ts = int(now())
    # M-30: flocked open-check (also performs elapsed-cooldown resume).
    circuit = _circuit_is_open(root, ts)
    if circuit == "open":
        return {"outcome": None, "detail": "circuit_open", "attempts": 0}
    if circuit == "corrupt":
        _circuit_corrupt_audit_once(root, ts)
        return {"outcome": None, "detail": "circuit_corrupt", "attempts": 0}
    budget = _budget_state(root, now)
    limit = int(tier.get("daily_limit", 0))
    if budget["calls"] >= limit:
        return {"outcome": None, "detail": "budget_exceeded", "attempts": 0}
    # Mechanical free-model guard (P8-F10): unlisted models never
    # dispatch (zero calls); rules verdict carries the event.
    if _allowed_models_blocked(str(tier.get("model", "")),
                                tier.get("allowed_models") or [],
                                bool(tier.get("allow_paid_override")),
                                root=root, now=now, fetcher=models_fetcher):
        return {"outcome": None, "detail": "paid_model_blocked", "attempts": 0}
    api_key = read_env_value(env_file or companion_env_file(), tier.get("api_key_env", "GEMINI_API_KEY"))
    if not api_key:
        return {"outcome": None, "detail": "tier_unavailable:no_key", "attempts": 0}
    prompt = (DECIDE_PROMPT
              .replace("{context_snapshot}", context_snapshot_text(root))
              .replace("{rejected_digest}", rejected_digest_text(root))
              .replace("{route}", route)
              .replace("{title}", title[:500])
              .replace("{body}", body[:2000]))
    attempts = 0
    max_retries = int(tier.get("max_retries", 5))
    while True:
        # M-25: flocked check-and-charge per attempt (the authoritative
        # cap; the unlocked early read above only names the detail).
        if not _counter_charge(root, "decision-budget.json", "calls",
                               budget["date"], limit):
            return {"outcome": None, "detail": "budget_exceeded", "attempts": attempts}
        # M-30 TOCTOU narrow: re-check circuit state immediately
        # before dispatch (a trip landing since the entry check must
        # not let this call through); roll the charge back on abort.
        circuit_now = _circuit_is_open(root, ts)
        if circuit_now != "closed":
            _counter_release(root, "decision-budget.json", "calls", budget["date"])
            if circuit_now == "corrupt":
                _circuit_corrupt_audit_once(root, ts)
            return {"outcome": None, "detail": f"circuit_{circuit_now}",
                    "attempts": attempts}
        attempts += 1
        if transport is gemini_transport:
            status, reply = transport(prompt, tier.get("model", "gemini-3.5-flash-lite"),
                                      api_key, tier.get("endpoint") or None)
        else:
            status, reply = transport(prompt, tier.get("model", "gemini-3.5-flash-lite"), api_key)
        if status == 200 and reply:
            verdict, confidence = parse_verdict(reply)
            _circuit_record_success(root)
            return {"outcome": verdict, "detail": f"model:{confidence:.2f}", "attempts": attempts}
        if status == 429:
            _note_rate_limit(root, route, tier.get("model", ""), ts)
            return {"outcome": None, "detail": "rate_limited", "attempts": attempts}
        if status in RETRYABLE_STATUSES and attempts <= max_retries:
            sleep(min(2 ** (attempts - 1), 30))
            continue
        detail = f"tier_unavailable:http_{status}"
        _circuit_record_failure(
            root, ts, int(tier.get("circuit_threshold", 5)),
            int(tier.get("circuit_cooldown_hours", 24)), detail)
        return {"outcome": None, "detail": detail, "attempts": attempts}



# Canonical escalate wake prompt (registered on the Hermes
# `proactivity-escalate` route; update route + this together).
ESCALATE_WAKE_TEMPLATE = """[PROACTIVITY ESCALATE — autonomous investigation]
An event was escalated by the proactivity gate. Investigate it now without asking the user.
Event: {title} :: {body}
Context: {context}
Rules: diagnosis first, read-only. Make only changes that are reversible and clearly safe; anything destructive, external, or paid STOPs and becomes a card for the user instead. Autonomous work happens on a COPY of the original work: verify the copy works, then propose the fix to the user and only apply it to the original after they accept. Never expose user data externally (no uploads, posts, or sends) during investigation. When done, send ONE concise card via companion_inbox_card: what you found, what you did (if anything), what still needs the user. If it turns out to be noise, the card can simply say so.
When your investigation surfaces follow-up work worth tracking, append it with the agenda tool (~/.config/realmheart/proactivity/scripts/gate/agenda.py add), one item per distinct follow-up, terse title. Safety classes: AUTO only if reversible, local, and non-invasive; otherwise CONSULT. When in doubt, CONSULT. Never guess-drop a needed item. Never infer or resurrect agenda items from old chat context — only from this investigation. Never re-add an item the user has rejected (the tool refuses; do not work around it). If nothing is worth tracking, write nothing: silence is success.
Recent proactivity cards are recorded in ~/.config/realmheart/proactivity/state/pending-approvals.json and ~/.config/realmheart/proactivity/logs/audit.jsonl — read them if asked about earlier notices."""

ESCALATE_ROUTE = "proactivity-escalate"
ESCALATE_URL = "http://localhost:8644/webhooks/proactivity-escalate"


def _escalate_request(payload: dict, secret: str, ts: int):
    """(url, body_bytes, headers) for the generic-V2 webhook scheme:
    hex HMAC-SHA256(secret, "<epoch-seconds>.<body>")."""
    body = json.dumps(payload).encode("utf-8")
    stamp = str(ts)
    sig = _hmac.new(secret.encode(), stamp.encode() + b"." + body, hashlib.sha256).hexdigest()
    return ESCALATE_URL, body, {
        "Content-Type": "application/json",
        "X-Webhook-Timestamp": stamp,
        "X-Webhook-Signature-V2": sig,
    }




def deliver_escalate_socket(instruction: str) -> str:
    """Deliver an escalate packet to the PERSISTENT HOME/LIVE session
    via the companion socket (owner direction 2026-12-31): the widget
    routes by user setting (LIVE desk or HOME hidden queue) so the
    investigation lives in a permanent session, not a temp scout.
    Returns the widget result string; never raises."""
    payload = {"tool": "escalate", "instruction": instruction}
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(10)
            sock.connect(str(sock_path()))
            sock.sendall((json.dumps(payload) + "\n").encode("utf-8"))
            data = b""
            while not data.endswith(b"\n") and len(data) < 65536:
                chunk = sock.recv(65536)
                if not chunk:
                    break
                data += chunk
        reply = json.loads(data.decode("utf-8", errors="replace"))
        result = reply.get("result") if isinstance(reply, dict) else None
        return result if isinstance(result, str) and result else "unreachable:bad-reply"
    except Exception as exc:
        return f"unreachable:{type(exc).__name__}"


def post_escalate(payload: dict, root: Path, tier: dict, now,
                  env_file: Path | None = None, opener=None) -> str:
    """Fire the autonomous wake into the persistent HOME/LIVE session
    via the companion socket (owner direction 2026-12-31), falling
    back to the main-agent webhook route when the widget is absent.
    Returns a detail string; never raises. Daily-capped."""
    secret = read_env_value(env_file or companion_env_file(), "PROACTIVITY_WEBHOOK_SECRET")
    if not secret:
        # Socket delivery (below) needs no webhook secret; it is tried
        # first and only the webhook fallback requires one. Defer the
        # no_secret verdict until the socket attempt fails.
        secret = ""
    # M-25: reserve-before-POST under flock, rolled back on failure —
    # the flock is never held across the blocking POST (the old
    # charge-on-success-under-lock stalled concurrent escalations),
    # and Pacific reset zone matches the decider budget.
    today = _pacific_today(now)
    if not _counter_charge(root, "escalate-budget.json", "wakes", today,
                           int(tier.get("escalate_daily_limit", 6))):
        return "escalate_skipped:daily_cap"
    # Single-owner rendering (round-43): the gate renders the
    # canonical wake template into the payload; the Hermes route
    # template is just "{instruction}".
    rendered = dict(payload)
    rendered["instruction"] = (
        ESCALATE_WAKE_TEMPLATE
        .replace("{title}", str(payload.get("title", ""))[:500])
        .replace("{body}", str(payload.get("body", ""))[:2000])
        .replace("{context}", str(payload.get("context", ""))[:1000])
    )
    # Persistent-session delivery first (widget routes by setting).
    socket_result = deliver_escalate_socket(rendered["instruction"])
    if socket_result.startswith("delivered"):
        return "escalated:session"
    if not secret:
        _counter_release(root, "escalate-budget.json", "wakes", today)
        return "escalate_error:no_secret"
    url, body, headers = _escalate_request(rendered, secret, int(now()))
    req = urllib.request.Request(url, data=body, headers=headers, method="POST")
    detail = ""
    try:
        open_fn = opener or urllib.request.urlopen
        with open_fn(req, timeout=10) as resp:
            status = resp.status
        detail = "escalate_posted" if 200 <= status < 300 else f"escalate_error:http_{status}"
    except urllib.error.HTTPError as exc:
        detail = f"escalate_error:http_{exc.code}"
    except Exception as exc:
        detail = f"escalate_error:{type(exc).__name__}"
    if detail != "escalate_posted":
        _counter_release(root, "escalate-budget.json", "wakes", today)
    return detail


# ---------------------------------------------------------------- card
def sock_path() -> Path:
    override = os.environ.get("REALMHEART_COMPANION_SOCK")
    if override:
        return Path(override)
    runtime = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    return Path(runtime) / "realmheart-companion.sock"


def _card_budget_reserve(root: Path, now, max_cards: int) -> bool:
    """M-25: flocked reserve-before-deliver (local-day zone); rolled
    back on delivery failure so delivered-only counting still holds."""
    return _counter_charge(root, "card-budget.json", "cards",
                           _local_today(now), max_cards)


def _card_budget_release(root: Path, now) -> None:
    _counter_release(root, "card-budget.json", "cards", _local_today(now))


def _card_budget_used(root: Path, now) -> int:
    return _counter_read(root / "state" / "card-budget.json", "cards",
                         _local_today(now))


def _reminder_id_from_dedupe(dedupe_key: str) -> str:
    """Reminder ids ride occurrence dedupe keys (reminder:<rid>:<due>)."""
    parts = str(dedupe_key or "").split(":")
    if len(parts) >= 2 and parts[0] == "reminder" and parts[1]:
        return parts[1]
    return ""


def deliver_card(notice_id: str, summary: str, urgency: str, kind: str = "",
                 reminder_id: str = "") -> str:
    """Returns 'delivered' or 'unreachable:<entry>'. Never raises."""
    payload = {"tool": "inbox_card", "id": notice_id, "summary": summary, "urgency": urgency}
    if kind:
        payload["kind"] = kind
    if reminder_id:
        payload["reminder_id"] = reminder_id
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


def _deny_search(pattern: str, text: str) -> bool:
    """Denylist matching never fails open (round-37 MINOR):
    an invalid regex degrades to literal substring search."""
    try:
        return re.search(pattern, text, re.IGNORECASE) is not None
    except re.error:
        return pattern.lower() in text.lower()


def _safe_search(pattern: str, text: str) -> bool:
    try:
        return re.search(pattern, text, re.IGNORECASE) is not None
    except re.error:
        return False


# ---------------------------------------------------------------- core
def process(payload: dict, root: Path, simulate: bool = False, now=time.time,
            force_decide: bool = False, transport=None, sleep_fn=None, env_file=None,
            escalate_poster=None, audit_simulate: bool = True, models_fetcher=None) -> dict:
    """Compute verdict and (unless simulate) persist. Returns verdict dict."""
    route = str(payload.get("route") or "manual-test")
    title = str(payload.get("title") or "")
    body = str(payload.get("body") or "")
    urgency = payload.get("urgency") if payload.get("urgency") in ("low", "normal", "urgent") else "normal"
    ts = int(now())
    digest = content_hash(route, title, body)
    occurrence_digest = content_hash(
        route, title, body, str(payload.get("dedupe_key") or ""))
    rules = load_rules(root)
    result: dict = {"route": route, "hash": occurrence_digest[:12], "simulate": simulate}

    def _audit(entry: dict) -> None:
        # Replay callers pass audit_simulate=False so re-judging
        # history never pollutes the live audit log (round-53).
        if simulate and not audit_simulate:
            return
        _append_audit(root, entry)

    paused = (root / "pause").exists()
    # Reminders exempt (owner 2026-12-29): a user-created reminder is a
    # commitment the user asked for, not agent-initiated proactivity —
    # the sentinel pauses the latter, never the former. Quiet-context
    # holding below still applies to reminders.
    if paused and route != "reminder":
        # Audit only: a paused drop must not poison the dedupe ledger.
        result.update(verdict="SILENT", reason="paused")
        _audit({"ts": ts, **result})
        return result

    # Denylist (slice 5): payloads referencing denied paths drop
    # silently, audit-only (no ledger poison, like pause).
    deny_hits = [pat for pat in load_denylist_patterns(root)
                 if _deny_search(pat, f"{title} {body}")]
    if deny_hits:
        result.update(verdict="SILENT", reason="denylist")
        _audit({"ts": ts, **result})
        return result

    # Rejected-file check (slice 7): content the user has refused
    # before never surfaces again. Audit-only, no ledger poison.
    rejected = _read_json_array(root / "state" / "rejected.json")
    _rej_path = root / "state" / "rejected.json"
    if _rej_path.is_file() and not rejected:
        try:
            _raw_rej = json.loads(_rej_path.read_text(encoding="utf-8"))
            if not isinstance(_raw_rej, list):
                result["rejected_unreadable"] = True
        except (OSError, ValueError, UnicodeDecodeError):
            result["rejected_unreadable"] = True
    if result.get("rejected_unreadable"):
        # L-14: fail CLOSED, parity with agenda.py. A corrupt rejected
        # store must never silently re-surface refused ideas (the old
        # fail-open flag-only posture). Audit-only, no ledger poison —
        # same shape as a genuine rejected hit; fixing the file
        # (or deleting it) restores flow on the next event.
        result.update(verdict="SILENT", reason="rejected_unreadable")
        _audit({"ts": ts, **result})
        return result
    # Rejected compares the BASE digest: "never again" for this
    # text applies to every occurrence (slice 11).
    if any(isinstance(e, dict) and e.get("hash") == digest for e in rejected):
        result.update(verdict="SILENT", reason="rejected")
        _audit({"ts": ts, **result})
        return result

    ledger_path = root / "state" / "ledger.json"
    ledger = [e for e in _read_json_array(ledger_path)
              if isinstance(e, dict) and ts - _entry_ts(e) <= LEDGER_PRUNE_SECONDS]
    _corrupt_ledger = _corrupt_array_digest(ledger_path)
    if _corrupt_ledger:
        # L-14: corrupt ledger silently emptied dedupe (fail-open PASS
        # flood). Keep processing, but audit the reset once per
        # distinct corrupt content per root (marker file), and flag
        # the result so every verdict until the file heals is marked.
        result["ledger_corrupt"] = _corrupt_ledger
        if not simulate:
            _marker = root / "state" / "ledger-corrupt.json"
            _seen = None
            try:
                _seen = json.loads(_marker.read_text(encoding="utf-8")).get("sha")
            except (OSError, ValueError, AttributeError):
                pass
            if _seen != _corrupt_ledger:
                _audit({"ts": ts, "route": route,
                        "event": "ledger_corrupt_reset",
                        "ledger_sha": _corrupt_ledger})
                try:
                    _atomic_write_json(_marker, {"sha": _corrupt_ledger, "ts": ts})
                except OSError:
                    pass
    window = int(rules["dedupe_hours"]) * 3600
    for entry in ledger:
        if entry.get("hash") == occurrence_digest and ts - _entry_ts(entry) < window:
            result.update(verdict="SILENT", reason="duplicate")
            _audit({"ts": ts, **result})
            return result

    haystack = f"{title} {body}"
    never_drop = rules["never_drop_patterns"]
    _never_drop_invalid = False
    for _pat in never_drop:
        try:
            re.compile(_pat)
        except re.error:
            _never_drop_invalid = True
            break
    if _never_drop_invalid:
        # L-14: an invalid user never-drop regex must not silently
        # disable the failure-language guard (fail-open toward drops).
        # Fall back to the built-in defaults and flag it in the audit.
        result["never_drop_config_error"] = True
        never_drop = list(DEFAULT_NEVER_DROP)
    guarded = any(
        _safe_search(p, haystack) for p in never_drop
    )
    if route not in rules["pass_routes"] and not guarded:
        for i, pattern in enumerate(rules["drop_patterns"]):
            try:
                if re.search(pattern, haystack, re.IGNORECASE):
                    result.update(verdict="SILENT", reason=f"rule:{i}")
                    if not simulate:
                        try:
                            ledger.append({"hash": occurrence_digest, "ts": ts, "route": route, "verdict": "SILENT"})
                            _atomic_write_json(ledger_path, ledger)
                        except OSError:
                            pass
                    _audit({"ts": ts, **result})
                    return result
            except re.error:
                continue  # broken pattern never drops: fail-open to PASS

    result.update(verdict="PASS", reason="rules-pass")
    if simulate:
        # Simulation never consults the model tier (purity).
        _audit({"ts": ts, **result})
        return result

    # Tier-2 decider (only on rules-PASS). Any tier failure falls
    # back to the rules verdict — never lose an alert to the tier.
    pending_verdict = "PASS"
    pending_reason = "rules-pass"
    tier = rules.get("decision_tier", dict(DECIDE_DEFAULTS))
    if force_decide or tier.get("enabled"):
        dec = consult_decider(
            payload, root, tier, now,
            transport=transport or gemini_transport,
            sleep=sleep_fn or time.sleep,
            env_file=env_file,
            models_fetcher=models_fetcher,
        )
        result["decider_attempts"] = dec["attempts"]
        if dec["outcome"] == "SILENT":
            result.update(verdict="SILENT", reason=f"model-silent:{dec['detail']}")
            try:
                ledger.append({"hash": occurrence_digest, "ts": ts, "route": route, "verdict": "SILENT"})
                _atomic_write_json(ledger_path, ledger)
            except OSError:
                pass
            _audit({"ts": ts, **result})
            return result
        if dec["outcome"] in ("INBOX", "APPROVAL", "ESCALATE"):
            pending_verdict = dec["outcome"]
            pending_reason = f"model:{dec['detail']}"
            result["model_verdict"] = dec["outcome"]
            if dec["outcome"] in ("APPROVAL", "ESCALATE"):
                urgency = "urgent"
        else:
            result["decider_error"] = dec["detail"]

    # Friction decay (slice 14): repeatedly-dismissed routes sink
    # to the reports feed instead of interrupting. Computed from
    # prior ledger entries (current event not yet appended).
    friction_decayed = False
    friction_stats = {}
    if _friction_mod is not None:
        try:
            _ratio, _min_shown = _friction_mod.friction_params(rules)
            friction_stats = _friction_mod.route_stats(
                ledger, rejected, _ratio, _min_shown).get(route, {})
            friction_decayed = bool(friction_stats.get("decayed")) \
                and route not in _friction_mod.EXEMPT_ROUTES
        except Exception:
            friction_decayed = False

    # PASS side-effect order (round-33): pending FIRST, ledger only
    # after pending succeeds. A failed pending write must NOT poison
    # dedupe (retry stays possible) and must never crash the verdict.
    pending_path = root / "state" / "pending-approvals.json"
    try:
        # M-30: flocked append shared with the circuit-trip notice.
        _pending_append(root, {
            "id": occurrence_digest[:12], "ts": ts, "route": route, "title": title,
            "body": body[:2000], "urgency": urgency,
            "verdict": pending_verdict, "reason": pending_reason,
        })
    except OSError as exc:
        result["state_error"] = f"pending:{type(exc).__name__}"
        _audit({"ts": ts, **result})
        return result

    try:
        ledger.append({"hash": occurrence_digest, "ts": ts, "route": route, "verdict": "PASS"})
        _atomic_write_json(ledger_path, ledger)
    except OSError as exc:
        result["state_error"] = f"ledger:{type(exc).__name__}"

    summary = title or "(no title)"
    if body:
        summary = f"{summary}: {' '.join(body.split())[:160]}"
    # Provenance footer (slice 8): where it came from, why shown.
    footer = f"via {route} · {pending_verdict}"
    if pending_verdict != "PASS":
        footer += f" · {pending_reason}"
    summary = f"{summary} — {footer}"
    max_cards = int(rules.get("interrupt_budget", {}).get("max_cards_per_day", 10))
    quiet_now = _quiet_active(root, now)  # H-01: never surface into quiet
    if quiet_now:
        # Recorded in pending/ledger above; surfacing deferred until
        # the quiet context clears (widget holds queued cards likewise).
        result["card"] = "skipped:quiet"
    elif friction_decayed:
        result["card"] = "skipped:friction-decay"
        if _reports_mod is not None:
            try:
                _reports_mod.append_report(
                    root, "friction",
                    f"Decayed to reports: {route}",
                    f"shown={friction_stats.get('shown')} "
                    f"dismissed={friction_stats.get('dismissed')} "
                    f"ratio={friction_stats.get('ratio')}",
                    ref={"route": route, "pending_id": occurrence_digest[:12]},
                    now=now)
            except Exception:
                pass
    elif route != "reminder" and not _card_budget_reserve(root, now, max_cards):
        # M-25: flocked reserve is the authoritative budget gate.
        # Reminders exempt (owner 2026-12-29): user-created commitments
        # always show (RD4) — budget exhaustion must never eat one.
        result["card"] = "skipped:budget"
    else:
        result["card"] = deliver_card(
            f"gate-{occurrence_digest[:12]}", summary[:300], urgency, kind=route,
            reminder_id=_reminder_id_from_dedupe(str(payload.get("dedupe_key") or "")))
        if result["card"] != "delivered":
            _card_budget_release(root, now)  # rollback: delivered-only counting
    if pending_verdict == "ESCALATE" and quiet_now:
        # H-01: no autonomous wake into a quiet context either.
        result["escalate"] = "skipped:quiet"
    elif pending_verdict == "ESCALATE" and friction_decayed:
        # M-24: a route the user keeps dismissing must not keep waking
        # the main agent after its cards sink to reports — the wake is
        # the most invasive surface, so decay restrains it too.
        result["escalate"] = "skipped:friction-decay"
    elif pending_verdict == "ESCALATE" and _card_budget_used(root, now) >= max_cards:
        # M-24: interrupt budget exhausted — defer the wake like cards.
        result["escalate"] = "skipped:budget"
    elif pending_verdict == "ESCALATE":
        # Autonomous wake (Option A): main-agent webhook route.
        # Failure here never un-passes the alert (card already sent).
        poster = escalate_poster or post_escalate
        try:
            result["escalate"] = poster(
                {"route": route, "title": title, "body": body[:2000],
                 "context": context_snapshot_text(root), "pending_id": occurrence_digest[:12]},
                root, tier, now, env_file=env_file,
            )
        except Exception as exc:
            result["escalate"] = f"escalate_error:{type(exc).__name__}"
    _audit({"ts": ts, **result})
    return result


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--payload-file", type=Path)
    ap.add_argument("--simulate", action="store_true")
    ap.add_argument("--decide", action="store_true",
                    help="consult the model tier once (budget-counted)")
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
        # L-14: malformed ingress leaves an audit line (bounded,
        # secret-free: exception type + truncated message only —
        # payload bytes themselves are never logged).
        _append_audit(args.root, {
            "ts": int(time.time()), "verdict": "MALFORMED",
            "error": type(exc).__name__,
            "detail": str(exc)[:200],
            "simulate": args.simulate,
        })
        print(f"error: malformed payload: {exc}", file=sys.stderr)
        return 2

    try:
        result = process(payload, args.root, simulate=args.simulate,
                         force_decide=args.decide)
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
