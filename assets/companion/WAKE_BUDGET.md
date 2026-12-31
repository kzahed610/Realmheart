# Wake-spotter budget record (M-14)

Companion Architecture §10 budgets the always-on wake spotter at
"≪1% CPU idle". This file records what is measured, what is
carried forward, and the accepted deviation — so the budget claim
is never again an unmeasured assertion.

## Mechanism (2026-12-12)

`assets/companion/wake_spotter.py` slides a 2.5 s window at a 1 s
hop and transcribes each window with the local parakeet-server.
An RMS energy gate (`ENERGY_RMS_FLOOR = 0.004`, normalized) sits in
front of transcribe: silence-level windows never reach the server.

## Measured on this machine (2026-12-12, i5-11300H)

- **Gate-closed cost (silence):** RMS pass over one 2.5 s window
  (40,000 samples) = **1.88 ms** mean over 200 runs → at 1 hop/s
  ≈ **0.19% of one core**. Unit-verified in
  `tests/test_wake_spotter.py` (silence closed; −30 dBFS quiet
  speech open; −56 dBFS faint closed).
- **Gate-open cost (carried forward, NOT re-measured):** ~0.2 s
  transcribe per 1 s hop ≈ **20% of one core** — the 2026-12-09
  design-note measurement recorded in `wake_spotter.py`'s header.
  Not re-measured on 2026-12-12 because the GGUF model is absent
  from this disk (`voice-models/stt/` holds only the runtime); no
  download was taken for the measurement.

## Accepted deviation (explicit)

- The §10 "≪1% idle" target is met **only** for gate-closed
  silence, excluding the resident parakeet-server process itself
  (model RSS + idle loop, unmeasured here).
- Under continuous gate-open audio (speech, TV, fan noise above
  the floor) duty returns to ~20% of one core plus the resident
  server. This trade is accepted: the sherpa KWS alternative was
  rejected on recall (2026-12-09: ≤1 of 3–4 utterances at any
  threshold), and reliable recall outranks the idle budget.
- Recall risk of the gate: utterances below RMS 0.004 (whispers
  at distance) are skipped without transcription. The floor is a
  single named constant; raise recall by lowering it at the cost
  of more gate-open (transcribe) duty in noisy rooms.

## Update 2026-12-30 — KWS spike + hybrid spotter (owner direction)

Owner ordered the Parakeet-as-wake-word design replaced: scout
dedicated KWS models, benchmark RAM/CPU/accuracy/speed, pick the
best. Measured on i5-11300H with sherpa-onnx 2.0.4 (venv), streaming
0.1 s chunks over 42 clips (16 PocketTTS natural-voice positives,
8 espeak positives, 16 PocketTTS negatives, silence + noise):

| Config | Positives | False pos. | RTF (realtime CPU) | Load |
|---|---|---|---|---|
| gigaspeech zipformer float, score 2.0 | 19/24 (pocket 16/16, espeak 3/8) | 0/18 | 0.043 | 1.1 s |
| gigaspeech zipformer int8, score 2.0 | 19/24 (identical) | 0/18 | 0.041 | 1.5 s |
| wenet12 / wenet99 float+int8 (all scores) | 0/24 | 0/18 | ~0.046 | ~1.1–1.4 s |

- **Chosen: gigaspeech int8** (identical accuracy, ~5 MB vs ~14 MB
  encoder set). RTF 0.041 ≈ **4.1% of one core in realtime**;
  whole-helper RSS ≈ 110 MB (python + sherpa + model, bench process).
  Detection lands within ~0.3 s after phrase end (0.1 s chunking +
  trailing blanks).
- WenetSpeech models never fired on English phrases (Chinese-trained
  tokenisation) — eliminated.
- Caveat carried forward honestly: the 2026-12-09 owner-voice test
  caught only 1/3–4 utterances with this model family. Synthetic
  natural voices now score 16/16, but **the owner's own voice is the
  deciding manual test** (postponed; see hybrid hedge below).

Hybrid contract now shipped in `wake_spotter.py` (`--kws-model-dir`):
KWS streams everything; hits are **confirmed** by the Parakeet window
matcher before WAKE; Parakeet fallback windows run every
`--kws-fallback-stride` hops (default 4, 0 disables) as a recall
hedge. No KWS model/runtime → exact pre-KWS behavior. Models live in
`voice-models/wake/sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01/`
(spike downloads also kept under `models/wake/_spike/`); the sherpa
python runtime comes from `voice-models/wake/venv` (provision with
`REALMHEART_KWS_VENV=1 realmheart --voice-setup wake`) or any python
with `sherpa_onnx` importable. Expected steady-state cost with KWS
healthy: ~4% core streaming + confirm transcriptions on hits only
(fallback stride adds ≤ ~5% during continuous gate-open speech) —
vs ~20% core before, at the cost of the still-unproven owner-voice
recall that the fallback stride hedges.

## Re-measuring live (when the model is pulled)

1. Run the spotter against ≥5 min of silence and ≥5 min of
   gate-open audio; record helper+server CPU/RSS
   (`/usr/bin/time -v` around `wake_spotter.py`, or `ps` sampling).
2. Update the two numbers above with date + machine, keeping the
   carried-forward provenance honest if any figure is inherited.

## Update 2026-12-31 — lightweight candidate spike (owner: 110 MB too much)

Benchmarked in separate processes (venv /tmp/opencode/kws2-venv;
jarvis-phrase models on 12 jarvis positives / 36 negatives+other):

| Engine | Accuracy (jarvis) | RTF | RSS (whole process) | Model files | Custom phrase? |
|---|---|---|---|---|---|
| wakewordlab hey_jarvis (VAD off) | 6/12, 0 FP | 0.042 | 153 MB (torch via Silero import) | 0.27 MB | commercial .wkw licensing; public models non-commercial only |
| openWakeWord hey_jarvis | 12/12, 0 FP | 0.093 | 291 MB (torch import) | 10.6 MB pipeline | trainable (embedding classifier; notebook/tooling) |
| microWakeWord hey_jarvis.tflite | n/a (ESPHome microfrontend not replicated) | invoke 0.015 ms/frame | 44 MB | 0.115 MB | via training platform/Colab pipeline |
| Porcupine | not run: access_key required | — | 50 MB import-only | ~few MB lib | console-trained, key-gated |

Notes: sherpa gigaspeech (chosen 2026-12-30) remains integrated;
owner deliberates the swap after review. wakewordlab's pip sdist and
git build are currently broken (missing key.c); the pure-python
fallback loader worked from a git clone. openWakeWord's 291 MB is
dominated by its torch import — an onnxruntime-only inference path
(mel+embedding+head sessions, skipping the Model torch surface)
should land far lower but is unmeasured. microWakeWord is by far the
lightest runtime if its feature pipeline is replicated.

## Update 2026-12-31 — Hermes' own engines, measured

Hermes (`speech/wake_word/engines.py`) ships three engines: pyopen-wakeword
(bundled custom `hey_hermes.tflite`, 206 KB, trained via the openWakeWord
pipeline on synthetic TTS; Apache-2.0 fork), sherpa-onnx gigaspeech KWS
(same tarball as above), and Porcupine. Provider preference order is
openwakeword → sherpa → porcupine. The owner's live Hermes config selects
**sherpa** explicitly (phrase "hey assistant", sensitivity 0.45 → threshold
0.23, currently `enabled: false`).

Measured with Hermes' own engine logic (pyopen: threshold 0.6,
confirmation 3 frames; sherpa: float files, threshold 0.23, assistant only),
same 42-clip set, separate processes:

| Engine | Phrase | Positives | False pos. | RTF | RSS (whole process) | Load |
|---|---|---|---|---|---|---|
| Hermes pyopen-wakeword bundled | hey hermes | 8/12 (pocket 8/8, espeak 0/4) | 0/25 | 0.29* | **42.5 MB** | ~0.01 s |
| Hermes sherpa as configured | hey assistant | 9/12 | 0/25 | 0.045 | 81.5 MB | 1.3 s |
| Sherpa gigaspeech int8 (ours, both phrases, score 2.0) | hey hermes+assistant | 19/24 (pocket 16/16) | 0/18 | 0.041 | ~110 MB | 1.5 s |

*pyopen RTF includes per-clip resets + harness file IO; the tflite
inference itself is the tiny part. Espeak's robotic voice is
out-of-distribution for every engine tested (0-3/8 everywhere) and is
not representative of the owner's voice; natural PocketTTS voices are
the meaningful rows.

Takeaway for deliberation: the bundled Hermes model is the lightest
complete runtime measured (42 MB total, no torch, Apache-2.0, exact
"Hey Hermes" phrase, zero training) — at some realtime-CPU cost in
this harness. Sherpa remains the open-vocabulary option (any phrase,
incl. the owner's current "Hey Assistant").

## Update 2026-12-31 — detection latency (phrase-end → fire)

Timed clips (1.0 s silence pad + trimmed bare phrase + silence to 6 s;
latency = engine fire time − phrase end time, audio timeline):

| Engine | Detected | Median latency | Range |
|---|---|---|---|
| Sherpa gigaspeech int8 (score 2.0) | 5/6 | **+0.52 s after phrase end** | +0.35…+0.57 s |
| wakewordlab hey_jarvis (VAD off) | 3/3 | **−0.10 s** (fires as phrase completes) | −0.16…−0.05 s |
| openWakeWord hey_jarvis (thr 0.5) | 3/3 | **−0.04 s** | −1.62…+0.03 s (embedding classifier can fire mid-phrase) |

Sherpa's lag is its trailing-blank endpointing; the classifiers score
partial windows and can fire at/before phrase end. "Load" in all
tables is one-time model load at spotter start; the engine stays
resident and streaming for as long as spotting is active.

## Update 2026-12-31 (later) — sherpa vs Hermes bundled, both phrases

Correction to the owner's assumption: Hermes' bundled `hey_hermes` model is
**TFLite** (pyopen-wakeword), not ONNX. Hermes' ONNX engine *is* the sherpa
gigaspeech model (float files, threshold 0.23 from sensitivity 0.45).
Head-to-head on the shared clip set (separate processes; bare-interpreter
RSS baseline 16.9 MB):

| Engine | Hey Hermes | Hey Assistant | Negatives | Load | RSS | RTF | Latency after phrase end |
|---|---|---|---|---|---|---|---|
| Sherpa int8 score2.0 thr0.25 (ours) | 8/12 (pocket 8/8) | 11/12 (pocket 8/8) | 0/26 | 1.55 s | 76.1 MB | 0.041 | hermes +0.53 s, assistant +0.44 s |
| Sherpa float score1.0 thr0.23 (Hermes-style) | 8/12 (pocket 8/8) | 9/12 (pocket 8/8) | 0/26 | 1.23 s | 83.5 MB | 0.044 | identical frames to int8 |
| Hermes bundled hey_hermes.tflite (pyopen thr0.6 confirm3) | 8/12 (pocket 8/8) | 0/12 by design (fixed phrase) | 0/26 | ~0.0 s | **42.8 MB** | 0.30 (harness incl. resets/IO) | hermes +0.34 s |

Model files: sherpa int8 set 5.25 MB, float set 13.88 MB, bundled tflite
0.21 MB (+ pyopen's bundled feature models in-wheel). Natural-voice
accuracy is identical where phrases overlap; sherpa latency is endpointing
lag (~0.5 s), pyopen fires ~0.34 s after phrase end in this harness.
