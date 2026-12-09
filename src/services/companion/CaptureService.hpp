#pragma once

#include "screenshot/SelectionGeometry.hpp"

#include <cctype>
#include <string>
#include <string_view>

namespace realmheart::services::companion {

// Capture pipeline: one Wayland screencopy -> one PNG (the user's drawn
// crop, or the full frame for an explicit fullscreen capture). There is
// deliberately NO OCR pass and NO content gate: captures are only ever
// initiated by an explicit user gesture (mark-area drag or the
// Fullscreen button) and are sent exactly as taken. Proactive/agent
// runs have no capture capability at all (Proactivity amendments
// 2026-12-09 A2). The single remaining context guard is for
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
// (payments/API/personal pages live there). Case-insensitive substring
// match over the Hyprland window class; deliberately no title
// heuristics — if the user wants a web page seen, they mark or
// fullscreen it themselves.
[[nodiscard]] inline bool window_class_is_browser(std::string_view window_class) {
    static constexpr std::string_view kBrowsers[] = {
        "firefox", "librewolf", "waterfox", "zen",     "chromium",
        "chrome",  "brave",     "edge",     "vivaldi", "opera",
        "arc",     "tor",       "falkon",   "epiphany",
    };
    std::string lowered(window_class);
    for (char& c : lowered) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    for (const std::string_view needle : kBrowsers) {
        if (lowered.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

} // namespace realmheart::services::companion
