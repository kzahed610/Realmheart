#!/usr/bin/env python3
"""Wake-phrase spotter helper for the Realmheart companion widget.

Design note (2026-12-09): the sherpa zipformer-gigaspeech KWS model was
evaluated first and rejected — on the target user's recorded attempts it
caught at most 1 of 3-4 utterances at ANY boost/threshold (float or
int8), while Parakeet ASR decoded every attempt accurately. This helper
therefore verifies the wake phrase with sliding-window Parakeet
transcription against the locally pulled parakeet-server (already part
of the STT stack), trading a little CPU (~0.2s transcribe per 1s hop)
for reliable recall.

M-14 duty cycle (2026-12-12): an RMS energy gate now sits in front of
transcribe — silence-level windows never reach the server, so true
idle cost is an RMS pass, not a transcription per hop. The accepted
budget deviation + measured numbers live in
assets/companion/WAKE_BUDGET.md.

Protocol (all on stdout, line-buffered; stderr unused):
  -> prints "READY" once the transcription server answers
  -> prints "WAKE" when a window's transcript matches the phrase
  -> prints "ERROR <message>" and exits 2 on failure

Input: raw little-endian s16 PCM, 16000 Hz mono, on stdin, continuous.
The parent (widget) owns the microphone; this helper only spots. It
spawns parakeet-server as a child on 127.0.0.1 and terminates it on exit.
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
    parser.add_argument("--server-bin", required=True)
    parser.add_argument("--stt-model", required=True)
    parser.add_argument("--phrase", required=True)
    args = parser.parse_args()

    if not Path(args.server_bin).is_file():
        print(f"ERROR parakeet-server not found: {args.server_bin}", flush=True)
        return 2
    if not Path(args.stt_model).is_file():
        print(f"ERROR STT model not found: {args.stt_model}", flush=True)
        return 2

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

    port = pick_free_port()
    server = spawn_server(args.server_bin, args.stt_model, port)
    try:
        if not wait_ready(server, port):
            print("ERROR parakeet-server did not become ready", flush=True)
            return 2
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
                with ring_lock:
                    state["processed_until"] = window_end
                continue
            if server.poll() is not None:
                print("ERROR parakeet-server exited unexpectedly", flush=True)
                return 2
            window = ring_slice(window_end - window_samples, window_end)
            with ring_lock:
                state["processed_until"] = window_end
            if window is None:
                continue
            # M-14 duty cycle: silence windows skip the server entirely.
            # processed_until already advanced above, so gating never
            # stalls the ring. Gate-open windows transcribe exactly as
            # before (recall path unchanged for any real utterance).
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
        if server.poll() is None:
            server.terminate()
            try:
                server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()


if __name__ == "__main__":
    raise SystemExit(main())
