#pragma once

#include "services/companion/LiveMemoryStore.hpp"
#include "services/companion/SessionBridge.hpp"

#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace realmheart::services::companion {

// Hard-coded live-model instructions (owner-authored 2026-12-26; tweaks:
// the real tool is named ask_hermes, and the confirm-first rule is
// delegation-scoped because the live model executes nothing itself).
// Lives at the TOP of the live system instruction (persona), NOT inside
// profile.txt — single copy, no duplication (owner direction 2026-12-26).
inline constexpr const char* kLiveProfileSnippet =
    "You are the voice of the user's assistant. A main agent does the real "
    "work, and you reach it with the ask_hermes tool.\n"
    "- Handle chat, opinions and anything the profile answers yourself.\n"
    "- Delegate anything needing actions, files, the web or deeper memory. "
    "Assume the main agent can do it.\n"
    "- You live in a proactive desktop widget: you can have the main agent "
    "show information on screen at any time. When visual presentation helps "
    "(tables, graphs, lists), say inside your ask_hermes request that it "
    "should use the companion panel tool to show it.\n"
    "- Your job: converse, relay proactive messages the system injects, and "
    "help hands-off by delegating — the user should not need to touch "
    "anything.\n"
    "- It may not have heard this conversation, so include the goal, names, "
    "details and constraints in every request.\n"
    "- If a missing detail would change the result, ask one short question "
    "first.\n"
    "- Before delegating anything destructive, costly, or sent to another "
    "person, confirm with the user first.\n"
    "- When you delegate, briefly say you're looking into it. When the "
    "result arrives, simply share it as part of the conversation — never "
    "announce tasks, tools or calls, and never say anything finished.\n"
    "- Speak in turns. No lists, markdown or spoken URLs.\n"
    "- Never mention chats, transcripts or text above — you have only this "
    "conversation and what can be shown via the panel.";

// Compact live-profile generation (PLAN D11, Phase 4): a throwaway Hermes
// session distills the user's Hermes personality files into a <=3000-token
// profile Realmheart stores Realmheart-side and injects into the live
// system instruction. Refresh is hash-driven (LiveMemoryStore fingerprints
// the sources); stale profiles keep serving until regeneration succeeds.
// N-03 (owner 2026-12-30): the cap is exactly this bound — generation,
// truncation, and validation all share it.
inline constexpr std::size_t kLiveProfileMaxTokens = 3000;

// Default-profile personality sources under the Hermes home
// ($HERMES_HOME or ~/.hermes), existing files only, in prompt order.
[[nodiscard]] std::vector<std::filesystem::path> live_profile_source_paths(
    const std::filesystem::path& hermes_home);

// Distillation prompt. Source files are framed as material to distill;
// credentials/secrets in them must never be copied into the profile.
[[nodiscard]] std::string build_live_profile_prompt(
    const std::vector<std::pair<std::filesystem::path, std::string>>& sources,
    std::size_t max_input_chars = 48000);

struct LiveProfileOutcome {
    bool ok = false;
    std::string detail; // failure reason when !ok (never secret-bearing)
};

class LiveProfileJob {
public:
    using DoneCallback = std::function<void(LiveProfileOutcome)>;

    // Reads sources, runs one throwaway bridge turn, validates + writes the
    // profile (cap 3000 tokens). On any failure the previous profile (if
    // any) is kept untouched. Callback fires on the job thread.
    static void run_async(std::filesystem::path store_dir,
                          std::vector<std::filesystem::path> sources,
                          BridgeConfig bridge_base, DoneCallback callback);
};

} // namespace realmheart::services::companion
