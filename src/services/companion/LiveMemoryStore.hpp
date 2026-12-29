#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace realmheart::services::companion {

// Live-mode memory stores (PLAN-2026-12-25-live-duplex §6/§15): everything the
// live conversation remembers lives Realmheart-side, STRICTLY partitioned from
// the Standard (STT/TTS) pipeline — Standard turns never write here, and live
// seeding never reads HOME history. The single one-way bridge to HOME is the
// epoch-end pointer note built elsewhere from these records.
//
// Layout under the store dir (companion state dir / "live"):
//   transcript.jsonl   append-only conversation/delegation records (0600)
//   summary.txt        latest epoch summary (<=2000 tok, human-readable)
//   summary-meta.json  epoch + provenance turn range
//   profile.txt        compact personality profile (<=3000 tok)
//   profile-meta.json  source-file fingerprints for staleness checks

// Rough token estimator shared by every live budget decision (seed fill,
// summary/profile caps). Deliberately simple and consistent: ~4 chars/token.
// It is a budgeting heuristic, not a tokenizer — callers must not treat the
// result as exact.
[[nodiscard]] std::size_t live_estimate_tokens(std::string_view text);

enum class LiveRole { User, Assistant, Delegation, Result, Meta };

[[nodiscard]] const char* live_role_name(LiveRole role);
[[nodiscard]] bool parse_live_role(const std::string& text, LiveRole& out);

struct LiveRecord {
    std::int64_t ts = 0;          // unix seconds (0 = caller stamps)
    long long epoch = 0;          // Realmheart live epoch (wake..mute)
    std::string turn_id;          // stable per-turn id (dedupe/backfill key)
    LiveRole role = LiveRole::User;
    std::string text;
    bool interrupted = false;     // assistant speech cut off mid-turn
    std::string delegation_id;    // links Delegation/Result record pairs
    std::string live_session;     // Realmheart live-session uuid (diagnostics)
};

// One seed turn for a fresh live session (clientContent seeding).
struct LiveSeedTurn {
    bool from_user = true;
    std::string text;
};

struct LiveSummary {
    long long epoch = 0;
    std::string text;
    std::string first_turn_id;
    std::string last_turn_id;
    std::int64_t generated_ts = 0;
};

// Full-transcription seed limit (owner 2026-12-29): at or under this
// token estimate the seed is the ENTIRE verbatim conversation and no
// summary is generated or injected; over it, the local summary carries
// the context. Shared by seed assembly and the summary-job gate.
inline constexpr std::size_t kLiveTranscriptSeedLimitTokens = 10000;

// Assemble the seed for a new live epoch, either/or (owner 2026-12-29):
// transcript fits the limit -> full verbatim conversation only (any
// summary ignored); over the limit -> labelled summary DATA (never
// folded into the system instruction) + the last 3 conversation turns
// verbatim. Delegation/Result/Meta records are excluded here (they
// travel as ledger lines instead). Budgets in live_estimate_tokens.
[[nodiscard]] std::vector<LiveSeedTurn> assemble_live_seed(
    const std::string& summary_text, const std::vector<LiveRecord>& records,
    std::size_t summary_max_tokens, std::size_t tail_budget_tokens);

// Deterministic one-line ledger entries for delegation records (used in the
// HOME pointer-note appendix). Template-generated; no LLM prose involved.
[[nodiscard]] std::vector<std::string> live_delegation_ledger(
    const std::vector<LiveRecord>& records);

class LiveMemoryStore {
public:
    explicit LiveMemoryStore(std::filesystem::path dir);

    [[nodiscard]] const std::filesystem::path& dir() const { return dir_; }
    [[nodiscard]] std::filesystem::path transcript_path() const;
    [[nodiscard]] std::filesystem::path summary_path() const;
    [[nodiscard]] std::filesystem::path profile_path() const;

    // Append one record as a JSON line (0600, dir 0700). Never logs content.
    bool append_transcript(const LiveRecord& record, std::string& error);
    // Load records in file order. Malformed lines are skipped (counted in
    // skipped_out when non-null). max_records==0 loads everything.
    [[nodiscard]] std::vector<LiveRecord> load_transcript(
        std::size_t max_records, std::size_t* skipped_out, std::string& error) const;
    // Retention: drop records older than cutoff_ts; returns removed count (-1 on error).
    [[nodiscard]] long long prune_transcript_before(std::int64_t cutoff_ts, std::string& error);

    bool write_summary(const LiveSummary& summary, std::string& error);
    [[nodiscard]] std::optional<LiveSummary> read_summary(std::string& error) const;

    // Profile: validate caps, then atomic write + source fingerprints.
    [[nodiscard]] static bool validate_profile_text(const std::string& text,
                                                    std::size_t max_tokens,
                                                    std::string& error);
    bool write_profile(const std::string& text,
                       const std::vector<std::filesystem::path>& sources,
                       std::string& error);
    [[nodiscard]] std::optional<std::string> read_profile() const;
    // True when no profile/meta exists or any source file's fingerprint changed.
    [[nodiscard]] bool profile_stale(const std::vector<std::filesystem::path>& sources) const;

private:
    bool ensure_dir(std::string& error) const;
    std::filesystem::path dir_;
};

} // namespace realmheart::services::companion
