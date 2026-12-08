#pragma once

#include "services/companion/CaptureGate.hpp"
#include "screenshot/SelectionGeometry.hpp"

#include <string>
#include <vector>

namespace realmheart::services::companion {

// Capture pipeline (Architecture §6.1): Wayland screencopy (full frame in
// memory) -> bounded OCR over full frame + crop -> §6.2 gate -> PNG files
// for exactly the images the verdict clears. Runs synchronously on the
// caller's thread; the widget drives it from a worker thread. Fails
// closed: capture/OCR failures deny.
struct CaptureServiceRequest {
    std::string connector; // output connector for screencopy
    realmheart::screenshot::PixelRect crop; // frame pixels
    CaptureInitiator initiator = CaptureInitiator::User;
    bool blocked_context = false;
};

struct CaptureServiceOutcome {
    bool captured = false; // screencopy + OCR both ran (write failures clear this)
    CaptureGateDecision decision;
    std::vector<std::string> image_paths; // cleared PNGs, send order (full, crop)
    // User-override path (§6.2): set when the verdict denied but the user
    // may explicitly approve sending the marked crop anyway. The crop PNG
    // is written for this decision (never for blocked-context agent
    // captures); the widget deletes it if the user declines.
    bool override_available = false;
    std::string override_crop_path;
    std::string error; // capture/OCR/write failure detail (distinct from gate denial)
};

CaptureServiceOutcome run_capture_gate(const CaptureServiceRequest& request);

} // namespace realmheart::services::companion
