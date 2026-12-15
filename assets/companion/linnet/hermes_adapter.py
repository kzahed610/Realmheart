#!/usr/bin/env python3
"""Hermes command-provider adapter for Linnet TTS (linnet-en-35m, fp16).

Fast, streaming-capable, low-RAM local TTS. Hermes' command providers are
one-shot (text file in, audio file out), so this adapter does a single
synthesis per call; Hermes' own sentence chunker supplies the streaming
behaviour by calling once per sentence.

Measured on an i5-11300H (4 threads): TTFA ~60-90 ms, RTF ~0.12, peak RSS ~196 MB.
"""

from __future__ import annotations

import argparse
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

BASE = Path.home() / ".local/share/linnet-tts"
MODEL = BASE / "models" / "linnet-en-35m.fp16.safetensors"
TOKENIZER = BASE / "models" / "tokenizer.model"
VOICES = BASE / "models" / "voices"
DEFAULT_VOICE = "linnet-en-f1"

# Playback rate multiplier. 1.0 = as generated; 0.9 = 10% slower, same pitch.
# Hermes passes its `speed` value through {speed} in the command template.
DEFAULT_SPEED = 1.0


def resolve_voice(voice: str) -> Path:
    """Accept a bare voice name, a name with .npy, or an explicit path."""
    if not voice:
        return VOICES / f"{DEFAULT_VOICE}.npy"
    p = Path(voice).expanduser()
    if p.is_file():
        return p
    for candidate in (VOICES / voice, VOICES / f"{voice}.npy", VOICES / f"linnet-en-{voice}.npy"):
        if candidate.is_file():
            return candidate
    raise FileNotFoundError(f"Linnet voice not found: {voice}")


def slow_audio(audio, sample_rate: int, speed: float, out_path: Path) -> None:
    """Time-stretch *audio* to 1/speed length, preserving pitch, then write *out_path*.

    Hermes' `speed` is a playback-rate multiplier (1.1 = faster, 0.9 = slower).
    atempo uses the same convention: a factor of 0.9 plays at 0.9x rate, which
    makes the audio 1/0.9 = 1.111x longer. So the tempo factor IS `speed`.
    rubberband is the high-quality stretcher; atempo is the fallback.
    """
    import numpy as np
    import soundfile as sf

    sf.write(str(out_path), np.asarray(audio, dtype="float32"),
             sample_rate, format="WAV", subtype="PCM_16")

    if abs(speed - 1.0) < 1e-3:
        return

    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        print("ffmpeg not found; playing at generated speed", file=sys.stderr)
        return

    tempo = speed
    # atempo only accepts 0.5-100 in one instance; chain for extreme values.
    stages: list[float] = []
    remaining = tempo
    while remaining > 2.0:
        stages.append(2.0)
        remaining /= 2.0
    while remaining < 0.5:
        stages.append(0.5)
        remaining /= 0.5
    stages.append(remaining)

    have_rb = subprocess.run(
        [ffmpeg, "-hide_banner", "-filters"],
        capture_output=True, text=True).stdout.find("rubberband") >= 0

    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "in.wav"
        dst = Path(td) / "out.wav"
        src.write_bytes(out_path.read_bytes())
        if have_rb:
            # rubberband preserves formants and transients far better than atempo.
            af = f"rubberband=tempo={tempo:.6f}:pitch=1.0"
        else:
            af = ",".join(f"atempo={s:.6f}" for s in stages)
        proc = subprocess.run(
            [ffmpeg, "-v", "error", "-y", "-i", str(src), "-af", af,
             "-ar", str(sample_rate), "-ac", "1", "-c:a", "pcm_s16le", str(dst)],
            capture_output=True, text=True)
        if proc.returncode != 0 or not dst.is_file():
            print(f"tempo adjust failed, keeping original speed: {proc.stderr.strip()[:300]}",
                  file=sys.stderr)
            return
        out_path.write_bytes(dst.read_bytes())


def _speed(value: str) -> float:
    """Parse a speed value, tolerating Hermes' empty {speed} when tts.speed is unset."""
    try:
        parsed = float(str(value).strip())
    except (TypeError, ValueError):
        return DEFAULT_SPEED
    # Guard against nonsense (0 would be a divide-by-zero in the tempo math).
    return parsed if 0.5 <= parsed <= 2.0 else DEFAULT_SPEED


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--input", required=True, type=Path, help="UTF-8 text file from Hermes")
    ap.add_argument("--output", required=True, type=Path, help="WAV path requested by Hermes")
    ap.add_argument("--voice", default=DEFAULT_VOICE, help="Voice name (f1/m1) or .npy path")
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--threads", type=int, default=0, help="0 = runtime default (4)")
    # nargs="?" + const: Hermes renders {speed} as an empty string when tts.speed
    # is unset, which would otherwise abort with "expected one argument".
    ap.add_argument("--speed", nargs="?", const=DEFAULT_SPEED, default=DEFAULT_SPEED,
                    type=_speed,
                    help="Playback rate multiplier (0.9 = 10%% slower, same pitch)")
    args = ap.parse_args()

    if not MODEL.is_file() or not TOKENIZER.is_file():
        print(f"Linnet model/tokenizer missing under {BASE}/models", file=sys.stderr)
        return 2

    text = args.input.read_text(encoding="utf-8").strip()
    if not text:
        # Hermes treats an existing empty output as silence, not an error.
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_bytes(b"")
        return 0

    try:
        voice_path = resolve_voice(args.voice)
    except FileNotFoundError as exc:
        print(str(exc), file=sys.stderr)
        return 2

    import numpy as np
    import soundfile as sf
    import linnet_tts

    model = linnet_tts.Model(str(MODEL), str(TOKENIZER))
    if args.threads > 0:
        try:
            model.set_threads(args.threads)
        except Exception:
            pass

    voice = model.load_voice(str(voice_path))
    audio = model.synthesize(text, voice, temp=0.3, cfg=2.0, seed=args.seed)

    args.output.parent.mkdir(parents=True, exist_ok=True)
    # Hermes writes chunk paths without a format-bearing extension (e.g.
    # "reply.chunk001"), so libsndfile cannot infer the container from the
    # name. slow_audio() always writes real WAV bytes (Hermes sniffs it anyway).
    slow_audio(audio, model.sample_rate, args.speed, args.output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())