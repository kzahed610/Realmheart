"""Realmheart companion plugin: tools that present content on the local
Realmheart companion surface (detached panel + inbox cards).

Transport: newline-delimited JSON over a Unix domain socket at
$XDG_RUNTIME_DIR/realmheart-companion.sock (per-user runtime dir, so the
socket is reachable only by the same user). The widget process owns the
listening end; this plugin is a thin, forgiving client: any failure is
reported to the model as an "Error: ..." string, never an exception.

Panel content model (the widget's predefined UI renders it):
  document: {"title": str, "blocks": [block, ...]}
  block kinds:
    {"kind":"heading","level":1-6,"text":str}
    {"kind":"paragraph","text":str}          (inline **bold** *italic* `code` in markdown text blocks)
    {"kind":"list","ordered":bool,"items":[str, ...]}
    {"kind":"code","text":str}
    {"kind":"table","rows":[[cell, ...], ...]}
    {"kind":"image","src":str,"alt":str}     (local path under $HOME or data-URI; remote URLs degrade to alt)
    {"kind":"chart","chart_type":"bar|line|pie","title":str,
     "categories":[str, ...],"series":[{"label":str,"values":[number, ...]}, ...]}
    {"kind":"diagram","title":str,
     "nodes":[{"id":str,"label":str}, ...],
     "edges":[{"from":str,"to":str,"label":str?}, ...]}
    {"kind":"mermaid","source":str}          (subset: graph TD/LR, A-->B, A-- text -->B, A["label"], A(label))
    {"kind":"hr"}
Shortcuts: pass "markdown" or "html" instead of "document"; the widget
parses them with the same sanitised-subset rules as panel payloads.
"""

import base64
import json
import math
import os
import secrets
import socket
import time
from pathlib import Path

_SOCK_ENV = "REALMHEART_COMPANION_SOCK"
_TIMEOUT = 5.0
_MAX_REPLY = 65536


def _err(exc: BaseException) -> str:
    """L-13: bounded single-line error text for handler replies
    (~200 chars, matching the HTTP client's own cap style) so a
    hostile/huge exception message cannot flood the model context."""
    return " ".join(str(exc).split())[:200]


def _is_finite_number(value) -> bool:
    """L-13: bool is an int subclass — reject it explicitly, along
    with inf/nan. Used for model-supplied numeric arguments.
    N-06: float(huge_int) raises OverflowError — never raise."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    try:
        return math.isfinite(float(value))
    except OverflowError:
        return False


def _sock_path() -> str:
    env = os.environ.get(_SOCK_ENV, "")
    if env:
        return env
    runtime = os.environ.get("XDG_RUNTIME_DIR", "")
    base = Path(runtime) if runtime else Path.home() / ".local" / "state" / "realmheart"
    return str(base / "realmheart-companion.sock")


def _send(payload: dict) -> dict:
    """Send one JSON line; return the reply object. Raises OSError/ValueError/TypeError.

    L-13: _TIMEOUT is an OVERALL deadline (monotonic clock): connect,
    send and the recv loop all draw from the same 5 s budget, so a
    slow-drip reply cannot stretch the operation past it the way a
    per-operation socket timeout allowed."""
    text = json.dumps(payload)  # TypeError on non-serializable values: callers handle
    encoded = (text + "\n").encode()
    if len(encoded) > 1024 * 1024 - 4096:
        raise ValueError("payload too large for the companion surface")
    deadline = time.monotonic() + _TIMEOUT

    def _remaining() -> float:
        left = deadline - time.monotonic()
        if left <= 0:
            raise TimeoutError("companion reply deadline exceeded")
        return left

    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(_remaining())
        try:
            sock.connect(_sock_path())
        except TimeoutError:
            raise TimeoutError("companion reply deadline exceeded") from None
        sock.settimeout(_remaining())
        sock.sendall(encoded)
        buf = b""
        while not buf.endswith(b"\n"):
            sock.settimeout(_remaining())
            try:
                chunk = sock.recv(65536)
            except TimeoutError:
                raise TimeoutError("companion reply deadline exceeded") from None
            if not chunk:
                break
            buf += chunk
            if len(buf) > _MAX_REPLY:
                raise ValueError("companion reply too large")
    reply = json.loads(buf.decode())
    if not isinstance(reply, dict):
        raise ValueError("companion reply is not an object")
    return reply


def _elements_to_blocks(elements) -> list:
    """Translate data-only panel elements to PanelDocument blocks.

    Pre-baked element types (owner direction 12-13w): the agent
    supplies data only; heading/card/kv styling is owned by the
    panel renderer. Unknown/malformed elements are skipped.
    """
    blocks: list = []
    if not isinstance(elements, list):
        return blocks
    for element in elements[:512]:
        if not isinstance(element, dict):
            continue
        kind = str(element.get("type") or element.get("kind") or "").lower()
        if kind == "heading":
            text = str(element.get("text", ""))
            if text:
                level = element.get("level", 2)
                level = level if isinstance(level, int) and 1 <= level <= 6 else 2
                blocks.append({"kind": "heading", "level": level, "text": text})
        elif kind in ("text", "paragraph"):
            text = str(element.get("text", ""))
            if text:
                blocks.append({"kind": "paragraph", "text": text})
        elif kind == "card":
            title = str(element.get("title", ""))
            text = str(element.get("text", ""))
            if title or text:
                blocks.append({"kind": "card", "title": title, "text": text})
        elif kind == "kv":
            rows = []
            items = element.get("items")
            if isinstance(items, list):
                for item in items:
                    if isinstance(item, dict):
                        rows.append([str(item.get("k", "")), str(item.get("v", ""))])
                    elif isinstance(item, (list, tuple)) and len(item) == 2:
                        rows.append([str(item[0]), str(item[1])])
            if rows:
                blocks.append({"kind": "table", "rows": rows, "has_header": False})
        elif kind == "list":
            items = element.get("items")
            texts = [str(i) for i in items if isinstance(i, str)][:256] if isinstance(items, list) else []
            if texts:
                blocks.append({"kind": "list", "ordered": bool(element.get("ordered")), "items": texts})
        elif kind == "code":
            text = str(element.get("text", ""))
            if text:
                blocks.append({"kind": "code", "text": text})
        elif kind == "divider":
            blocks.append({"kind": "hr"})
        elif kind == "image":
            src = str(element.get("path") or element.get("url") or element.get("src") or "")
            if src:
                blocks.append({"kind": "image", "src": src, "alt": str(element.get("alt", ""))})
        elif kind == "chart":
            chart = {
                "kind": "chart",
                "chart_type": str(element.get("chart_type") or element.get("chart_kind") or "bar"),
                "title": str(element.get("title", "")),
                "categories": element.get("categories") if isinstance(element.get("categories"), list) else [],
                "series": element.get("series") if isinstance(element.get("series"), list) else [],
            }
            blocks.append(chart)
        elif kind == "table":
            rows = []
            headers = element.get("headers")
            if isinstance(headers, list) and headers:
                rows.append([str(h) for h in headers])
            raw_rows = element.get("rows")
            if isinstance(raw_rows, list):
                for row in raw_rows:
                    if isinstance(row, list):
                        rows.append([str(c) if not isinstance(c, (int, float)) else c for c in row])
            if rows:
                blocks.append({
                    "kind": "table",
                    "rows": rows,
                    "has_header": bool(headers),
                })
        elif kind == "diagram":
            nodes = element.get("nodes")
            edges = element.get("edges")
            node_list = []
            if isinstance(nodes, list):
                for node in nodes:
                    if isinstance(node, dict) and node.get("id"):
                        node_list.append({
                            "id": str(node["id"]),
                            "label": str(node.get("label", node["id"])),
                        })
            edge_list = []
            if isinstance(edges, list):
                for edge in edges:
                    if isinstance(edge, dict) and edge.get("from") and edge.get("to"):
                        edge_list.append({
                            "from": str(edge["from"]),
                            "to": str(edge["to"]),
                            "label": str(edge.get("label", "")),
                        })
            if node_list:
                blocks.append({
                    "kind": "diagram",
                    "title": str(element.get("title", "")),
                    "direction": str(element.get("direction", "TD")),
                    "nodes": node_list,
                    "edges": edge_list,
                })
        elif kind == "mermaid":
            source = str(element.get("source", ""))
            if source:
                blocks.append({"kind": "mermaid", "source": source})
        elif kind == "markdown":
            text = str(element.get("text", ""))
            if text:
                blocks.append({"kind": "markdown", "text": text})
    return blocks


def _companion_show_panel(args: dict, **_) -> str:
    if not isinstance(args, dict):
        args = {}
    payload = {"tool": "show_panel"}
    if args.get("title"):
        payload["title"] = str(args["title"])
    if isinstance(args.get("document"), dict):
        payload["document"] = args["document"]
    elif isinstance(args.get("elements"), list) and args["elements"]:
        blocks = _elements_to_blocks(args["elements"])
        if not blocks:
            return "Error: companion_show_panel elements produced no renderable blocks"
        payload["document"] = {"title": str(args.get("title", "")), "blocks": blocks}
    elif isinstance(args.get("markdown"), str) and args["markdown"]:
        payload["markdown"] = args["markdown"]
    elif isinstance(args.get("html"), str) and args["html"]:
        payload["html"] = args["html"]
    else:
        return "Error: companion_show_panel needs elements, document, markdown, or html"
    try:
        reply = _send(payload)
    except UnicodeDecodeError as exc:
        return f"Error: companion surface reply unparseable: {_err(exc)}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {_err(exc)}"
    return str(reply.get("result", "panel shown"))


def _companion_point_at(args: dict, **_):
    if not isinstance(args, dict):
        args = {}
    x = args.get("x")
    y = args.get("y")
    if not _is_finite_number(x) or not _is_finite_number(y):
        return "Error: companion_point_at needs numeric x and y"
    shape = args.get("shape") if args.get("shape") in ("circle", "rect", "arrow") else "circle"
    payload = {"tool": "point_at", "x": x, "y": y, "shape": shape}
    if isinstance(args.get("label"), str) and args["label"]:
        payload["label"] = args["label"]
    if args.get("see_screen") is True:
        payload["see_screen"] = True
    if _is_finite_number(args.get("duration_ms")):
        payload["duration_ms"] = int(args["duration_ms"])
    try:
        reply = _send(payload)
    except UnicodeDecodeError as exc:
        return f"Error: companion surface reply unparseable: {_err(exc)}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {_err(exc)}"
    result = str(reply.get("result", "point shown"))
    # see_screen: the widget staged the PNG in the Hermes image cache
    # and reports its path (the 64KB UDS reply cap can't carry pixels).
    # Read it here and return the multimodal envelope so the model
    # sees the screenshot in THIS tool result — no follow-up turn, no
    # path juggling. Any failure degrades to the plain-text result
    # (which still carries the recognized-windows list); string-only
    # providers fall back to text_summary.
    shot = reply.get("screenshot_path")
    if isinstance(shot, str) and shot:
        try:
            data = Path(shot).read_bytes()
            if len(data) <= 8 * 1024 * 1024:
                Path(shot).unlink(missing_ok=True)
                return {
                    "_multimodal": True,
                    "content": [
                        {"type": "text", "text": result},
                        {"type": "image_url",
                         "image_url": {"url": "data:image/png;base64," +
                                                  base64.b64encode(data).decode("ascii")}},
                    ],
                    "text_summary": result,
                    "meta": {"screenshot_path": shot, "native_vision": True},
                }
        except (OSError, ValueError):
            pass
    return result


def _companion_send_hidden(args: dict, **_) -> str:
    if not isinstance(args, dict):
        args = {}
    text = args.get("text")
    if not isinstance(text, str) or not text.strip():
        return "Error: companion_send_hidden needs non-empty text"
    try:
        reply = _send({"tool": "send_hidden", "text": text})
    except UnicodeDecodeError as exc:
        return f"Error: companion surface reply unparseable: {_err(exc)}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {_err(exc)}"
    return str(reply.get("result", "hidden message sent"))


def _companion_alert(args: dict, **_) -> str:
    if not isinstance(args, dict):
        args = {}
    summary = args.get("summary")
    if not isinstance(summary, str) or not summary.strip():
        return "Error: companion_alert needs a non-empty summary"
    notice_id = args.get("id") or ("alert-" + secrets.token_hex(6))
    try:
        reply = _send({"tool": "alert", "id": str(notice_id), "summary": summary})
    except UnicodeDecodeError as exc:
        return f"Error: companion surface reply unparseable: {_err(exc)}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {_err(exc)}"
    return str(reply.get("result", "alert shown"))


def _companion_inbox_card(args: dict, **_) -> str:
    if not isinstance(args, dict):
        args = {}
    summary = args.get("summary")
    if not isinstance(summary, str) or not summary.strip():
        return "Error: companion_inbox_card needs a non-empty summary"
    notice_id = args.get("id") or ("notice-" + secrets.token_hex(6))
    urgency = args.get("urgency") if args.get("urgency") in ("low", "normal", "urgent") else "normal"
    payload = {
        "tool": "inbox_card",
        "id": str(notice_id),
        "summary": summary,
        "urgency": urgency,
    }
    try:
        reply = _send(payload)
    except UnicodeDecodeError as exc:
        return f"Error: companion surface reply unparseable: {_err(exc)}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {_err(exc)}"
    return str(reply.get("result", "card presented"))


_DOCUMENT_SCHEMA = {
    "type": "object",
    "description": (
        "Structured panel document: {title?: string, blocks: [...]}. Block kinds: heading "
        "{level, text}, paragraph {text}, list {ordered, items[]}, code {text}, table {rows[][]}, "
        "image {src, alt}, chart {chart_type: bar|line|pie, title, categories[], "
        "series[{label, values[]}]}, diagram {title, nodes[{id,label}], edges[{from,to,label?}]}, "
        "mermaid {source}, hr {}. Equivalent shortcuts: markdown or html strings."
    ),
}


def _companion_voice_status(args: dict, **_) -> str:
    try:
        reply = _send({"tool": "voice_status"})
    except UnicodeDecodeError as exc:
        return f"Error: companion surface reply unparseable: {_err(exc)}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {_err(exc)}"
    if not isinstance(reply, dict) or "result" not in reply:
        return "Error: companion surface reply missing result"
    return json.dumps(reply["result"])


def _companion_voice_configure(args: dict, **_) -> str:
    if not isinstance(args, dict):
        return "Error: companion_voice_configure needs an object"
    engine = args.get("engine")
    if engine not in ("wake", "stt", "tts"):
        return "Error: companion_voice_configure needs engine (wake|stt|tts)"
    payload = {"tool": "voice_configure", "engine": engine}
    if "enabled" in args:
        # H-03 consent gate: must be a real bool, not a truthy string.
        if not isinstance(args["enabled"], bool):
            return "Error: companion_voice_configure field enabled must be a boolean"
        payload["enabled"] = args["enabled"]
    # M-21: a command-template change executes on the next voice job.
    # Require the model's explicit confirmation flag, which it may set
    # ONLY after the user confirmed the exact command in conversation.
    # The widget re-validates (defense in depth) and refuses unconfirmed
    # changes before saving anything.
    if "confirm_command_change" in args:
        if not isinstance(args["confirm_command_change"], bool):
            return "Error: companion_voice_configure field confirm_command_change must be a boolean"
        payload["confirm_command_change"] = args["confirm_command_change"]
    if "command" in args and args.get("confirm_command_change") is not True:
        return ("Error: companion_voice_configure command changes need "
                "confirm_command_change=true — set it only after the user "
                "explicitly confirmed this exact command in this conversation")
    for key in ("backend", "command", "model", "voice", "phrase", "endpoint",
                "cloud_model", "api_key_env"):
        if key in args:
            if not isinstance(args[key], str):
                return f"Error: companion_voice_configure field {key} must be a string"
            payload[key] = args[key]
    try:
        reply = _send(payload)
    except UnicodeDecodeError as exc:
        return f"Error: companion surface reply unparseable: {_err(exc)}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {_err(exc)}"
    return str(reply.get("result", "voice configured"))


def _companion_voice_setup(args: dict, **_) -> str:
    if not isinstance(args, dict):
        return "Error: companion_voice_setup needs an object"
    engine = args.get("engine")
    if engine not in ("wake", "stt", "tts"):
        return "Error: companion_voice_setup needs engine (wake|stt|tts)"
    try:
        reply = _send({"tool": "voice_setup", "engine": engine})
    except UnicodeDecodeError as exc:
        return f"Error: companion surface reply unparseable: {_err(exc)}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {_err(exc)}"
    return str(reply.get("result", "voice setup started"))


def _stamp_activity(**_kwargs) -> None:
    """Heartbeat activity stamp (Phase 8 slice 9): write
    last-agent-activity time atomically. Best-effort, fail-silent —
    a stamp failure must never disturb the turn."""
    try:
        import time as _time

        cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
        state_dir = Path(cfg) / "realmheart" / "proactivity" / "state"
        state_dir.mkdir(parents=True, exist_ok=True)
        target = state_dir / "activity-stamp.json"
        tmp = state_dir / "activity-stamp.json.tmp"
        tmp.write_text(json.dumps({"ts": int(_time.time())}) + "\n", encoding="utf-8")
        tmp.replace(target)
    except Exception:
        pass


# -- Reminders (Phase 8 slice 11): tiny surface by design.
# add + delete only; change = delete + re-add (no modify tool).
def _reminders_store_path() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity" / "state" / "reminders.json"


def _reminder_load() -> list:
    try:
        data = json.loads(_reminders_store_path().read_text(encoding="utf-8"))
        return data if isinstance(data, list) else []
    except (OSError, ValueError):
        return []


def _reminder_update(mutator) -> object:
    """Load-modify-save under the store flock (shared with the
    checker script) so concurrent writers cannot lose updates."""
    import fcntl as _fcntl

    path = _reminders_store_path()
    path.parent.mkdir(parents=True, exist_ok=True)
    lock_path = path.with_suffix(".json.lock")
    with open(lock_path, "a+", encoding="utf-8") as fh:
        _fcntl.flock(fh.fileno(), _fcntl.LOCK_EX)
        store = _reminder_load()
        result = mutator(store)
        if result is not None:
            tmp = path.with_suffix(".json.tmp")
            tmp.write_text(json.dumps(store, ensure_ascii=False) + "\n", encoding="utf-8")
            tmp.replace(path)
        return result


def _parse_due_ts(args: dict) -> int | None:
    # M-22: never raise. bool is an int subclass (reject explicitly);
    # inf/nan and out-of-range timestamps raise OverflowError/OSError
    # from int()/timestamp() — all turn into a clean None ("needs due").
    raw = args.get("due_ts")
    ts: int | None = None
    if isinstance(raw, bool):
        return None
    if isinstance(raw, (int, float)):
        try:
            if isinstance(raw, float) and not math.isfinite(raw):
                return None
            ts = int(raw)
        except (OverflowError, ValueError, OSError):
            return None
    else:
        iso = args.get("due")
        if isinstance(iso, str) and iso.strip():
            try:
                from datetime import datetime as _dt

                ts = int(_dt.fromisoformat(iso.strip()).timestamp())
            except (ValueError, OverflowError, OSError):
                return None
    # N-06: bound to a sane epoch range (2000..2100) — absurd epochs
    # (10**400) must never persist into the store.
    if ts is None or not (946684800 <= ts <= 4102444800):
        return None
    return ts


def _reminder_add(args: dict, **_) -> str:
    if not isinstance(args, dict):
        args = {}
    title = args.get("title")
    if not isinstance(title, str) or not title.strip():
        return "Error: reminder_add needs a non-empty title"
    due_ts = _parse_due_ts(args)
    if due_ts is None:
        return "Error: reminder_add needs due_ts (epoch) or due (ISO local time)"
    comp_type = args.get("completion_type")
    completion = None
    if comp_type in ("app_focused", "file_mtime", "process"):
        completion = {"type": comp_type,
                      "value": str(args.get("completion_value", ""))[:200]}
    # N-06: int(inf)/int(huge) raise OverflowError (not caught by the
    # old TypeError/ValueError guards) — validate finite + clamp.
    def _minutes_arg(name: str, default: int, lo: int, hi: int) -> int:
        raw = args.get(name, default)
        if not _is_finite_number(raw):
            return default
        try:
            return max(lo, min(hi, int(raw)))
        except (TypeError, ValueError, OverflowError):
            return default

    pre_minutes = _minutes_arg("pre_minutes", 0, 0, 10080)
    check_after = _minutes_arg("check_after_minutes", 15, 1, 10080)
    import time as _time

    rid = "rem-" + secrets.token_hex(4)
    entry = {
        "id": rid,
        "title": title.strip()[:200],
        "body": str(args.get("body", ""))[:2000],
        "due_ts": due_ts,
        "pre_minutes": pre_minutes,
        "check_after_minutes": check_after,
        "completion": completion,
        "source": "manual",
        "created_ts": int(_time.time()),
    }
    # M-22: never-raise parity with the UDS handlers — store failures
    # (unwritable dir, flock errors) become bounded Error: strings.
    try:
        _reminder_update(lambda store: store.append(entry) or True)
    except (OSError, ValueError, TypeError, OverflowError, RecursionError,
            RuntimeError) as exc:
        return f"Error: reminder store unavailable: {_err(exc)}"
    return f"reminder added: {rid} due {due_ts} ({title.strip()[:80]})"


def _reminder_delete(args: dict, **_) -> str:
    if not isinstance(args, dict):
        args = {}
    rid = args.get("id")
    if not isinstance(rid, str) or not rid.strip():
        return "Error: reminder_delete needs an id"
    def _drop(store: list):
        kept = [r for r in store if not (isinstance(r, dict) and r.get("id") == rid)]
        if len(kept) == len(store):
            return None
        store[:] = kept
        return True

    try:
        removed = _reminder_update(_drop)
    except (OSError, ValueError, TypeError, OverflowError, RecursionError,
            RuntimeError) as exc:
        return f"Error: reminder store unavailable: {_err(exc)}"
    if not removed:
        return f"Error: no such reminder: {rid}"
    return f"reminder deleted: {rid}"


def register(ctx) -> None:
    try:
        ctx.register_hook("post_llm_call", _stamp_activity)
    except Exception:
        pass
    ctx.register_tool(
        name="reminder_add",
        toolset="realmheart_companion",
        handler=_reminder_add,
        description=(
            "Schedule a user-facing reminder (Realmheart widget card at due time). "
            "No modify: to change a reminder, delete it and re-add. Args: title (required), "
            "due_ts (epoch seconds) OR due (ISO local time like 2026-12-11T08:00:00), "
            "body (optional), pre_minutes (optional early heads-up, default 0), "
            "check_after_minutes (optional post-check delay, default 15), "
            "completion_type/completion_value (optional done-signal: app_focused:<class>, "
            "file_mtime:<path>, process:<name>). Returns the reminder id."
        ),
        schema={
            "name": "reminder_add",
            "description": "Add a reminder that shows a widget card at the due time.",
            "parameters": {
                "type": "object",
                "properties": {
                    "title": {"type": "string", "description": "What to remind about."},
                    "due_ts": {"type": "integer", "description": "Epoch seconds when due."},
                    "due": {"type": "string", "description": "ISO local datetime, e.g. 2026-12-11T08:00:00 (alternative to due_ts)."},
                    "body": {"type": "string", "description": "Optional longer text shown on the card."},
                    "pre_minutes": {"type": "integer", "description": "Optional heads-up minutes before due (default 0)."},
                    "check_after_minutes": {"type": "integer", "description": "Post-check delay in minutes (default 15)."},
                    "completion_type": {"type": "string", "enum": ["app_focused", "file_mtime", "process"], "description": "Optional done-signal type."},
                    "completion_value": {"type": "string", "description": "Signal value: app class, file path, or process name."},
                },
                "required": ["title"],
            },
        },
    )
    ctx.register_tool(
        name="reminder_delete",
        toolset="realmheart_companion",
        handler=_reminder_delete,
        description="Delete a pending reminder by id (from reminder_add's return value).",
        schema={
            "name": "reminder_delete",
            "description": "Delete a reminder by id.",
            "parameters": {
                "type": "object",
                "properties": {
                    "id": {"type": "string", "description": "Reminder id to delete."},
                },
                "required": ["id"],
            },
        },
    )
    ctx.register_tool(
        name="companion_show_panel",
        toolset="realmheart_companion",
        handler=_companion_show_panel,
        description=(
            "Show a rich panel on the user's Realmheart companion surface. PREFERRED: pass "
            "`elements` — pre-styled building blocks (heading, text, card, kv, list, code, divider, "
            "image, chart, table) where you supply DATA ONLY and the panel owns the aesthetics. "
            "Structured `document`, markdown, and sanitised HTML shortcuts also work. Use for "
            "thorough visual explanations outside the chat transcript. Never modifies the user's "
            "current app or document."
        ),
        schema={
            "name": "companion_show_panel",
            "description": "Present a panel on the companion surface.",
            "parameters": {
                "type": "object",
                "properties": {
                    "title": {"type": "string", "description": "Optional panel title."},
                    "elements": {
                        "type": "array",
                        "description": (
                            "Pre-styled elements (PREFERRED): data only, aesthetics are baked in. "
                            "Types: heading {text, level 1-3}, text {text} (markdown-lite inline ok), "
                            "card {title, text}, kv {items: [{k, v}]}, list {items: [strings], ordered?}, "
                            "code {text}, divider {}, image {path (disk) or url (http/s, fetched bounded), alt?}, "
                            "diagram {title?, direction?, nodes: [{id, label}], edges: [{from, to, label?}]}, "
                            "mermaid {source}, "
                            "chart {chart_type: bar|line|pie, title?, categories[], series: [{label, values[]}]}, "
                            "table {headers?, rows[][]}, markdown {text}. "
                            "Inline **bold**, *italic*, `code` emphasis works in every text field, titles included."
                        ),
                        "items": {"type": "object"},
                    },
                    "document": _DOCUMENT_SCHEMA,
                    "markdown": {"type": "string", "description": "Markdown content (shortcut)."},
                    "html": {"type": "string", "description": "Sanitised-subset HTML (shortcut)."},
                },
            },
        },
    )
    ctx.register_tool(
        name="companion_point_at",
        toolset="realmheart_companion",
        handler=_companion_point_at,
        description=(
            "Draw a temporary marker (circle, rectangle, or arrow) at screen coordinates "
            "on the user's display to direct their attention. The marker is click-through, "
            "fades after duration_ms, and never modifies apps or documents. Coordinates are "
            "logical output pixels (origin top-left of the output). With see_screen=true, "
            "also capture a full screenshot of the output (the widget hides or moves aside "
            "for the shot), return it inline in this tool result, and "
            "return the recognized on-screen windows with their rectangles so you can point "
            "precisely without guessing pixels. Pass x=0, y=0 with see_screen=true to "
            "screenshot without drawing a marker."
        ),
        schema={
            "name": "companion_point_at",
            "description": (
                "Show a temporary pointing marker at screen coordinates. With "
                "see_screen=true it also captures the screen and returns the "
                "screenshot INLINE in this tool result (plus recognized windows "
                "with rectangles); x=0,y=0 = screenshot only."
            ),
            "parameters": {
                "type": "object",
                "properties": {
                    "x": {"type": "number", "description": "Horizontal coordinate (logical px)."},
                    "y": {"type": "number", "description": "Vertical coordinate (logical px)."},
                    "shape": {
                        "type": "string",
                        "enum": ["circle", "rect", "arrow"],
                        "description": "Marker shape (default circle).",
                    },
                    "label": {"type": "string", "description": "Optional text label by the marker."},
                    "duration_ms": {"type": "integer", "description": "How long to show (default 4000)."},
                    "see_screen": {
                        "type": "boolean",
                        "description": (
                            "Also capture a full screenshot of the output and return it "
                            "inline in this tool result (plus recognized windows with "
                            "rectangles). x=0,y=0 = screenshot only."
                        ),
                    },
                },
                "required": ["x", "y"],
            },
        },
    )
    ctx.register_tool(
        name="companion_send_hidden",
        toolset="realmheart_companion",
        handler=_companion_send_hidden,
        description=(
            "Inject a hidden (system-side) message into the companion session: the model "
            "sees it as context, the user does not. Queued widget-side until the bridge is "
            "idle (result: 'hidden message queued'); delivery is best-effort. Use for event "
            "context (build finished, timer fired, screen state changed). Replies to hidden "
            "turns are not surfaced as chat; surface anything user-visible via "
            "companion_inbox_card/companion_alert."
        ),
        schema={
            "name": "companion_send_hidden",
            "description": "Send a hidden system-side message to the companion session.",
            "parameters": {
                "type": "object",
                "properties": {
                    "text": {"type": "string", "description": "Hidden message text."},
                },
                "required": ["text"],
            },
        },
    )
    ctx.register_tool(
        name="companion_alert",
        toolset="realmheart_companion",
        handler=_companion_alert,
        description=(
            "Raise an urgent alert card and open the companion widget. Use sparingly for "
            "things that genuinely need the user's attention now."
        ),
        schema={
            "name": "companion_alert",
            "description": "Show an urgent alert card and open the companion widget.",
            "parameters": {
                "type": "object",
                "properties": {
                    "id": {"type": "string", "description": "Optional stable alert id."},
                    "summary": {"type": "string", "description": "One-line alert summary."},
                },
                "required": ["summary"],
            },
        },
    )
    ctx.register_tool(
        name="companion_inbox_card",
        toolset="realmheart_companion",
        handler=_companion_inbox_card,
        description=(
            "Present a proactive notice card on the companion surface (what was noticed, "
            "what is processing). The user dismisses it with the card's close button."
        ),
        schema={
            "name": "companion_inbox_card",
            "description": "Present a proactive inbox card on the companion surface.",
            "parameters": {
                "type": "object",
                "properties": {
                    "id": {"type": "string", "description": "Optional stable notice id for dedupe/updates."},
                    "summary": {"type": "string", "description": "One-line summary of what was noticed."},
                    "urgency": {
                        "type": "string",
                        "enum": ["low", "normal", "urgent"],
                        "description": "Surfacing urgency (default normal).",
                    },
                },
                "required": ["summary"],
            },
        },
    )
    ctx.register_tool(
        name="companion_voice_status",
        toolset="realmheart_companion",
        handler=_companion_voice_status,
        description=(
            "Report the companion widget's voice engine configuration and readiness: per-engine "
            "backend (local/cloud), endpoint/model or command/model, readiness probes (wake "
            "spotter stack: STT model + parakeet-server, STT binary, Pocket TTS install), and the "
            "last setup outcome. Local engines are "
            "suggested defaults; cloud is used only when configured."
        ),
        schema={
            "name": "companion_voice_status",
            "description": "Get voice engine status from the companion widget.",
            "parameters": {"type": "object", "properties": {}},
        },
    )
    ctx.register_tool(
        name="companion_voice_configure",
        toolset="realmheart_companion",
        handler=_companion_voice_configure,
        description=(
            "Switch or configure a voice engine (wake|stt|tts) backend (local|cloud) at any time. "
            "Cloud engines take endpoint + cloud_model + api_key_env (environment variable NAME "
            "only, never the key itself). Local engines take a command template and model path. "
            "Changing a local command template requires confirm_command_change=true — set it "
            "only after the user explicitly confirmed the exact command in this conversation. "
            "Wake phrase is plain text matched against transcribed windows — no keyword "
            "retraining."
        ),
        schema={
            "name": "companion_voice_configure",
            "description": "Configure a voice engine backend.",
            "parameters": {
                "type": "object",
                "properties": {
                    "engine": {"type": "string", "enum": ["wake", "stt", "tts"]},
                    "enabled": {"type": "boolean", "description": "Voice consent gate: false stops the always-on microphone immediately; true (re)starts spotting."},
                    "backend": {"type": "string", "enum": ["local", "cloud"]},
                    "command": {"type": "string", "description": "Local command template. Changing it requires confirm_command_change=true after explicit user confirmation of the exact command."},
                    "confirm_command_change": {"type": "boolean", "description": "Set true only after the user explicitly confirmed the exact new command template in this conversation. Required for any command change."},
                    "model": {"type": "string", "description": "Local model path (for TTS: pocket-tts binary path)."},
                    "voice": {"type": "string"},
                    "phrase": {"type": "string", "description": "Wake phrase."},
                    "endpoint": {"type": "string", "description": "Cloud endpoint URL."},
                    "cloud_model": {"type": "string"},
                    "api_key_env": {"type": "string", "description": "Env var holding the API key."},
                },
                "required": ["engine"],
            },
        },
    )
    ctx.register_tool(
        name="companion_voice_setup",
        toolset="realmheart_companion",
        handler=_companion_voice_setup,
        description=(
            "Pull and install the suggested local voice stack for an engine (wake: ensures the "
            "Parakeet STT stack the windowed-ASR spotter verifies phrases against — "
            "sha256-verified parakeet.cpp runtime + Parakeet 110M GGUF; stt: same parakeet.cpp "
            "runtime + Parakeet 110M GGUF; tts: pulls the pinned Pocket "
            "TTS standalone binary (English 18.2M) and pre-warms its weights). "
            "Runs in the background on the widget; poll companion_voice_status "
            "for the outcome. Setup failures are reported back via status, never hidden."
        ),
        schema={
            "name": "companion_voice_setup",
            "description": "Download/setup the suggested local voice engine.",
            "parameters": {
                "type": "object",
                "properties": {
                    "engine": {"type": "string", "enum": ["wake", "stt", "tts"]},
                },
                "required": ["engine"],
            },
        },
    )
