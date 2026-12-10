#include "services/companion/CursorEvader.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>

namespace realmheart::services::companion {
namespace {

// Cursor closer than this (px) to the widget rect counts as a threat.
constexpr int kThreatMarginPx = 140;
// A candidate slot must beat the current slot's clearance by at least
// this many px before the widget actually moves (anti-oscillation).
constexpr int kHysteresisPx = 96;

constexpr std::array<EvadeSlot, 6> kSlots = {
    EvadeSlot::TopLeft, EvadeSlot::TopCenter, EvadeSlot::TopRight,
    EvadeSlot::BottomLeft, EvadeSlot::BottomCenter, EvadeSlot::BottomRight,
};

} // namespace

void CursorEvader::reset(int screen_width, int screen_height, int widget_width,
                         int widget_height) {
    screen_width_ = std::max(0, screen_width);
    screen_height_ = std::max(0, screen_height);
    widget_width_ = std::max(0, widget_width);
    widget_height_ = std::max(0, widget_height);
}

EvadeRect CursorEvader::rect_for(EvadeSlot slot) const {
    const int w = std::min(widget_width_, screen_width_);
    const int h = std::min(widget_height_, screen_height_);
    const int center_x = std::max(0, (screen_width_ - w) / 2);
    const int bottom_y = std::max(0, screen_height_ - h);
    switch (slot) {
        case EvadeSlot::TopLeft: return {0, 0, w, h};
        case EvadeSlot::TopCenter: return {center_x, 0, w, h};
        case EvadeSlot::TopRight: return {screen_width_ - w, 0, w, h};
        case EvadeSlot::BottomLeft: return {0, bottom_y, w, h};
        case EvadeSlot::BottomCenter: return {center_x, bottom_y, w, h};
        case EvadeSlot::BottomRight: return {screen_width_ - w, bottom_y, w, h};
    }
    return {0, 0, w, h};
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
    // Corner region: euclidean-ish via integer sqrt-free approximation
    // (max axis dominates perception within a few px; keeps it cheap).
    return std::max(dx, dy);
}

std::optional<EvadeSlot> CursorEvader::update(int cursor_x, int cursor_y) {
    if (screen_width_ <= 0 || screen_height_ <= 0 || widget_width_ <= 0 ||
        widget_height_ <= 0) {
        return std::nullopt;
    }
    const EvadeRect current = current_rect();
    const int current_clearance = distance_to_rect(cursor_x, cursor_y, current);
    if (current_clearance >= kThreatMarginPx) {
        return std::nullopt; // cursor is comfortably away; stay put
    }
    std::optional<EvadeSlot> best_slot;
    int best_clearance = current_clearance;
    for (const EvadeSlot slot : kSlots) {
        if (slot == current_) {
            continue;
        }
        const int clearance = distance_to_rect(cursor_x, cursor_y, rect_for(slot));
        if (clearance > best_clearance) {
            best_clearance = clearance;
            best_slot = slot;
        }
    }
    if (!best_slot.has_value() || best_clearance < current_clearance + kHysteresisPx) {
        return std::nullopt; // nowhere meaningfully better; stay (no oscillation)
    }
    current_ = *best_slot;
    return best_slot;
}

} // namespace realmheart::services::companion
