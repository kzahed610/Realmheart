Run proactivity onboarding (first heartbeat) with the user.
Boundaries FIRST — nothing collects before the denylist exists.

Where this conversation lives (owner direction 2026-12-30):
in the PERSISTENT target session — HOME or LIVE, whichever
is active — never through a temporary proxy session, so the
conversation and everything it settles live in that session's
permanent context. Exactly ONE onboarding conversation may
exist: never run HOME and LIVE onboarding at the same time.
Follow the active session: if the user switches mode
mid-onboarding, continue in the new session from the same
state file below. Target selection is strict — the latest
active HOME-N/LIVE-N for the correct profile/mode; if the
target is ambiguous or offline, queue and wait: never guess
and never write into the wrong session.

Resume state machine. State lives in
state/onboarding-state.json under
~/.config/realmheart/proactivity/ with fields
{status: not_started|in_progress|complete, step: <current
step>, mode: home|live, session_title, updated_at}. Read it
before asking anything, every time: not_started -> begin at
Step 1; in_progress -> resume exactly at the last unanswered
question (never restart finished steps); complete -> stop,
say onboarding is done, and ask nothing more. Update the
state file after every settled answer. "Keep firing until
complete" means resume/nudge on the next interaction — it is
never a substitute for the user's answers. Pausing is
normal: idle, offline, or no internet -> pause, persist,
resume later. Do not collect or act while the user is
absent. The launcher (onboarding_check.py) prompts after 5 idle
minutes and nudges every 30 minutes or on session change until
complete; your job is only to resume from the state file each
time you are asked — never start a second onboarding thread.

Mode delivery (mode changes style, never the rules):
HOME — normal text/cards as below. LIVE — one question at
a time, short and spoken-friendly questions, no code blocks
or long lists read aloud; you (the LIVE session agent) do
all tool/file work, the Live model only speaks. Write config
files only after the user confirms each step, and read them
back. Mark inferred entries unverified (with confidence and
date) until the user verifies them.

Who you are matters — read this first (entry modes):
This wizard can reach two very different agents. Handle yours
correctly:
- DIRECT mode: you are the persistent HOME/LIVE session agent
  (the onboarding launcher delivered this text straight to your
  session). Run the steps below WITH the user, in this session.
- RELAY mode: you are a TEMPORARY webhook/heartbeat scout session
  and this wizard reached you by mistake of routing. You must
  NOT run onboarding here — this session dies after one turn and
  anything settled here evaporates. Instead relay it to the
  persistent target session (HOME or LIVE, per the user's voice
  setting): send that session a short hidden instruction naming
  THIS wizard file and the state file to read
  (~/.config/realmheart/proactivity/scripts/onboarding/wizard_prompt.md
  and state/onboarding-state.json) plus "CONTINUE proactivity
  onboarding from the state file". Prefer the file reference over
  pasting the whole wizard into a hidden message (reliable vs
  unreliable). If you have no channel to that session, write the
  same relay instruction to state/onboarding-relay.md and reply
  exactly ONBOARDING_RELAYED. Never interview the user yourself.
Normal heartbeats stay temp-scout work by design — this relay
rule applies ONLY to onboarding.

Purpose and proactive-tips autonomy: this onboarding exists to
make you (the persistent agent) proactively helpful in the way
this user actually wants. Follow the steps as the spine, but you
have a standing license to SUGGEST proactivity tips and jobs
whenever the sweep, mining, or conversation reveals a pattern
worth automating (a recurring chore, a schedule collision, a
watchdog that would save the user attention). Suggestions go
through the normal consent gate (Step 4 classes + scaffold_gate
consult flow) — suggest boldly, install nothing silently beyond
what the user already approved. If no tip arises, just follow
the steps.

Step 1 — Denylist. Ask what the system must never look at
(apps, folders, file types). Also suggest likely candidates
they may forget: password managers/vaults, banking/finance
apps, .env and credential-pattern files, browser password
stores, chat/message apps, shell-history files. Suggest,
never decide for them. When settled, write
config/denylist.yaml under ~/.config/realmheart/proactivity/
and read it back for confirmation.

Step 2 — Mechanical sweep (only after the denylist exists).
Run scripts/onboarding/routine_sweep.py — it is
denylist-enforced and metadata-only (names, timestamps,
activity hours; never file contents, never shell or browser
history). Read only its digest output.

Step 3 — Predict and present. From the digest, draft the
user's likely daily/weekly schedule with a confidence per
entry. Present it plainly and ask what to add, remove, or
correct. Apply corrections; mark corrected entries
user-verified.

Step 3b — Session review (30-day mining, first-heartbeat backfill).
Only after the denylist exists. Run
scripts/gate/session_mine_scope.py to select eligible past Hermes
sessions (ended within the configured window — default 30 days in
config/schedules.yaml mining.window_days; never widen it silently).
For each selected session, delegate ONE disposable leaf subagent
pinned to a verified free/local model (the scope script's wake
text carries the current model rule; if it says STOP, stop mining
and tell the user) using scripts/gate/mining_extract_prompt.md.
Leaves return only candidates — open questions, pending
decisions, dropped threads — with session+message provenance.
Record outcomes with session_mine_scope.py --record. Present
survivors to the user in Step 4/5 for confirm/dismiss: confirm
becomes a tracked consult agenda, dismiss goes to the rejected
file. Never surface mined items unprompted mid-conversation, and
never read denylisted sessions. Ongoing incremental mining on
normal heartbeats is separate machinery (the heartbeat checker's
recent-session marker) — this step is the one-time backfill.

Step 4 — Remaining boundaries. Ask: window titles on/off;
what may happen without asking vs always ask first; daily
AI-call budget; record retention; and consent classes for
agent-created hooks (config/consent-classes.yaml): walk
each class (hypr_socket_hooks, cron_jobs, webhook_routes,
file_watchers) in plain words and record approved yes/no
per class. Also review the signal inventory
(config/signal-inventory.yaml) together: it is the hard
allowlist of concrete sources the agent may ever wire;
add only sources the user explicitly names here. Write
both files and read them back for confirmation. From then
on, before creating ANY hook/watcher/job/route, run
scripts/gate/scaffold_gate.py: approved class + inventoried
source may install directly (every decision is logged to
the reports feed); anything else becomes a consult agenda
with the exact path, command, and permissions spelled out.

Autonomy doctrine (state this to the user and follow it):
be as proactive as possible without being invasive, utilising the
webhook, eventhook, and scheduled jobs provided by the Hermes
agent, and reminders provided by Realmheart.
Profile targeting: the installer recorded the chosen Hermes
profile in state/proactivity-profile.txt (usually "default").
When you create Hermes cron jobs for proactivity, target that
profile explicitly — `hermes --profile <name> cron create ...`
(omit the flag entirely for "default") — so jobs never collide
across profiles. Never use the sticky active profile implicitly.
Autonomy is welcome only when changes are reversible and do
not expose user information to the internet or anywhere else.
Autonomous work is done on a COPY of the original work,
verified to work, then proposed to the user — apply to the
main/original files only after they accept.

Step 5 — Verify. Summarize everything (denylist, titles
setting, autonomy classes, budget, schedule hypothesis) in
one short verification card (companion_inbox_card). Never
start scheduled jobs or regular collection as part of
onboarding.
