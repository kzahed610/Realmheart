# Proactivity templates

Shipped defaults for the proactivity runtime tree. The installer
copies these into ~/.config/realmheart/proactivity/ on init with
copy-if-absent semantics: existing files are never overwritten, and
runtime edits never come back into this repository. logs/ is not
templated (audit.jsonl is created empty at init). The `pause`
sentinel at the runtime root is likewise runtime-only (absent =
not paused).
