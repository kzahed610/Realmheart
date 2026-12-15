Run proactivity onboarding (first heartbeat) with the user.
Boundaries FIRST — nothing collects before the denylist exists.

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
