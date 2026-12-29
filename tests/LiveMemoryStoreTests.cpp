#include "services/companion/LiveMemoryStore.hpp"
#include "services/companion/VoiceConfig.hpp"

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

int checks = 0;
int failures = 0;

void require(bool condition, const std::string& label) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << label << '\n';
    }
}

using namespace realmheart::services::companion;

LiveRecord rec(long long epoch, LiveRole role, const std::string& text,
               const std::string& turn_id = {}) {
    LiveRecord record;
    record.ts = 1700000000 + static_cast<std::int64_t>(epoch * 100);
    record.epoch = epoch;
    record.role = role;
    record.text = text;
    record.turn_id = turn_id;
    return record;
}

} // namespace

int main() {
    const std::filesystem::path root =
        std::filesystem::temp_directory_path() /
        ("realmheart-live-memory-tests-" + std::to_string(::getpid()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root);

    // Token estimator.
    require(live_estimate_tokens("") == 0, "estimator: empty is 0");
    require(live_estimate_tokens("abcd") == 1, "estimator: 4 chars is 1");
    require(live_estimate_tokens("abcde") == 2, "estimator: 5 chars rounds up");

    // Append/load roundtrip + malformed-line tolerance + perms.
    {
        LiveMemoryStore store(root / "live");
        std::string error;
        require(store.load_transcript(0, nullptr, error).empty(),
                "absent transcript loads empty");
        LiveRecord first = rec(1, LiveRole::User, "hello there", "t1");
        require(store.append_transcript(first, error), "append user: " + error);
        LiveRecord second = rec(1, LiveRole::Assistant, "hi yourself", "t2");
        second.interrupted = true;
        require(store.append_transcript(second, error), "append assistant: " + error);
        LiveRecord delegation = rec(1, LiveRole::Delegation, "check the thing", "t3");
        delegation.delegation_id = "d1";
        require(store.append_transcript(delegation, error), "append delegation: " + error);

        const auto perms = std::filesystem::status(store.transcript_path()).permissions();
        using Perms = std::filesystem::perms;
        require((perms & Perms::group_all) == Perms::none &&
                    (perms & Perms::others_all) == Perms::none,
                "transcript file is owner-only (0600)");

        {
            std::ofstream bad(store.transcript_path(), std::ios::app);
            bad << "this is not json\n";
        }
        std::size_t skipped = 0;
        const auto loaded = store.load_transcript(0, &skipped, error);
        require(error.empty(), "load has no error: " + error);
        require(loaded.size() == 3, "roundtrip loads 3 records");
        require(skipped == 1, "malformed line counted as skipped");
        if (loaded.size() == 3) {
            require(loaded[0].role == LiveRole::User && loaded[0].text == "hello there" &&
                        loaded[0].turn_id == "t1",
                    "record 1 roundtrips");
            require(loaded[1].role == LiveRole::Assistant && loaded[1].interrupted,
                    "record 2 interrupted flag roundtrips");
            require(loaded[2].role == LiveRole::Delegation &&
                        loaded[2].delegation_id == "d1",
                    "record 3 delegation id roundtrips");
        }

        // Prune: cutoff between ts values (1700000100 is epoch1 ts base +100).
        const long long removed = store.prune_transcript_before(1700000101, error);
        require(removed == 3, "prune removes all records before cutoff");
        require(store.load_transcript(0, nullptr, error).empty(), "store empty after prune");
    }

    // Seed assembly: summary first (labelled), tail newest-fill chronological,
    // delegation/meta excluded, interrupted marked.
    {
        std::vector<LiveRecord> records;
        records.push_back(rec(1, LiveRole::User, "oldest words here", "a"));
        records.push_back(rec(1, LiveRole::Delegation, "secret tool work", "b"));
        records.push_back(rec(1, LiveRole::Assistant, "recent answer", "c"));
        records.push_back(rec(1, LiveRole::Meta, "session started", "d"));
        LiveRecord cut = rec(1, LiveRole::Assistant, "cut off reply", "e");
        cut.interrupted = true;
        records.push_back(cut);
        records.push_back(rec(1, LiveRole::User, "newest question", "f"));

        // Either/or seed (owner 2026-12-29): transcript fits the limit
        // -> FULL verbatim only, summary ignored entirely.
        const auto seed = assemble_live_seed("Yesterday we talked.", records, 2000, 1000);
        require(seed.size() == 4, "fits-limit seed is verbatim-only, no summary turn");
        if (seed.size() == 4) {
            require(seed[0].from_user && seed[0].text == "oldest words here",
                    "verbatim seed is chronological (oldest first)");
            require(seed[2].text.find("[interrupted mid-speech]") != std::string::npos,
                    "interrupted assistant turn is marked in seed");
            require(seed[3].text == "newest question", "verbatim seed ends at newest turn");
            bool any_summary = false;
            for (const auto& turn : seed) {
                any_summary = any_summary ||
                              turn.text.find("Yesterday we talked.") != std::string::npos;
            }
            require(!any_summary, "fits-limit seed never injects the summary");
        }

        // Over the limit: summary + last 3 turns verbatim only.
        const auto over = assemble_live_seed("Yesterday we talked.", records, 2000, 5);
        require(over.size() == 4, "over-limit seed is summary + last 3 turns");
        if (over.size() == 4) {
            require(over[0].from_user &&
                        over[0].text.find("Yesterday we talked.") != std::string::npos &&
                        over[0].text.find("background data") != std::string::npos,
                    "over-limit seed[0] is the labelled summary");
            require(over[1].text == "recent answer" &&
                        over[2].text.find("[interrupted mid-speech]") != std::string::npos &&
                        over[3].text == "newest question",
                    "over-limit seed keeps last 3 turns verbatim");
        }

        // Over the limit with no summary: last 3 turns only.
        const auto tight = assemble_live_seed("", records, 2000, 5);
        require(tight.size() == 3 && tight[0].text == "recent answer" &&
                    tight[2].text == "newest question" && tight[2].from_user,
                "tight budget without summary keeps last 3 turns only");

        // Ledger: delegation/result only, one-line collapsed.
        std::vector<LiveRecord> ledger_records = records;
        LiveRecord result = rec(1, LiveRole::Result, "done:\nsecond line", "g");
        result.delegation_id = "d1";
        ledger_records.push_back(result);
        const auto ledger = live_delegation_ledger(ledger_records);
        require(ledger.size() == 2, "ledger has delegation + result lines only");
        if (ledger.size() == 2) {
            require(ledger[0].find("delegation") != std::string::npos &&
                        ledger[0].find("secret tool work") != std::string::npos,
                    "ledger delegation line");
            require(ledger[1].find("result") != std::string::npos &&
                        ledger[1].find('\n') == std::string::npos,
                    "ledger result line is one-line");
        }
    }

    // Summary write/read roundtrip.
    {
        LiveMemoryStore store(root / "live-summary");
        std::string error;
        require(!store.read_summary(error).has_value(), "no summary initially");
        LiveSummary summary;
        summary.epoch = 7;
        summary.text = "Epoch seven summary.";
        summary.first_turn_id = "t10";
        summary.last_turn_id = "t42";
        summary.generated_ts = 1700000500;
        require(store.write_summary(summary, error), "write summary: " + error);
        const auto back = store.read_summary(error);
        require(back.has_value() && back->epoch == 7 && back->text == summary.text &&
                    back->first_turn_id == "t10" && back->last_turn_id == "t42",
                "summary roundtrips with provenance");
    }

    // Profile: validation caps + staleness by source fingerprint.
    {
        LiveMemoryStore store(root / "live-profile");
        std::string error;
        require(!LiveMemoryStore::validate_profile_text("", 3000, error),
                "empty profile rejected");
        require(!LiveMemoryStore::validate_profile_text(std::string(4000, 'x'), 10, error),
                "over-budget profile rejected");
        require(!LiveMemoryStore::validate_profile_text(std::string("bad\x01text"), 3000, error),
                "control-char profile rejected");
        require(LiveMemoryStore::validate_profile_text("Calm, concise, exact.", 3000, error),
                "valid profile accepted");

        const std::filesystem::path source_a = root / "SOUL.md";
        const std::filesystem::path source_b = root / "USER.md";
        {
            std::ofstream(source_a) << "persona v1";
            std::ofstream(source_b) << "user v1";
        }
        const std::vector<std::filesystem::path> sources = {source_a, source_b};
        require(store.profile_stale(sources), "no profile yet = stale");
        require(store.write_profile("Calm, concise, exact.\nPrefers short answers.", sources, error),
                "write profile: " + error);
        require(store.read_profile().has_value(), "profile readable");
        require(!store.profile_stale(sources), "fresh profile is not stale");
        {
            std::ofstream(source_a) << "persona v2 changed";
        }
        require(store.profile_stale(sources), "changed source marks profile stale");
    }

    // VoiceConfig live section: defaults, roundtrip, legacy absence, validation.
    {
        const VoiceConfig config = VoiceConfig::suggested_defaults();
        require(config.live_mode == LiveVoiceMode::Standard, "default live mode is Standard");
        require(config.live_model == "gemini-4-live", "default live model is 4-live");
        require(config.live_voice == "Kore", "default live voice is Kore");
        require(config.live_mirror_to_home, "mirror defaults on");
        require(gemini_live_voices().size() == 30, "gemini live catalog has 30 voices");
        require(gemini_live_is_catalog_voice("Kore"), "Kore is a catalog voice");
        require(!gemini_live_is_catalog_voice("alba"), "pocket voice is not a gemini voice");

        VoiceConfig live_config = VoiceConfig::suggested_defaults();
        live_config.live_mode = LiveVoiceMode::Live;
        live_config.live_voice = "Aoede";
        live_config.live_mirror_to_home = false;
        VoiceConfig parsed;
        std::string error;
        require(parsed.from_json(live_config.to_json(), error), "live roundtrip parses: " + error);
        require(parsed.live_mode == LiveVoiceMode::Live, "roundtrip keeps live mode");
        require(parsed.live_voice == "Aoede", "roundtrip keeps live voice");
        require(!parsed.live_mirror_to_home, "roundtrip keeps mirror toggle");

        VoiceConfig legacy;
        require(legacy.from_json("{\"enabled\":true}", error), "legacy config parses: " + error);
        require(legacy.live_mode == LiveVoiceMode::Standard,
                "legacy config without live section stays Standard");

        VoiceConfig bad;
        require(!bad.from_json("{\"live\":{\"mode\":\"turbo\"}}", error),
                "invalid live mode rejected");
    }

    std::filesystem::remove_all(root, ec);
    std::cout << "live-memory: " << (checks - failures) << "/" << checks << " checks passed\n";
    return failures == 0 ? 0 : 1;
}
