#include "services/companion/CaptureService.hpp"

// M-33: linked into realmheart_ui only when
// REALMHEART_ENABLE_SCREENSHOT=OFF, where the real screencopy-backed
// CaptureService.cpp (and its generated wlr-screencopy protocol) are
// not built. The companion capture gestures fail honestly with this
// error instead of breaking the OFF configuration's build.

namespace realmheart::services::companion {

CaptureServiceOutcome run_capture(const CaptureServiceRequest& /*request*/) {
    return CaptureServiceOutcome{false, "",
                                 "screenshot support disabled at build time "
                                 "(REALMHEART_ENABLE_SCREENSHOT=OFF)"};
}

} // namespace realmheart::services::companion
