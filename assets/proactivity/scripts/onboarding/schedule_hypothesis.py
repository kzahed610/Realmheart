#!/usr/bin/env python3
"""Schedule hypothesis (Phase 8 slice 5b).

Turns the routine-sweep digest (+ wizard answers recorded in
state/onboarding-answers.json) into a plain-text hypothesis
file with per-entry confidence. Presented for correction,
never treated as fact; nothing is scheduled from it.
"""

from __future__ import annotations

import argparse
import json
import os
import sys
from pathlib import Path


def build_hypothesis(digest: dict, answers: dict, now_iso: str) -> str:
    # L-18: normalize to exactly 24 numeric hours — a short/non-numeric
    # histogram used to IndexError (round-39, unfixed until now).
    # N-09: non-list scalars (int/float/str) must not crash list().
    raw_hist = digest.get("hour_histogram") if isinstance(digest, dict) else None
    if not isinstance(raw_hist, list):
        raw_hist = []
    hist = [int(v) if isinstance(v, (int, float)) and not isinstance(v, bool) else 0
            for v in list(raw_hist)[:24]]
    hist += [0] * (24 - len(hist))
    peak = max(hist) if hist else 0
    lines = [
        "# Schedule hypothesis (UNVERIFIED — correct freely)",
        f"Generated: {now_iso}",
        "",
    ]

    # Active windows: contiguous hours at >=25% of peak activity.
    if peak > 0:
        threshold = max(1, peak // 4)
        windows: list[tuple[int, int]] = []
        start: int | None = None
        for hour in range(25):
            active = hour < 24 and hist[hour] >= threshold
            if active and start is None:
                start = hour
            elif not active and start is not None:
                windows.append((start, hour))
                start = None
        # N-09: inferred entries carry the digest's generation date
        # as their verified-as-of date (never a false "today").
        digest_verified = (str(digest.get("generated_at"))
                           if isinstance(digest, dict) and digest.get("generated_at")
                           else now_iso)
        lines.append("## Inferred active windows (file activity)")
        for a, b in windows:
            span = hist[a:b]
            conf = sum(span) / (peak * max(1, b - a))
            lines.append(
                f"- ~{a:02d}:00–{(b % 24):02d}:00 "
                f"(confidence {conf:.2f}, source: file-activity digest, "
                f"last verified {digest_verified})"
            )
        # Quietest stretch as sleep candidate.
        quiet_start, quiet_len = 0, 0
        cur_start, cur_len = 0, 0
        for hour in range(24):
            if hist[hour] < threshold:
                cur_len += 1
                if cur_len > quiet_len:
                    quiet_start, quiet_len = cur_start, cur_len
            else:
                cur_start, cur_len = hour + 1, 0
        if quiet_len >= 4:
            lines.append(
                f"- likely quiet/sleep ~{quiet_start:02d}:00–"
                f"{(quiet_start + quiet_len) % 24:02d}:00 "
                f"(confidence 0.50, source: longest low-activity stretch, "
                f"last verified {digest_verified})"
            )
    else:
        lines.append("## Inferred active windows (file activity)")
        lines.append("- (no file activity in digest — hypothesis unavailable)")

    entries = answers.get("entries") if isinstance(answers, dict) else None
    lines.append("")
    lines.append("## Your stated routine (from onboarding answers)")
    if entries:
        for e in entries:
            if isinstance(e, dict) and e.get("label"):
                # N-09: no recorded date renders honestly as
                # unverified — generation date must never masquerade
                # as a verification date (defeats §12 decay-by-age).
                verified = e.get("last_verified")
                vtext = f"last verified {verified}" if verified else "unverified date"
                lines.append(f"- {e['label']}: {e.get('window_text', '')} "
                             f"(user-stated, {vtext})")
    else:
        lines.append("- (none recorded yet)")

    lines.append("")
    lines.append("## Notes")
    lines.append("- Confidence is a heuristic score, not a probability.")
    lines.append("- Nothing is scheduled from this file; enablement is a manual step.")
    return "\n".join(lines) + "\n"


def default_root() -> Path:
    cfg = os.environ.get("XDG_CONFIG_HOME") or str(Path.home() / ".config")
    return Path(cfg) / "realmheart" / "proactivity"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root", type=Path, default=default_root())
    ap.add_argument("--digest", type=Path, default=None)
    ap.add_argument("--answers", type=Path, default=None)
    ap.add_argument("--out", type=Path, default=None)
    args = ap.parse_args(argv)

    root = args.root
    # N-06: line-one pause sentinel — refuse the write while paused.
    if (root / "pause").exists():
        print("error: paused", file=sys.stderr)
        return 2
    digest_path = args.digest or (root / "state" / "routine-digest.json")
    answers_path = args.answers or (root / "state" / "onboarding-answers.json")
    out = args.out or (root / "state" / "schedule-hypothesis.md")

    try:
        digest = json.loads(digest_path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        print(f"error: cannot read digest {digest_path}: {exc}", file=sys.stderr)
        return 2
    try:
        answers = json.loads(answers_path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        answers = {}

    import datetime
    now_iso = datetime.datetime.now().astimezone().isoformat(timespec="seconds")
    text = build_hypothesis(digest, answers, now_iso)
    out.parent.mkdir(parents=True, exist_ok=True)
    tmp = out.with_suffix(out.suffix + ".tmp")
    tmp.write_text(text, encoding="utf-8")
    tmp.replace(out)
    print(f"hypothesis -> {out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
