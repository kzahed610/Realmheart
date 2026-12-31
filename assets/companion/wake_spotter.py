#!/usr/bin/env python3
"""Wake-phrase spotter helper for the Realmheart companion widget.

Hybrid design (M-14 spike, owner direction 2026-12-30): a dedicated
sherpa-onnx KWS model (zipformer-gigaspeech 3.3M) streams the mic
audio cheaply (measured RTF ~0.04 = ~4% of one core, ~110 MB RSS for
the whole helper process, 16/16 natural-voice synthetic positives,
0/18 negatives at score 2.0 — see WAKE_BUDGET.md). KWS hits are
CONFIRMED by the existing Parakeet window matcher before WAKE, and
the RMS-gated Parakeet windows keep running at a reduced stride as a
recall fallback (the 2026-12-09 evaluation caught only 1/3-4 of the
owner's own attempts with this same model family, so the owner's
voice remains the deciding manual test; stride 0 disables fallback).
When no KWS model/runtime is available the helper behaves exactly as
the pre-KWS Parakeet-only spotter.

Protocol (all on stdout, line-buffered; stderr unused):
  -> prints "READY" once the spotter (KWS and/or server) is ready
  -> prints "WAKE" when a confirmed phrase match fires
  -> prints "ERROR <message>" and exits 2 on failure

Input: raw little-endian s16 PCM, 16000 Hz mono, on stdin, continuous.
The parent (widget) owns the microphone; this helper only spots. It
spawns parakeet-server as a child on 127.0.0.1 when configured and
terminates it on exit. With --kws-model-dir it re-execs under a venv
python (models/wake/venv) when the system python lacks sherpa_onnx.
"""

import argparse
import array
import ctypes
import io
import json
import math
import os
import re
import select
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.request
import uuid
import wave as wavlib
from collections import deque
from pathlib import Path

SAMPLE_RATE = 16000
WINDOW_S = 2.5
HOP_S = 1.0
COOLDOWN_S = 2.0
SERVER_THREADS = "2"


def phrase_matchers(phrase: str):
    """Return (target_tokens, greeting_tokens) matcher sets for a phrase.

    The last word is the distinctive target ("assistant"); earlier words are
    greetings ("hey"). ASR variants of the target observed in practice
    (hellum/halluman/luman) are included for the known default phrase.
    """
    words = re.findall(r"[a-z]+", phrase.lower())
    if not words:
        return set(), set()
    target = words[-1]
    greetings = set(words[:-1]) | {"hello", "hi"}
    targets = {target}
    if target == "assistant":
        targets |= {"hellum", "halluman", "luman"}
    return targets, greetings


def window_matches(text: str, targets: set, greetings: set) -> bool:
    toks = re.findall(r"[a-z]+", text.lower())
    if not toks:
        return False
    has_target = any(t in targets for t in toks)
    has_greeting = any(t in greetings for t in toks)
    # M-18: the old "lumish" prefix heuristic (any token sharing the
    # first 3 letters of some arbitrarily-ordered target stem) fired on
    # ordinary speech like "hey here..." and varied run-to-run with set
    # iteration order. Exact target token only.
    return has_target and (has_greeting or toks[0] in targets)


# M-14 duty-cycle gate: normalized RMS (full-scale = 1.0) below this
# floor is silence for gating purposes and never reaches the server.
# Conservative on purpose (recall protection): conversational speech
# at laptop-mic distance sits orders of magnitude above it, while
# digital silence / muted room tone sits below it.
ENERGY_RMS_FLOOR = 0.004


def window_rms(samples: array.array) -> float:
    if not samples:
        return 0.0
    total = 0
    for value in samples:
        total += value * value
    return math.sqrt(total / len(samples)) / 32768.0


def energy_gate_open(samples: array.array, floor: float = ENERGY_RMS_FLOOR) -> bool:
    # M-14: sub-window gate — a quiet onset inside a mostly-silent
    # 2.5s window dilutes below the whole-window RMS floor and was
    # skipped; any 0.25s sub-window at/above the floor opens.
    if not samples:
        return False
    step = max(1, SAMPLE_RATE // 4)
    for start in range(0, len(samples), step):
        if window_rms(samples[start:start + step]) >= floor:
            return True
    return False


# --- Sherpa KWS (M-14 spike winner: gigaspeech zipformer 3.3M) ---
# Baked BPE pieces for the two shipped-default phrases (measured with
# sentencepiece against the model's bpe.model, 2026-12-30 spike).
# Arbitrary phrases use sentencepiece when importable (venv runtime);
# otherwise KWS declines and the Parakeet-only path runs unchanged.
_BAKED_KWS_PIECES = {
    "hey hermes": "▁HE Y ▁HER ME S",
    "hey assistant": "▁HE Y ▁ LU M EN",
}
KWS_ENCODER_CANDIDATES = (
    "encoder-epoch-12-avg-2-chunk-16-left-64.int8.onnx",
    "encoder-epoch-12-avg-2-chunk-16-left-64.onnx",
)
KWS_DECODER_CANDIDATES = (
    "decoder-epoch-12-avg-2-chunk-16-left-64.int8.onnx",
    "decoder-epoch-12-avg-2-chunk-16-left-64.onnx",
)
KWS_JOINER_CANDIDATES = (
    "joiner-epoch-12-avg-2-chunk-16-left-64.int8.onnx",
    "joiner-epoch-12-avg-2-chunk-16-left-64.onnx",
)


def kws_model_files(model_dir) -> tuple[str, str, str, str] | None:
    """(tokens, encoder, decoder, joiner) when the dir holds a usable
    gigaspeech zipformer set (int8 preferred, float accepted)."""
    base = Path(model_dir)
    tokens = base / "tokens.txt"
    if not tokens.is_file():
        return None

    def pick(candidates):
        for name in candidates:
            if (base / name).is_file():
                return str(base / name)
        return None

    enc, dec, joi = pick(KWS_ENCODER_CANDIDATES), pick(KWS_DECODER_CANDIDATES), pick(KWS_JOINER_CANDIDATES)
    if not (enc and dec and joi):
        return None
    return str(tokens), enc, dec, joi


def find_kws_venv_python(model_dir) -> str | None:
    """Venv python carrying sherpa_onnx, in priority order: explicit
    env override, then <wake models dir>/venv (sibling of the model
    dir), then <model dir>/venv."""
    override = os.environ.get("REALMHEART_KWS_PYTHON")
    candidates = []
    if override:
        candidates.append(override)
    base = Path(model_dir) if model_dir else None
    if base is not None:
        candidates.append(str(base.parent / "venv" / "bin" / "python"))
        candidates.append(str(base / "venv" / "bin" / "python"))
    for cand in candidates:
        if cand and Path(cand).is_file():
            return cand
    return None


def maybe_reexec_with_venv(model_dir, argv) -> bool:
    """Re-exec under the KWS venv python when this interpreter lacks
    sherpa_onnx. Returns True only if it re-execed (never returns then);
    False means 'stay on this interpreter' (import will decide)."""
    if os.environ.get("REALMHEART_SPOTTER_REEXEC") == "1":
        return False
    try:
        import sherpa_onnx  # noqa: F401
        return False
    except Exception:
        pass
    venv_python = find_kws_venv_python(model_dir)
    if not venv_python or Path(venv_python).resolve() == Path(sys.executable).resolve():
        return False
    env = dict(os.environ)
    env["REALMHEART_SPOTTER_REEXEC"] = "1"
    os.execve(venv_python, [venv_python, os.path.abspath(__file__), *argv], env)
    return True  # unreachable


def kws_pieces_for_phrase(phrase: str, model_dir) -> str | None:
    """BPE token-piece line for the wake phrase: sentencepiece via the
    model's bpe.model when available, else the baked default-phrase
    pieces, else None (caller falls back to Parakeet-only)."""
    normalized = " ".join(re.findall(r"[a-z]+", phrase.lower()))
    bpe = Path(model_dir) / "bpe.model" if model_dir else None
    if bpe is not None and bpe.is_file():
        try:
            import sentencepiece as spm

            proc = spm.SentencePieceProcessor(model_file=str(bpe))
            pieces = proc.encode(normalized.upper(), out_type=str)
            if pieces:
                return " ".join(pieces)
        except Exception:
            pass
    return _BAKED_KWS_PIECES.get(normalized)


def load_kws_spotter(model_dir, phrase: str, score: float, threshold: float):
    """Build a sherpa KeywordSpotter for `phrase`, or None when KWS is
    unavailable for any reason (caller then runs Parakeet-only)."""
    files = kws_model_files(model_dir)
    if files is None:
        return None
    pieces = kws_pieces_for_phrase(phrase, model_dir)
    if not pieces:
        return None
    try:
        import sherpa_onnx

        label = "_".join(phrase.upper().split())
        tmp = tempfile.NamedTemporaryFile(
            "w", suffix=".txt", delete=False, encoding="utf-8")
        with tmp:
            tmp.write(f"{pieces} @{label}\n")
        tokens, enc, dec, joi = files
        return sherpa_onnx.KeywordSpotter(
            tokens=tokens, encoder=enc, decoder=dec, joiner=joi,
            keywords_file=tmp.name, num_threads=1, sample_rate=SAMPLE_RATE,
            feature_dim=80, keywords_score=score,
            keywords_threshold=threshold, provider="cpu")
    except Exception:
        return None


def kws_result_keyword(result) -> str:
    """Normalize a sherpa result (str in current API) to 'HEY HERMES'."""
    text = result.keyword if hasattr(result, "keyword") else str(result)
    return " ".join(str(text).strip().replace("_", " ").split()).upper()


# Feed-starvation backlog drop (phantom-wake fix): while a voice
# session runs, the widget feeds the LISTENING pipeline, not this
# spotter — stdin starves for the whole conversation. The ring tail
# from before the wake then replays window-by-window on resume and
# re-matches the old phrase ("ghost wake" seconds after listen-stop).
# When the reader has seen no input for this long AND unprocessed
# ring audio remains, the backlog is stale by definition: drop it.
STARVE_DROP_S = 2.5


def should_drop_backlog(now: float, last_read_at: float, total: int,
                        processed_until: int) -> bool:
    return total > processed_until and (now - last_read_at) > STARVE_DROP_S


def wav_bytes(samples: array.array) -> bytes:
    buf = io.BytesIO()
    handle = wavlib.open(buf, "wb")
    handle.setnchannels(1)
    handle.setsampwidth(2)
    handle.setframerate(SAMPLE_RATE)
    handle.writeframes(samples.tobytes())
    handle.close()
    return buf.getvalue()


def transcribe(server_port: int, samples: array.array) -> str:
    body = wav_bytes(samples)
    boundary = "----wake" + uuid.uuid4().hex
    payload = (
        f"--{boundary}\r\n"
        'Content-Disposition: form-data; name="file"; filename="window.wav"\r\n'
        "Content-Type: audio/wav\r\n\r\n"
    ).encode() + body + f"\r\n--{boundary}--\r\n".encode()
    req = urllib.request.Request(
        f"http://127.0.0.1:{server_port}/v1/audio/transcriptions",
        data=payload,
        headers={"Content-Type": f"multipart/form-data; boundary={boundary}"},
        method="POST",
    )
    with urllib.request.urlopen(req, timeout=30) as resp:
        return json.loads(resp.read().decode()).get("text", "")


def _set_pdeathsig() -> None:
    # H-07: if the helper dies by SIGKILL, the kernel still delivers
    # SIGTERM to the server child so it cannot outlive us as an orphan.
    try:
        libc = ctypes.CDLL("libc.so.6", use_errno=True)
        PR_SET_PDEATHSIG = 1
        libc.prctl(PR_SET_PDEATHSIG, signal.SIGTERM, 0, 0, 0)
    except Exception:
        pass


def pick_free_port() -> int:
    # H-07: an ephemeral port per instance — a fixed port let a stale
    # orphaned server silently serve the next spotter's windows.
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def spawn_server(server_bin: str, model_path: str, port: int) -> subprocess.Popen:
    return subprocess.Popen(
        [server_bin, "--model", model_path, "--host", "127.0.0.1",
         "--port", str(port), "--threads", SERVER_THREADS],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        preexec_fn=_set_pdeathsig)


def wait_ready(server: subprocess.Popen, port: int, deadline_s: float = 60.0) -> bool:
    until = time.time() + deadline_s
    while time.time() < until:
        if server.poll() is not None:
            return False
        try:
            transcribe(port, array.array("h", [0] * 1600))
            # H-07 residual: a foreign process that grabbed the port
            # between pick and bind would answer here while OUR server
            # exited on bind failure — re-verify ours is still alive.
            return server.poll() is None
        except Exception:
            time.sleep(0.4)
    return False


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--server-bin", default="")
    parser.add_argument("--stt-model", default="")
    parser.add_argument("--phrase", required=True)
    parser.add_argument("--kws-model-dir", default="")
    parser.add_argument("--kws-score", type=float, default=2.0)
    parser.add_argument("--kws-threshold", type=float, default=0.25)
    parser.add_argument("--kws-fallback-stride", type=int, default=4,
                        help="Parakeet fallback cadence in KWS mode (hops; 0=off)")
    args = parser.parse_args()

    if args.kws_model_dir:
        maybe_reexec_with_venv(args.kws_model_dir, sys.argv[1:])

    targets, greetings = phrase_matchers(args.phrase)
    if not targets:
        print(f"ERROR unusable wake phrase: {args.phrase!r}", flush=True)
        return 2

    # H-07: SIGTERM must run the finally below (which reaps the server),
    # not terminate abruptly. SystemExit raised in the main thread does
    # exactly that; the widget escalates SIGTERM only after its
    # stdin-close grace already failed.
    def _on_sigterm(_signum, _frame):
        raise SystemExit(0)

    signal.signal(signal.SIGTERM, _on_sigterm)

    spotter = None
    if args.kws_model_dir:
        spotter = load_kws_spotter(args.kws_model_dir, args.phrase,
                                   args.kws_score, args.kws_threshold)
    server = None
    port = None
    server_ok = False
    server_cfg = bool(args.server_bin) and bool(args.stt_model) \
        and Path(args.server_bin).is_file() and Path(args.stt_model).is_file()
    if server_cfg:
        port = pick_free_port()
        server = spawn_server(args.server_bin, args.stt_model, port)
        server_ok = wait_ready(server, port)
        if not server_ok and server.poll() is None:
            server.terminate()
    if not server_ok and spotter is None:
        if not server_cfg:
            print(f"ERROR parakeet-server not found: {args.server_bin}", flush=True)
        else:
            print("ERROR parakeet-server did not become ready", flush=True)
        return 2
    try:
        print("READY", flush=True)

        # Reader thread keeps stdin draining into a sample ring while the
        # main loop transcribes — otherwise transcribe latency backs up
        # the pipe and the widget-side queue drops audio spans, tearing
        # wake phrases apart (verified live 2026-12-09). Windows are
        # scheduled by absolute sample index and the ring only evicts
        # audio the main loop has already processed, so fast (file)
        # input cannot skip windows either.
        stdin_fd = sys.stdin.buffer.fileno()
        ring: deque = deque()
        ring_lock = threading.Lock()
        state = {"total": 0, "eof": False, "processed_until": 0,
                 "last_read_at": time.monotonic(), "drop_before": 0}
        window_samples = int(WINDOW_S * SAMPLE_RATE)
        hop_samples = int(HOP_S * SAMPLE_RATE)

        def reader() -> None:
            skipped = 0  # samples evicted from the ring front
            while True:
                ready, _, _ = select.select([stdin_fd], [], [], 0.25)
                if not ready:
                    # Starvation watch (see should_drop_backlog): the
                    # widget stops feeding while a voice session runs.
                    # Drop the pre-session ring tail here — the reader
                    # owns `skipped`, so its accounting stays exact —
                    # and tell the main loop to jump past it.
                    with ring_lock:
                        if should_drop_backlog(time.monotonic(),
                                               state["last_read_at"],
                                               state["total"],
                                               state["processed_until"]):
                            ring.clear()
                            skipped = state["total"]
                            state["drop_before"] = state["total"]
                    continue
                chunk = os.read(stdin_fd, 3200 * 2)  # 0.2 s of s16 mono
                if not chunk:
                    break
                if len(chunk) % 2:
                    chunk = chunk[:-1]
                if not chunk:
                    continue
                block = array.array("h")
                block.frombytes(chunk)
                with ring_lock:
                    state["last_read_at"] = time.monotonic()
                    ring.append(block)
                    state["total"] += len(block)
                    frontier = max(0, state["processed_until"] - window_samples)
                    while ring and skipped + len(ring[0]) <= frontier:
                        skipped += len(ring.popleft())
            state["eof"] = True

        threading.Thread(target=reader, daemon=True).start()
        next_window_end = hop_samples
        cooldown_until_sample = 0
        expected_label = " ".join(args.phrase.upper().split())
        kws_stream = spotter.create_stream() if spotter is not None else None
        kws_fed = 0
        hop_count = 0

        def ring_slice(start_idx: int, end_idx: int):
            """Copy samples [start_idx, end_idx) out of the ring, or None."""
            with ring_lock:
                skipped = state["total"] - sum(len(b) for b in ring)
                if start_idx < skipped:
                    return None  # already evicted (should not happen)
                out = array.array("h")
                pos = skipped
                for part in ring:
                    part_end = pos + len(part)
                    lo = max(start_idx, pos)
                    hi = min(end_idx, part_end)
                    if lo < hi:
                        out.extend(part[lo - pos:hi - pos])
                    pos = part_end
                    if pos >= end_idx:
                        break
                return out if len(out) == end_idx - start_idx else None

        while True:
            with ring_lock:
                total = state["total"]
                eof = state["eof"]
                drop_before = state["drop_before"]
                state["drop_before"] = 0
            if drop_before and next_window_end < drop_before + hop_samples:
                # Stale backlog dropped by the reader (starvation):
                # resume windows from fresh audio only.
                next_window_end = drop_before + hop_samples
                cooldown_until_sample = max(cooldown_until_sample, next_window_end)
                kws_fed = max(kws_fed, drop_before)
                if kws_stream is not None:
                    spotter.reset_stream(kws_stream)
                with ring_lock:
                    state["processed_until"] = next_window_end
                continue
            if total < next_window_end:
                if eof:
                    return 0
                time.sleep(0.05)
                continue
            window_end = next_window_end
            next_window_end += hop_samples
            if window_end < cooldown_until_sample:
                kws_fed = max(kws_fed, window_end)
                with ring_lock:
                    state["processed_until"] = window_end
                continue
            if server is not None and server.poll() is not None:
                if spotter is None:
                    print("ERROR parakeet-server exited unexpectedly", flush=True)
                    return 2
                server_ok = False  # KWS-only from here: hits trusted directly
                server = None
            window = ring_slice(window_end - window_samples, window_end)
            with ring_lock:
                state["processed_until"] = window_end
            if window is None:
                continue
            hop_count += 1

            # KWS first: stream every new sample through the spotter.
            kws_hit = False
            if kws_stream is not None:
                pos = kws_fed
                while pos < window_end and not kws_hit:
                    piece = ring_slice(pos, min(pos + SAMPLE_RATE // 10, window_end))
                    if piece is None:
                        break
                    floats = array.array("f", (v / 32768.0 for v in piece))
                    kws_stream.accept_waveform(SAMPLE_RATE, floats)
                    pos += len(piece)
                    guard = 0
                    while spotter.is_ready(kws_stream) and guard < 200:
                        guard += 1
                        spotter.decode_stream(kws_stream)
                        kw = kws_result_keyword(spotter.get_result(kws_stream))
                        if kw:
                            kws_hit = kw == expected_label
                            spotter.reset_stream(kws_stream)
                            break
                kws_fed = window_end
            if kws_hit:
                if server_ok:
                    try:
                        text = transcribe(port, window)
                    except Exception:
                        text = ""
                    if not window_matches(text, targets, greetings):
                        continue  # KWS false alarm: Parakeet arbitrates
                print("WAKE", flush=True)
                cooldown_until_sample = window_end + int(COOLDOWN_S * SAMPLE_RATE)
                continue

            # Parakeet fallback: every hop without KWS (legacy), else
            # every `stride`-th hop (0 disables). Silence windows skip
            # the server entirely (M-14 gate) in both modes.
            stride = args.kws_fallback_stride if spotter is not None else 1
            if not server_ok or stride <= 0 or hop_count % stride != 0:
                continue
            if not energy_gate_open(window):
                continue
            try:
                text = transcribe(port, window)
            except Exception as exc:
                print(f"ERROR transcription request failed: {exc}", flush=True)
                return 2
            if window_matches(text, targets, greetings):
                print("WAKE", flush=True)
                cooldown_until_sample = window_end + int(COOLDOWN_S * SAMPLE_RATE)
    except BrokenPipeError:
        return 0
    finally:
        if server is not None and server.poll() is None:
            server.terminate()
            try:
                server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()


if __name__ == "__main__":
    raise SystemExit(main())
