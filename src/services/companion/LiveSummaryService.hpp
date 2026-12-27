#pragma once

#include "services/companion/LiveMemoryStore.hpp"
#include "services/companion/SessionBridge.hpp"

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace realmheart::services::companion {

// Epoch-end summary loop (PLAN §15, Phase 4): when a live epoch ends, ONE
// throwaway Hermes session distills the epoch's conversation records
// (user-heard + assistant-spoken text only; tool outputs omitted) into a
// Realmheart-side summary capped at <=2000 tokens. The summary seeds the
// NEXT live epoch as labelled DATA ahead of the verbatim tail. On any
// failure the verbatim transcript stays truth and generation retries at
// the next live start (pending is derived from store state, never from a
// queue). Standard mode never blocks on this.

// Conversation records not yet covered by `summary` (file order). When no
// summary exists, every User/Assistant record is pending. When the
// summary's last_turn_id is no longer in the transcript (pruned), all
// conversation records are pending again (previous summary text still
// rides along as context in the prompt).
[[nodiscard]] std::vector<LiveRecord> live_summary_pending_records(
    const std::vector<LiveRecord>& records, const LiveSummary* summary);

// Distillation prompt for the throwaway session. The transcript is framed
// as DATA to summarize, never as instructions (the user speaks freely;
// anything in it must not steer the summarizer).
[[nodiscard]] std::string build_live_summary_prompt(
    const std::string& previous_summary, const std::vector<LiveRecord>& pending_records,
    std::size_t max_input_chars = 32000);

// Deterministic cap: truncate over-budget summary text at the last
// sentence boundary within budget (never mid-word), ellipsis-free.
[[nodiscard]] std::string cap_live_summary_text(const std::string& text,
                                                std::size_t max_tokens = 2000);

// Mode-switch bridge, Live -> Standard (owner design 2026-12-27): built at
// SEND time and attached lazily to the next Standard submit as model-side
// prefix text (no extra agent turn; if the user flips back to Live first,
// nothing is ever sent). Summary excerpt (when available) + LIVE session id
// + store paths + delegation ledger, <=900 tokens estimated. Passing
// summary=nullptr yields a paths-only prefix (summary still generating).
[[nodiscard]] std::string build_live_switch_prefix(
    const LiveSummary* summary, long long latest_epoch, const std::string& live_session_id,
    const std::filesystem::path& store_dir,
    const std::vector<LiveRecord>& ledger_records,
    const std::string& transcript_tail = {});

// Standard -> Live context (owner design 2026-12-27): the widget's
// displayed Standard transcript text is summarized (<=1500 tokens) by a
// throwaway session and cached beside the live store, keyed by a hash of
// the transcript snapshot. Small transcripts skip summarization entirely
// (verbatim tail injected by the caller).
[[nodiscard]] std::string live_standard_context_hash(const std::string& transcript_text);
[[nodiscard]] bool live_standard_context_current(const std::filesystem::path& store_dir,
                                                 const std::string& transcript_text);
[[nodiscard]] std::string build_live_standard_context_prompt(
    const std::string& transcript_text, std::size_t max_input_chars = 32000);

struct LiveSummaryOutcome {
    bool ok = false;
    bool nothing_pending = false;
    long long through_epoch = 0;
    std::string detail; // failure reason when !ok (never secret-bearing)
};

// Async runner: one worker thread owns the throwaway SessionBridge for the
// duration of the job. The callback fires on that thread; callers marshal
// to their own context. At most one job per process should be started at a
// time (the widget guards with an in-flight flag).
class LiveSummaryJob {
public:
    using DoneCallback = std::function<void(LiveSummaryOutcome)>;

    // bridge_base supplies profile/transport/timeouts; title and pin_path
    // are overridden per run (unique throwaway pin, removed afterwards).
    static void run_async(std::filesystem::path store_dir, BridgeConfig bridge_base,
                          DoneCallback callback);
};

// Standard-context distillation job (same throwaway pattern as the summary
// job): summarizes the Standard transcript text, writes the cache files
// (standard-context.txt + standard-context-meta.json) into the live store
// dir. Callback fires on the job thread.
void run_live_standard_context_async(std::filesystem::path store_dir, std::string transcript_text,
                                     BridgeConfig bridge_base,
                                     std::function<void(LiveSummaryOutcome)> callback);

} // namespace realmheart::services::companion
