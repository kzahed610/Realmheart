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

## Re-measuring live (when the model is pulled)

1. Run the spotter against ≥5 min of silence and ≥5 min of
   gate-open audio; record helper+server CPU/RSS
   (`/usr/bin/time -v` around `wake_spotter.py`, or `ps` sampling).
2. Update the two numbers above with date + machine, keeping the
   carried-forward provenance honest if any figure is inherited.
