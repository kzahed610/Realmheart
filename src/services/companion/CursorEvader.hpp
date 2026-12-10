#pragma once

#include <cstdint>
#include <optional>
#include <random>

namespace realmheart::services::companion {

// Cursor evasion for the companion widget surface (mark mode v1).
//
// Pure layout logic, deliberately mode-agnostic: any future mode that
// needs the widget out of the cursor's way drives the same update()
// loop. Movement vocabulary is free placement over a coarse position
// grid (edges, corners, and interior fractions), not fixed slots:
// when the cursor threatens the current rect, the best-clearance
// candidates compete and the evader picks RANDOMLY among near-best
// ones, so successive dodges mix up/down/left/right instead of
// ping-ponging between two corners. Hysteresis (a candidate must
// beat current clearance by a wide margin) prevents oscillation.
// Visual treatment (how moving looks) is the caller's concern —
// this type only decides WHERE to be.

struct EvadeRect {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
};

class CursorEvader {
public:
    CursorEvader() = default;

    // (Re)arm for a known screen/widget geometry. Keeps the current rect.
    void reset(int screen_width, int screen_height, int widget_width, int widget_height);

    // Feed a cursor position (logical screen coordinates). Returns the
    // rect to move to, or nullopt to stay.
    std::optional<EvadeRect> update(int cursor_x, int cursor_y);

    [[nodiscard]] EvadeRect current_rect() const { return current_; }
    [[nodiscard]] EvadeRect home_rect() const { return home_; }
    [[nodiscard]] bool moved_away() const {
        return current_.x != home_.x || current_.y != home_.y;
    }

    // Forget the current rect back to home (next update may re-dodge).
    void go_home() { current_ = home_; }

    // Deterministic seeding for tests.
    void set_seed(std::uint64_t seed) { rng_.seed(seed); }

    // Distance from a point to a rect: 0 when inside, else the gap.
    static int distance_to_rect(int px, int py, const EvadeRect& rect);

private:
    [[nodiscard]] EvadeRect home_for(int screen_w, int screen_h, int widget_w, int widget_h) const;

    EvadeRect home_{};
    EvadeRect current_{};
    int screen_width_ = 0;
    int screen_height_ = 0;
    int widget_width_ = 0;
    int widget_height_ = 0;
    std::mt19937_64 rng_{std::random_device{}()};
};

} // namespace realmheart::services::companion
