#include "services/companion/ReflexMatcher.hpp"

#include <array>
#include <cctype>

namespace realmheart::services::companion {
namespace {

std::string normalize(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    bool pending_space = false;
    for (const char raw : text) {
        const auto ch = static_cast<unsigned char>(raw);
        if (std::isspace(ch) != 0) {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space) {
            out.push_back(' ');
            pending_space = false;
        }
        out.push_back(static_cast<char>(std::tolower(ch)));
    }
    // One trailing sentence punctuation mark is STT dressing, not content:
    // "Mute." is the bare utterance; "mute please" still never matches.
    if (!out.empty() && (out.back() == '.' || out.back() == '!' || out.back() == '?')) {
        out.pop_back();
    }
    return out;
}

bool starts_with(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

} // namespace

ReflexMatcher::ReflexMatcher(std::string wake_phrase, ReflexPhrases phrases)
    : wake_phrase_(normalize(wake_phrase)),
      mute_phrase_(normalize(phrases.mute)),
      wait_phrase_(normalize(phrases.wait)),
      new_session_phrase_(normalize(phrases.new_session)) {}

ReflexAction ReflexMatcher::match(std::string_view transcript) const {
    const std::string text = normalize(transcript);
    if (text.empty()) {
        return ReflexAction::None;
    }

    // Strip an optional leading wake phrase (word-boundary required:
    // concatenated STT output like "hey hermesmake a new session"
    // must not trigger a reflex). Applies to every reflex phrase.
    std::string_view body = text;
    if (!wake_phrase_.empty() && starts_with(body, wake_phrase_)) {
        std::string_view rest = body.substr(wake_phrase_.size());
        const bool boundary = rest.empty() || rest.front() == ' ' || rest.front() == ',' ||
                              rest.front() == ':';
        if (boundary) {
            while (!rest.empty() && (rest.front() == ' ' || rest.front() == ',' || rest.front() == ':')) {
                rest.remove_prefix(1);
            }
            body = rest;
        }
    }
    if (body.empty()) {
        return ReflexAction::None;
    }

    if (!mute_phrase_.empty() && body == mute_phrase_) {
        return ReflexAction::Mute;
    }
    if (!wait_phrase_.empty() && body == wait_phrase_) {
        return ReflexAction::Wait;
    }
    if (!new_session_phrase_.empty() && body == new_session_phrase_) {
        return ReflexAction::NewSession;
    }

    static constexpr std::array<std::string_view, 14> kNewSessionForms = {
        "new session",
        "make a new session",
        "start a new session",
        "create a new session",
        "open a new session",
        "make new session",
        "start new session",
        "create new session",
        "fresh session",
        "new chat",
        "make a new chat",
        "start a new chat",
        "create a new chat",
        "open a new chat",
    };
    for (const std::string_view form : kNewSessionForms) {
        if (body == form) {
            return ReflexAction::NewSession;
        }
    }
    return ReflexAction::None;
}

std::string ReflexMatcher::trace_line(ReflexAction action) {
    switch (action) {
        case ReflexAction::Mute:
            return "voice action executed: mute (voice mode exited)";
        case ReflexAction::Wait:
            return "voice action executed: wait (response halted; the user "
                   "interrupted — resume listening, and when they speak "
                   "again continue from where the conversation left off "
                   "without repeating what was already said)";
        case ReflexAction::NewSession:
            return "voice action executed: new session";
        case ReflexAction::None:
            break;
    }
    return {};
}

} // namespace realmheart::services::companion
