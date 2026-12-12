#pragma once

#include "screenshot/SelectionGeometry.hpp"

#include <cctype>
#include <string>
#include <string_view>

namespace realmheart::services::companion {

// Capture pipeline: one Wayland screencopy -> one PNG (the user's drawn
// crop, or the full frame for an explicit fullscreen capture). There is
// deliberately NO OCR pass and NO content gate: user captures are only
// ever initiated by an explicit user gesture (mark-area drag or the
// Fullscreen button) and are sent exactly as taken. Agent-initiated
// capture exists only via companion_point_at see_screen, which applies
// the browser-focus guard below (fail-closed) and conceal/evades the
// widget first; proactive runs still have no capture path (Proactivity
// amendments 2026-12-09 A2). The single remaining context guard is for
// agent-initiated annotation: see window_class_is_browser below.
struct CaptureServiceRequest {
    std::string connector; // output connector for screencopy
    realmheart::screenshot::PixelRect crop; // frame pixels (ignored when fullscreen)
    bool fullscreen = false;
};

struct CaptureServiceOutcome {
    bool ok = false;
    std::string image_path; // single PNG written on success (0600, cache dir)
    std::string error;      // capture/storage failure detail
};

CaptureServiceOutcome run_capture(const CaptureServiceRequest& request);

// Blunt browser-focus predicate for agent-initiated annotation: the
// agent never points into a browser window on its own initiative
// (payments/API/personal pages live there). Case-insensitive match
// over the Hyprland window class; deliberately no title heuristics —
// if the user wants a web page seen, they mark or fullscreen it
// themselves. M-09: matching is token-boundary based (split on
// - . _ / and whitespace, compare whole tokens) so short needles like
// "tor"/"arc"/"zen" cannot false-positive inside "TextEditor",
// "searchd", or "zenity"; glued browser names keep whole-token
// entries (qutebrowser, floorp, torbrowser).
[[nodiscard]] inline bool window_class_is_browser(std::string_view window_class) {
    static constexpr std::string_view kBrowserTokens[] = {
        "firefox",     "librewolf", "waterfox",  "zen",        "chromium",
        "chrome",      "brave",     "edge",      "vivaldi",    "opera",
        "arc",         "tor",       "torbrowser", "falkon",    "epiphany",
        "qutebrowser", "floorp",    "konqueror", "midori",     "palemoon",
        "web",
    };
    const auto is_separator = [](char c) {
        return c == '-' || c == '.' || c == '_' || c == '/' || c == ' ' ||
               c == '\t';
    };
    std::string lowered(window_class);
    for (char& c : lowered) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    std::size_t begin = 0;
    while (begin < lowered.size()) {
        while (begin < lowered.size() && is_separator(lowered[begin])) {
            ++begin;
        }
        std::size_t end = begin;
        while (end < lowered.size() && !is_separator(lowered[end])) {
            ++end;
        }
        if (end > begin) {
            const std::string_view token(lowered.data() + begin, end - begin);
            for (const std::string_view needle : kBrowserTokens) {
                if (token == needle) {
                    return true;
                }
            }
        }
        begin = end;
    }
    return false;
}

} // namespace realmheart::services::companion
