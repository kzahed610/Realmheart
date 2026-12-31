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
// Fullscreen button) and are sent exactly as taken. There is NO
// agent-initiated capture path: see_screen was removed entirely
// (NH-1, owner 2026-12-30) and proactive runs have no capture path
// (Proactivity amendments 2026-12-09 A2). The agent annotation tool
// (point_at) and its browser guard are gone too (NH-1 ext.): agents
// cannot show/draw anything on screen. Captures are user-gesture only
// (Fullscreen button); the mark-area drag was removed with the overlay.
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

} // namespace realmheart::services::companion
