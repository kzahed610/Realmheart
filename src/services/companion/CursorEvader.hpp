#pragma once

#include <cstdint>
#include <optional>
#include <random>

namespace realmheart::services::companion {

// Cursor evasion for the companion widget surface (mark mode v1).
//
// Pure layout logic, deliberately mode-agnostic: any future mode that
// needs the widget out of the cursor's way drives the same update()
// loop. Movement vocabulary is free placement: candidates are sampled
// across the whole monitor (edge/corner/interior fractions plus
// jitter) and scored by clearance minus travel effort, so the widget
// sidesteps minimally instead of leaping to the farthest corner.
// Near-best candidates compete in a random pick (seeded), which
// mixes dodge directions. Cursor velocity predicts near-future
// threat, momentum bias keeps consecutive dodges flowing in similar
// directions, and a short dwell between moves (escape from inside
// the rect always immediate) prevents jitter. An optional avoid
// rect (e.g. the user's growing drag selection) is treated as
// forbidden space. When no full-size refuge exists (sustained, or
// cursor inside the rect), should_hide() asks the caller to conceal
// the surface instead of moving it. Visual treatment (how moving
// looks) is the caller's concern — this type only decides WHERE.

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

    // Feed a cursor position (logical screen coordinates). now_ms is a
    // monotonic millisecond clock for dwell decisions (0 = timeless;
    // dwell disabled). Returns the rect to move to, or nullopt to stay.
    std::optional<EvadeRect> update(int cursor_x, int cursor_y, std::int64_t now_ms = 0);

    // Forbid a region (e.g. the active drag selection). Candidates
    // intersecting it are heavily penalized. nullopt clears.
    void set_avoid_rect(std::optional<EvadeRect> avoid) { avoid_ = avoid; }

    [[nodiscard]] EvadeRect current_rect() const { return current_; }
    [[nodiscard]] EvadeRect home_rect() const { return home_; }
    [[nodiscard]] bool moved_away() const {
        return current_.x != home_.x || current_.y != home_.y;
    }

    // Forget the current rect back to home (next update may re-dodge).
    // Also resets velocity/momentum so the next session starts clean.
    void go_home();

    // Refuge state from the last update: a full-size rect exists that
    // clears the predicted cursor and avoids the avoid region.
    [[nodiscard]] bool has_refuge() const { return has_refuge_; }
    // Boxed in: no refuge, sustained (or cursor inside the rect).
    // Callers conceal the widget while this holds (vanish instead of
    // dot-shrink — decided 2026-12-10: space -> move, none -> vanish).
    [[nodiscard]] bool should_hide() const { return should_hide_; }

    // Deterministic seeding for tests.
    void set_seed(std::uint64_t seed) { rng_.seed(seed); }

    // Distance from a point to a rect: 0 when inside, else the gap.
    static int distance_to_rect(int px, int py, const EvadeRect& rect);

private:
    [[nodiscard]] EvadeRect home_for(int screen_w, int screen_h, int widget_w, int widget_h) const;

    EvadeRect home_{};
    EvadeRect current_{};
    std::optional<EvadeRect> avoid_{};
    int screen_width_ = 0;
    int screen_height_ = 0;
    int widget_width_ = 0;
    int widget_height_ = 0;
    std::mt19937_64 rng_{std::random_device{}()};
    // Cursor kinematics (per-update deltas, exponentially smoothed).
    bool has_cursor_ = false;
    int last_cursor_x_ = 0;
    int last_cursor_y_ = 0;
    double vel_x_ = 0.0;
    double vel_y_ = 0.0;
    // Last dodge direction (raw delta of the chosen move).
    double dir_x_ = 0.0;
    double dir_y_ = 0.0;
    bool has_dir_ = false;
    std::int64_t last_move_ms_ = 0;
    bool has_refuge_ = true;
    bool should_hide_ = false;
    std::int64_t refuge_absent_since_ms_ = 0;
};

} // namespace realmheart::services::companion
