# Proactivity preferences (§21B)

Live preference log. One JSON object per bullet line. Fields: ts,
run_id, agenda_id, action_class, user_response, inferred, confidence,
source, provenance. Mined priors are low-confidence seeds only; live
reactions recorded here override them.

Dormant until the first live heartbeat — nothing schedules writes to
this file. It grows only from explicit user never-again taps
(agenda.py reject promotion) and a live heartbeat agent recording a
reaction via scripts/gate/preferences.py append.

<!-- entries appended below -->
