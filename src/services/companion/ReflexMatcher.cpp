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

ReflexMatcher::ReflexMatcher(std::string wake_phrase)
    : wake_phrase_(normalize(wake_phrase)) {}

ReflexAction ReflexMatcher::match(std::string_view transcript) const {
    const std::string text = normalize(transcript);
    if (text.empty()) {
        return ReflexAction::None;
    }

    if (text == "mute") {
        return ReflexAction::Mute;
    }

    std::string_view body = text;
    if (!wake_phrase_.empty() && starts_with(body, wake_phrase_)) {
        std::string_view rest = body.substr(wake_phrase_.size());
        // Require a word boundary: concatenated STT output like
        // "hey hermesmake a new session" must not trigger a reflex.
        const bool boundary = rest.empty() || rest.front() == ' ' || rest.front() == ',' ||
                              rest.front() == ':';
        if (boundary) {
            while (!rest.empty() && (rest.front() == ' ' || rest.front() == ',' || rest.front() == ':')) {
                rest.remove_prefix(1);
            }
            body = rest;
        }
    }

    static constexpr std::array<std::string_view, 8> kNewSessionForms = {
        "new session",
        "make a new session",
        "start a new session",
        "create a new session",
        "new chat",
        "make a new chat",
        "start a new chat",
        "create a new chat",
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
        case ReflexAction::NewSession:
            return "voice action executed: new session";
        case ReflexAction::None:
            break;
    }
    return {};
}

} // namespace realmheart::services::companion
