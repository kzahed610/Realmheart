# Companion UI sound effects

Short cues played by the widget (`play_sfx`): `strip.wav` (voice strip
reveals), `wake.wav` (wake word spotted), `surface.wav` (an incoming
reply surfaces). One file per cue; replace a file to change the sound.

Current selection (owner pick 2026-12-29): ONE sound everywhere —
Kenney maximize_008 (Interface Sounds, CC0) installed identically
as all three cue files (strip/wake/surface). By design: no other
SFX. play_sfx dedupe (350ms, same path) collapses simultaneous
wake+strip triggers into a single play.

Licensing: every file here is CC0 1.0 (public domain) — Kenney
Interface Sounds (license.txt inside the pack:
https://creativecommons.org/publicdomain/zero/1.0/). No
attribution required; credited here anyway. (DAEDAL UI Sounds,
also CC0, were auditioned during selection but not kept.) Do NOT add
sounds ripped from films/games ("JARVIS" packs etc.) — copyrighted.
Keep replacements license-clean (original or CC0/public domain,
source noted here when not original). The first placeholders were
original in-project synth tones (since replaced).

Converted to 44.1kHz mono WAV, peak-normalized (~-3dBFS).

Override/iteration:
- `REALMHEART_SFX_DIR=/path/to/dir` — load `<cue>.wav` from there
  instead of this folder (try candidates without touching the repo).
- `REALMHEART_SFX=off` — disable all cues.
Missing file or player = silent no-op.
