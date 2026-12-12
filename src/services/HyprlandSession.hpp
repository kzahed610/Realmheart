#pragma once

#include "core/Command.hpp"

#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace realmheart::services {

struct HyprlandSessionWindow {
    std::string address;
    std::string app_id;
    std::string title;
    int workspace_id = 0;
    int focus_history_id = std::numeric_limits<int>::max();
    bool active = false;
    bool fullscreen = false; // H-01 quiet-policy producer input
    // Screen geometry for point_at element lists (additive;
    // has_geometry=false when Hyprland didn't report at/size).
    int at_x = 0;
    int at_y = 0;
    int width = 0;
    int height = 0;
    int monitor_id = -1;
    bool has_geometry = false;
};

struct HyprlandSessionSnapshot {
    bool available = false;
    bool partial = false;
    std::string error;
    std::vector<HyprlandSessionWindow> windows;
};

class HyprlandSession {
public:
    static HyprlandSessionSnapshot read(
        const realmheart::core::CommandOptions& options = {}
    );
    static HyprlandSessionSnapshot parse(
        std::string_view clients_json,
        std::string_view active_window_json = "{}"
    );
    static bool focus_window(
        std::string_view address,
        const realmheart::core::CommandOptions& options = {}
    );
    static bool move_window_to_workspace(
        std::string_view address,
        int workspace_id,
        const realmheart::core::CommandOptions& options = {}
    );
};

// H12: compact one-line desktop summary for per-send hidden context:
// focused window first, then windows grouped by workspace. Empty
// when the snapshot is unavailable or has no windows. Titles are
// newline-sanitized + truncated; list/total sizes are capped.
[[nodiscard]] std::string format_windows_summary(
    const HyprlandSessionSnapshot& snapshot);

} // namespace realmheart::services
