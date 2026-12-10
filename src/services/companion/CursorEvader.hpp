#pragma once

#include <optional>

namespace realmheart::services::companion {

// Cursor evasion for the companion widget surface (mark mode v1).
//
// Pure layout logic, deliberately mode-agnostic: any future mode that
// needs the widget out of the cursor's way drives the same update()
// loop. Slots are the six edge/corner positions on the monitor; the
// widget picks the slot maximizing cursor clearance whenever the
// cursor threatens the current slot. Hysteresis prevents oscillation:
// the widget only moves when the best slot beats the current slot's
// clearance by a wide margin. Visual treatment (how moving looks) is
// the caller's concern — this type only decides WHERE to be.

enum class EvadeSlot {
    TopLeft,
    TopCenter,
    TopRight,
    BottomLeft,
    BottomCenter,
    BottomRight,
};

struct EvadeRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

class CursorEvader {
public:
    explicit CursorEvader(EvadeSlot home = EvadeSlot::TopCenter) : home_(home), current_(home) {}

    // (Re)arm for a known screen/widget geometry. Keeps the current slot.
    void reset(int screen_width, int screen_height, int widget_width, int widget_height);

    // Feed a cursor position (logical screen coordinates). Returns the
    // slot to move to, or nullopt to stay. The first move away from
    // home also records that evasion happened (moved_away()).
    std::optional<EvadeSlot> update(int cursor_x, int cursor_y);

    [[nodiscard]] EvadeSlot slot() const { return current_; }
    [[nodiscard]] EvadeSlot home() const { return home_; }
    [[nodiscard]] bool moved_away() const { return current_ != home_; }

    // Forget the current slot back to home (next update may re-dodge).
    void go_home() { current_ = home_; }

    [[nodiscard]] EvadeRect rect_for(EvadeSlot slot) const;
    [[nodiscard]] EvadeRect current_rect() const { return rect_for(current_); }

    // Distance from a point to a rect: 0 when inside, else the gap.
    static int distance_to_rect(int px, int py, const EvadeRect& rect);

private:
    EvadeSlot home_ = EvadeSlot::TopCenter;
    EvadeSlot current_ = EvadeSlot::TopCenter;
    int screen_width_ = 0;
    int screen_height_ = 0;
    int widget_width_ = 0;
    int widget_height_ = 0;
};

} // namespace realmheart::services::companion
