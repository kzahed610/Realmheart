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

import json
import os
import secrets
import socket
from pathlib import Path

_SOCK_ENV = "REALMHEART_COMPANION_SOCK"
_TIMEOUT = 5.0
_MAX_REPLY = 65536


def _sock_path() -> str:
    env = os.environ.get(_SOCK_ENV, "")
    if env:
        return env
    runtime = os.environ.get("XDG_RUNTIME_DIR", "")
    base = Path(runtime) if runtime else Path.home() / ".local" / "state" / "realmheart"
    return str(base / "realmheart-companion.sock")


def _send(payload: dict) -> dict:
    """Send one JSON line; return the reply object. Raises OSError/ValueError/TypeError."""
    text = json.dumps(payload)  # TypeError on non-serializable values: callers handle
    encoded = (text + "\n").encode()
    if len(encoded) > 1024 * 1024 - 4096:
        raise ValueError("payload too large for the companion surface")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(_TIMEOUT)
        sock.connect(_sock_path())
        sock.sendall(encoded)
        buf = b""
        while not buf.endswith(b"\n"):
            chunk = sock.recv(65536)
            if not chunk:
                break
            buf += chunk
            if len(buf) > _MAX_REPLY:
                raise ValueError("companion reply too large")
    reply = json.loads(buf.decode())
    if not isinstance(reply, dict):
        raise ValueError("companion reply is not an object")
    return reply


def _companion_show_panel(args: dict, **_) -> str:
    if not isinstance(args, dict):
        args = {}
    payload = {"tool": "show_panel"}
    if args.get("title"):
        payload["title"] = str(args["title"])
    if isinstance(args.get("document"), dict):
        payload["document"] = args["document"]
    elif isinstance(args.get("markdown"), str) and args["markdown"]:
        payload["markdown"] = args["markdown"]
    elif isinstance(args.get("html"), str) and args["html"]:
        payload["html"] = args["html"]
    else:
        return "Error: companion_show_panel needs one of document, markdown, or html"
    try:
        reply = _send(payload)
    except UnicodeDecodeError as exc:
        return f"Error: companion surface reply unparseable: {exc}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {exc}"
    return str(reply.get("result", "panel shown"))


def _companion_point_at(args: dict, **_) -> str:
    if not isinstance(args, dict):
        args = {}
    x = args.get("x")
    y = args.get("y")
    if not isinstance(x, (int, float)) or not isinstance(y, (int, float)):
        return "Error: companion_point_at needs numeric x and y"
    shape = args.get("shape") if args.get("shape") in ("circle", "rect", "arrow") else "circle"
    payload = {"tool": "point_at", "x": x, "y": y, "shape": shape}
    if isinstance(args.get("label"), str) and args["label"]:
        payload["label"] = args["label"]
    if isinstance(args.get("duration_ms"), (int, float)):
        payload["duration_ms"] = int(args["duration_ms"])
    try:
        reply = _send(payload)
    except UnicodeDecodeError as exc:
        return f"Error: companion surface reply unparseable: {exc}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {exc}"
    return str(reply.get("result", "point shown"))


def _companion_send_hidden(args: dict, **_) -> str:
    if not isinstance(args, dict):
        args = {}
    text = args.get("text")
    if not isinstance(text, str) or not text.strip():
        return "Error: companion_send_hidden needs non-empty text"
    try:
        reply = _send({"tool": "send_hidden", "text": text})
    except UnicodeDecodeError as exc:
        return f"Error: companion surface reply unparseable: {exc}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {exc}"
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
        return f"Error: companion surface reply unparseable: {exc}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {exc}"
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
        return f"Error: companion surface reply unparseable: {exc}"
    except (OSError, ValueError, TypeError, RecursionError, RuntimeError) as exc:
        return f"Error: companion surface unreachable: {exc}"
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


def register(ctx) -> None:
    ctx.register_tool(
        name="companion_show_panel",
        toolset="realmheart_companion",
        handler=_companion_show_panel,
        description=(
            "Show a rich panel on the user's Realmheart companion surface: markdown, sanitised "
            "HTML subset, charts, node diagrams, mermaid diagrams, tables, or images. Use for "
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
            "logical output pixels (origin top-left of the output)."
        ),
        schema={
            "name": "companion_point_at",
            "description": "Show a temporary pointing marker at screen coordinates.",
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
