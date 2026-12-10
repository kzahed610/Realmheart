#include "services/companion/CursorEvader.hpp"

#include <algorithm>
#include <array>
#include <vector>

namespace realmheart::services::companion {
namespace {

// Cursor closer than this (px) to the widget rect counts as a threat.
constexpr int kThreatMarginPx = 140;
// A candidate must beat the current clearance by at least this many
// px before the widget actually moves (anti-oscillation).
constexpr int kHysteresisPx = 96;
// Candidates within this fraction of the best clearance compete in
// the random pick, which is what mixes dodge directions.
constexpr int kNearBestPercent = 85;

std::array<int, 5> axis_positions(int screen, int widget) {
    const int max_pos = std::max(0, screen - widget);
    return {0, max_pos / 4, max_pos / 2, (max_pos * 3) / 4, max_pos};
}

} // namespace

EvadeRect CursorEvader::home_for(int screen_w, int screen_h, int widget_w, int widget_h) const {
    const int w = std::min(widget_w, screen_w);
    const int h = std::min(widget_h, screen_h);
    return {std::max(0, (screen_w - w) / 2), 0, w, h};
}

void CursorEvader::reset(int screen_width, int screen_height, int widget_width,
                         int widget_height) {
    screen_width_ = std::max(0, screen_width);
    screen_height_ = std::max(0, screen_height);
    widget_width_ = std::max(0, widget_width);
    widget_height_ = std::max(0, widget_height);
    home_ = home_for(screen_width_, screen_height_, widget_width_, widget_height_);
    // First arm (or geometry change) starts from home; a re-arm mid-mode
    // keeps the current rect clamped into the new geometry.
    if (current_.width <= 0 && current_.height <= 0) {
        current_ = home_;
    } else {
        const int w = std::min(widget_width_, screen_width_);
        const int h = std::min(widget_height_, screen_height_);
        current_.x = std::clamp(current_.x, 0, std::max(0, screen_width_ - w));
        current_.y = std::clamp(current_.y, 0, std::max(0, screen_height_ - h));
        current_.width = w;
        current_.height = h;
    }
}

int CursorEvader::distance_to_rect(int px, int py, const EvadeRect& rect) {
    const int dx = px < rect.x ? rect.x - px
                               : (px >= rect.x + rect.width ? px - (rect.x + rect.width) + 1 : 0);
    const int dy = py < rect.y ? rect.y - py
                               : (py >= rect.y + rect.height ? py - (rect.y + rect.height) + 1 : 0);
    if (dx == 0) {
        return dy;
    }
    if (dy == 0) {
        return dx;
    }
    // Corner region: max axis dominates perception within a few px.
    return std::max(dx, dy);
}

std::optional<EvadeRect> CursorEvader::update(int cursor_x, int cursor_y) {
    if (screen_width_ <= 0 || screen_height_ <= 0 || widget_width_ <= 0 ||
        widget_height_ <= 0) {
        return std::nullopt;
    }
    const int current_clearance = distance_to_rect(cursor_x, cursor_y, current_);
    if (current_clearance >= kThreatMarginPx) {
        return std::nullopt; // cursor comfortably away; stay put
    }
    const int w = std::min(widget_width_, screen_width_);
    const int h = std::min(widget_height_, screen_height_);
    struct Scored {
        EvadeRect rect;
        int clearance;
    };
    std::vector<Scored> candidates;
    int best = current_clearance;
    for (const int x : axis_positions(screen_width_, w)) {
        for (const int y : axis_positions(screen_height_, h)) {
            const EvadeRect rect{x, y, w, h};
            if (rect.x == current_.x && rect.y == current_.y) {
                continue;
            }
            const int clearance = distance_to_rect(cursor_x, cursor_y, rect);
            candidates.push_back({rect, clearance});
            best = std::max(best, clearance);
        }
    }
    if (best < current_clearance + kHysteresisPx) {
        return std::nullopt; // nowhere meaningfully better; stay (no oscillation)
    }
    const int threshold = (best * kNearBestPercent) / 100;
    std::vector<Scored> near_best;
    for (const Scored& c : candidates) {
        if (c.clearance >= threshold) {
            near_best.push_back(c);
        }
    }
    if (near_best.empty()) {
        return std::nullopt;
    }
    std::uniform_int_distribution<std::size_t> pick(0, near_best.size() - 1);
    const EvadeRect chosen = near_best[pick(rng_)].rect;
    current_ = chosen;
    return chosen;
}

} // namespace realmheart::services::companion
