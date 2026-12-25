#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace realmheart::services::companion {

enum class ReflexAction {
    None,
    Mute,
    Wait,
    NewSession,
};

// User-configurable spoken-command phrases (Settings → Spoken
// commands). Empty new_session_phrase means the canonical forms only.
struct ReflexPhrases {
    std::string mute = "mute";
    std::string wait = "wait";
    std::string new_session;
};

// Exact-command matcher for voice reflex actions (Architecture §7.3).
//
// Matching is whole-utterance after normalization (trim, collapse internal
// whitespace, ASCII lowercase, strip one trailing sentence punctuation mark):
// a sentence merely containing the word "mute" never triggers. An optional
// leading wake phrase ("hey hermes" by default) is stripped before
// comparison, so both "make a new session" and
// "hey hermes, make a new session" match — for every reflex phrase.
class ReflexMatcher {
public:
    explicit ReflexMatcher(std::string wake_phrase = "hey hermes",
                           ReflexPhrases phrases = {});

    [[nodiscard]] ReflexAction match(std::string_view transcript) const;

    // One-line trace handed to the next LLM call as context (Architecture §7.3).
    [[nodiscard]] static std::string trace_line(ReflexAction action);

private:
    std::string wake_phrase_;
    std::string mute_phrase_;
    std::string wait_phrase_;
    std::string new_session_phrase_;
};

} // namespace realmheart::services::companion
