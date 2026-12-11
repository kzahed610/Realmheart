#!/usr/bin/env python3
"""Hyprland context collector (Phase 8 slice 2, testing-phase).

Watches the Hyprland socket2 event stream and quietly maintains:
  - state/context.json       current focus snapshot (rewritten)
  - state/observations.jsonl append-only meaningful-change log
  - state/heartbeat-state.json  last_seen timestamp

Privacy: metadata only. Window titles are recorded ONLY when
config/privacy.yaml sets collect.window_titles: true (shipped
default false). Optionally also watches logind PrepareForSleep
(via dbus-monitor) and records sleep_start/sleep_end.

Modes:
  (default)        live: socket2 loop (+login1 when --login1)
  --events-file F  replay fixture lines from F, then exit (tests)
  --login1-lines F replay fixture dbus-monitor lines, then exit
  --duration S     live for S seconds, then exit (manual smoke)

Nothing here prompts, models, or schedules anything. It is run
on demand during the testing phase; installing it as a service
is a later, explicitly-approved step.
"""

from __future__ import annotations

import argparse
import json
import os
import socket
import subprocess
import sys
import time
from pathlib import Path

MAX_OBSERVATIONS_BYTES = 5_000_000

# Always-denied window classes (vault/credential apps), enforced
# even with an empty user denylist. Denied windows are recorded
# as "[denied]" (context without identity — slice-5 decision D2).
BUILTIN_DENIED_CLASSES = {
    "keepassxc", "keepass", "bitwarden", "1password", "proton pass",
    "gnome-keyring", "kwalletmanager", "enpass", "dashlane",
    "lastpass", "nordpass", "seahorse", "ssh-askpass",
}
# Prefix-denied classes (pinentry variants: pinentry-qt, pinentry-gtk-2...)
BUILTIN_DENIED_PREFIXES = ("pinentry",)
DENIED_LABEL = "[denied]"


def load_denylist(root: Path) -> dict:
    """Parse config/denylist.yaml lists (small targeted parser,
    same shape as gate-rules.yaml). Missing file -> empty."""
    deny: dict = {
        "deny_classes": set(BUILTIN_DENIED_CLASSES),
        "deny_title_substrings": [],
        "deny_path_patterns": [],
    }
    cfg = root / "config" / "denylist.yaml"
    if not cfg.is_file():
        return deny
    current: str | None = None
    for raw in cfg.read_text(encoding="utf-8").splitlines():
        stripped = raw.strip()
        if not stripped or stripped.startswith("#"):
            continue
        if stripped.startswith("- ") and current in deny:
            item = stripped[2:].strip()
            if len(item) >= 2 and item[0] == item[-1] and item[0] in "\"'":
                item = item[1:-1]
            if current == "deny_classes":
                deny[current].add(item.lower())
            else:
                deny[current].append(item)
            continue
        if ":" in stripped:
            key = stripped.partition(":")[0].strip()
            current = key if key in deny else None
    return deny


def atomic_write_json(path: Path, payload: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(payload, ensure_ascii=False) + "\n", encoding="utf-8")
    tmp.replace(path)


def titles_enabled(root: Path) -> bool:
    """One-key YAML read: collect.window_titles under privacy.yaml.

    Deliberately tiny parser (no yaml dependency): scans for a
    `window_titles:` line under the `collect:` block.
    """
    cfg = root / "config" / "privacy.yaml"
    if not cfg.is_file():
        return False
    in_collect = False
    for raw in cfg.read_text(encoding="utf-8").splitlines():
        stripped = raw.strip()
        if stripped.startswith("collect:"):
            in_collect = True
            continue
        if in_collect:
            if stripped.startswith("window_titles:"):
                value = stripped.split(":", 1)[1].strip().lower()
                return value in ("true", "yes", "on")
            if raw and not raw.startswith((" ", "\t")) and not stripped.startswith("#"):
                in_collect = False
    return False


def _fullscreen_flag(value) -> bool:
    """H-01: hyprctl reports fullscreen as bool (older) or int mode
    (newer); socket2's fullscreen event carries text 0/1. Accept all."""
    if isinstance(value, bool):
        return value
    if isinstance(value, (int, float)):
        return value != 0
    if isinstance(value, str):
        return value.strip().lower() in ("1", "true")
    return False


def _addr(value: str) -> str:
    """Normalize window addresses: hyprctl uses 0x-prefixed hex,
    socket2 events use bare hex — one canonical form (bare)."""
    return value[2:] if value.startswith("0x") else value


class Collector:
    def __init__(self, root: Path, include_titles: bool, now=time.time, denylist: dict | None = None):
        self.root = root
        self.include_titles = include_titles
        self.denylist = denylist or load_denylist(root)
        self.now = now
        self.workspace: str | None = None
        self.focused_address: str | None = None
        self.windows: dict[str, dict] = {}  # address -> window record
        self.last_observation: str | None = None

    def prime(self, workspace, clients, focused_address=None) -> None:
        """Seed snapshot from hyprctl JSON (live startup only).

        socket2 is event-only: without priming, workspace/windows
        stay unknown until the first switch/open. clients entries
        are `hyprctl -j clients` dicts (address/class/workspace).
        """
        if workspace is not None:
            self.workspace = str(workspace)
        for entry in clients or []:
            raw_address = entry.get("address")
            if not raw_address:
                continue
            address = _addr(raw_address)
            ws = entry.get("workspace") or {}
            clean_cls, clean_title = self._sanitize(entry.get("class", ""), entry.get("title"))
            self.windows[address] = {
                "address": address,
                "class": clean_cls,
                "workspace": str(ws.get("name")) if isinstance(ws, dict) and ws.get("name") is not None else None,
                "title": clean_title,
                "fullscreen": _fullscreen_flag(entry.get("fullscreen")),
            }
        if focused_address:
            self.focused_address = _addr(focused_address)

    # -- state emission -------------------------------------------------
    def _title(self, value: str | None) -> str | None:
        return value if (self.include_titles and value) else None

    def _sanitize(self, cls: str, title: str | None) -> tuple[str, str | None]:
        """Denylist enforcement at record-write time (slice 5):
        denied class -> '[denied]' and no title; denied title
        substring -> title withheld even when titles are on.
        A record already anonymized to '[denied]' stays denied:
        title events must never re-leak into it (round-37)."""
        if cls == DENIED_LABEL:
            return DENIED_LABEL, None
        lowered_cls = cls.lower()
        if (
            lowered_cls in self.denylist.get("deny_classes", set())
            or lowered_cls.startswith(BUILTIN_DENIED_PREFIXES)
        ):
            return DENIED_LABEL, None
        out_title = self._title(title)
        if out_title:
            lowered = out_title.lower()
            for sub in self.denylist.get("deny_title_substrings", []):
                if sub.lower() in lowered:
                    return cls, None
        return cls, out_title

    def snapshot(self) -> dict:
        focused = self.windows.get(self.focused_address or "")
        # H-01 quiet verdict for gate/briefing readers (widget-side
        # producer is the §6.3 authority; this mirrors fullscreen/game).
        quiet = {"active": False, "reason": None}
        if focused is not None and focused.get("fullscreen"):
            cls = str(focused.get("class") or "")
            quiet = {"active": True,
                     "reason": "game" if cls.startswith("steam_app_") else "fullscreen"}
        return {
            "ts": int(self.now()),
            "workspace": self.workspace,
            "quiet": quiet,
            "focused": (
                {
                    "address": focused["address"],
                    "class": focused["class"],
                    "title": focused.get("title"),
                    "fullscreen": bool(focused.get("fullscreen", False)),
                }
                if focused
                else None
            ),
            "windows": [
                {
                    "address": w["address"],
                    "class": w["class"],
                    "workspace": w.get("workspace"),
                    "title": w.get("title"),
                    "fullscreen": bool(w.get("fullscreen", False)),
                }
                for w in sorted(self.windows.values(), key=lambda r: r["address"])
            ],
        }

    def emit(self, observation: dict) -> None:
        # H-09: the pause sentinel stops sensing, not just surfacing.
        # In-memory tracking continues; nothing is persisted while paused
        # (no observations, no context snapshot, no heartbeat stamp).
        if (self.root / "pause").exists():
            return
        ts = int(self.now())
        obs = {"ts": ts, **observation}
        state_dir = self.root / "state"
        state_dir.mkdir(parents=True, exist_ok=True)
        log_path = state_dir / "observations.jsonl"
        if log_path.is_file() and log_path.stat().st_size > MAX_OBSERVATIONS_BYTES:
            # Rotate: current log becomes the single backup (overwrite).
            log_path.replace(state_dir / "observations.jsonl.1")
        with log_path.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps(obs, ensure_ascii=False) + "\n")
        atomic_write_json(state_dir / "context.json", self.snapshot())
        heartbeat = state_dir / "heartbeat-state.json"
        payload: dict = {"mode": "dormant", "last_seen": ts}
        if heartbeat.is_file():
            try:
                old = json.loads(heartbeat.read_text(encoding="utf-8"))
                if isinstance(old, dict) and old.get("last_heartbeat") is not None:
                    payload["last_heartbeat"] = old["last_heartbeat"]
            except (ValueError, OSError):
                pass
        atomic_write_json(heartbeat, payload)

    # -- Hyprland socket2 events ----------------------------------------
    def feed_hyprland(self, line: str) -> bool:
        """Process one socket2 line. Returns True if state changed."""
        line = line.strip()
        if ">>" not in line:
            return False
        kind, _, rest = line.partition(">>")
        changed = False
        if kind == "workspace":
            if rest != self.workspace:
                self.workspace = rest
                self.last_observation = f"workspace:{rest}"
                changed = True
        elif kind == "activewindowv2":
            # Wire format: BARE ADDRESS only ("activewindowv2>>0xADDR").
            # A trailing ",class" is tolerated defensively, but a
            # known record class (prime/openwindow) is never clobbered.
            parts = rest.split(",", 1)
            address = _addr(parts[0].strip())
            if address:
                cls = parts[1].strip() if len(parts) > 1 else ""
                clean_cls = self._sanitize(cls, None)[0] if cls else ""
                rec = self.windows.setdefault(
                    address,
                    {"address": address, "class": clean_cls, "workspace": self.workspace, "title": None},
                )
                if clean_cls and clean_cls != rec["class"]:
                    rec["class"] = clean_cls
                    changed = True
                if address != self.focused_address:
                    self.focused_address = address
                    changed = True
        elif kind == "activewindow":
            # Wire format: "CLASS,TITLE" — carries NO address. It
            # must never touch focused_address (round-31 MAJOR:
            # focus was corrupted with the class string). Apply the
            # gated title to the focused (or class-matching) record.
            parts = rest.split(",", 1)
            cls = parts[0].strip()
            title = parts[1] if len(parts) > 1 else ""
            rec = self.windows.get(self.focused_address or "")
            if rec is None or (cls and rec.get("class") != cls):
                rec = next(
                    (w for w in self.windows.values() if w.get("class") == cls),
                    None,
                )
            if rec is not None:
                applied = self._sanitize(rec.get("class", ""), title)[1]
                if applied is not None and applied != rec.get("title"):
                    rec["title"] = applied
                    changed = True
        elif kind == "activetitlev2":
            parts = rest.split(",", 1)
            address = _addr(parts[0].strip())
            title = parts[1] if len(parts) > 1 else ""
            rec = self.windows.get(address)
            if rec is not None:
                applied = self._sanitize(rec.get("class", ""), title)[1]
                if applied != rec.get("title"):
                    rec["title"] = applied
                    changed = True
        elif kind == "openwindow":
            parts = rest.split(",", 3)
            if len(parts) >= 3:
                address, ws, cls = (_addr(parts[0].strip()), parts[1].strip(), parts[2].strip())
                title = parts[3] if len(parts) > 3 else ""
                clean_cls, clean_title = self._sanitize(cls, title)
                self.windows[address] = {
                    "address": address,
                    "class": clean_cls,
                    "workspace": ws,
                    "title": clean_title,
                }
                changed = True
        elif kind == "closewindow":
            address = _addr(rest.strip())
            if address in self.windows:
                del self.windows[address]
                if self.focused_address == address:
                    self.focused_address = None
                changed = True
        elif kind == "moveworkspacev2":
            parts = rest.split(",", 1)
            if len(parts) == 2:
                ws, address = parts[0].strip(), _addr(parts[1].strip())
                rec = self.windows.get(address)
                if rec is not None and rec.get("workspace") != ws:
                    rec["workspace"] = ws
                    changed = True
        elif kind == "focusmon":
            parts = rest.split(",", 1)
            if len(parts) == 2 and parts[1].strip() != self.workspace:
                self.workspace = parts[1].strip()
                changed = True
        elif kind == "fullscreen":
            # socket2: fullscreen>>0|1 for the focused window (H-01).
            rec = self.windows.get(self.focused_address or "")
            if rec is not None:
                want = _fullscreen_flag(rest.strip())
                if bool(rec.get("fullscreen", False)) != want:
                    rec["fullscreen"] = want
                    changed = True
        if changed:
            event_kind = kind
            self.emit({"event": event_kind, "workspace": self.workspace,
                       "focused_class": (self.windows.get(self.focused_address or "", {}) or {}).get("class")})
        return changed

    # -- logind sleep/wake ----------------------------------------------
    def feed_login1(self, line: str) -> bool:
        if "PrepareForSleep" in line:
            return False  # header line; the boolean line follows
        stripped = line.strip()
        if stripped in ("boolean true", "boolean false"):
            sleeping = stripped.endswith("true")
            self.emit({"event": "sleep_start" if sleeping else "sleep_end"})
            return True
        return False


def socket2_path() -> Path:
    runtime = os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")
    sig = os.environ.get("HYPRLAND_INSTANCE_SIGNATURE", "")
    return Path(runtime) / "hypr" / sig / ".socket2.sock"


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--events-file", type=Path, help="replay socket2 lines, then exit")
    ap.add_argument("--login1-lines", type=Path, help="replay login1 lines, then exit")
    ap.add_argument("--duration", type=float, default=0.0, help="live seconds (0 = forever)")
    ap.add_argument("--login1", action="store_true", help="also watch logind PrepareForSleep live")
    args = ap.parse_args(argv)

    collector = Collector(args.root, titles_enabled(args.root))

    if args.events_file:
        for line in args.events_file.read_text(encoding="utf-8").splitlines():
            collector.feed_hyprland(line)
        return 0
    if args.login1_lines:
        for line in args.login1_lines.read_text(encoding="utf-8").splitlines():
            collector.feed_login1(line)
        return 0

    deadline = time.monotonic() + args.duration if args.duration > 0 else None

    login1_proc = None
    if args.login1:
        try:
            login1_proc = subprocess.Popen(
                ["dbus-monitor", "--system", "interface='org.freedesktop.login1.Manager',member='PrepareForSleep'"],
                stdout=subprocess.PIPE, text=True, bufsize=1,
            )
        except OSError:
            # L-17: a missing dbus-monitor must not crash the whole
            # collector — sleep/wake tracking is optional garnish.
            login1_proc = None

    # Prime from hyprctl so the snapshot is complete from the start
    # (socket2 alone never reports pre-existing windows).
    try:
        ws_out = subprocess.run(["hyprctl", "-j", "activeworkspace"],
                                capture_output=True, text=True, timeout=5).stdout
        cl_out = subprocess.run(["hyprctl", "-j", "clients"],
                                capture_output=True, text=True, timeout=5).stdout
        aw_out = subprocess.run(["hyprctl", "-j", "activewindow"],
                                capture_output=True, text=True, timeout=5).stdout
        focused_addr = json.loads(aw_out).get("address")
        collector.prime(json.loads(ws_out).get("name"), json.loads(cl_out), focused_addr)
        collector.emit({"event": "prime"})
    except Exception:
        pass  # unprimed collector still tracks events; snapshot fills in

    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.connect(str(socket2_path()))
    sock.settimeout(0.5)
    buf = ""
    import select  # local: replay modes don't need it

    streams = [sock]
    if login1_proc is not None and login1_proc.stdout is not None:
        streams.append(login1_proc.stdout)
    while deadline is None or time.monotonic() < deadline:
        ready, _, _ = select.select(streams, [], [], 0.5)
        for stream in ready:
            if stream is sock:
                data = sock.recv(65536).decode("utf-8", errors="replace")
                if not data:
                    return 0
                buf += data
                while "\n" in buf:
                    line, buf = buf.split("\n", 1)
                    collector.feed_hyprland(line)
            else:
                line = stream.readline()
                if line:
                    collector.feed_login1(line)
    return 0


if __name__ == "__main__":
    sys.exit(main())
