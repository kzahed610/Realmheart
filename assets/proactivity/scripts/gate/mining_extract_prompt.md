You are mining ONE past Hermes session for forgotten threads.
Session: {session_id} ({message_count} messages).
Read it (sample start/middle/end if huge; note coverage).
Return ONLY JSON: a list of ≤5 candidates, each
{"type": "open_question|pending_decision|dropped_thread",
 "title": "<=80 chars", "why": "one line",
 "message_ref": "message id or timestamp"}.
A thread resolved within the session is NOT a candidate.
Never quote secrets, keys, or passwords — write [redacted].
No summaries, no prose outside the JSON.
