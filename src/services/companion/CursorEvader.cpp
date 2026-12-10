#include "services/companion/CursorEvader.hpp"

#include <algorithm>
#include <cmath>
#include <vector>

namespace realmheart::services::companion {
namespace {

// Cursor closer than this (px) to the widget rect counts as a threat.
constexpr int kThreatMarginPx = 140;
// Rect clearly inside this clearance is treated as an emergency
// escape regardless of predicted position or dwell.
constexpr int kEmergencyClearancePx = 40;
// A candidate must beat the current score by at least this much
// before the widget actually moves (anti-oscillation).
constexpr int kHysteresisScore = 96;
// Minimum time between dodges (ms), unless the cursor is inside the
// rect (escape is always immediate).
constexpr std::int64_t kDwellMs = 250;
// Velocity lookahead, in update samples (~100ms at 60Hz motion).
constexpr double kLeadUpdates = 6.0;
// Candidates scoring within this band of the best compete randomly.
constexpr int kNearBestBand = 120;
// Soft floor preference: clearance below this is penalized extra.
constexpr int kComfortClearancePx = 180;

bool intersects(const EvadeRect& a, const EvadeRect& b) {
    return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height &&
           b.y < a.y + a.height;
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

void CursorEvader::go_home() {
    current_ = home_;
    has_cursor_ = false;
    vel_x_ = 0.0;
    vel_y_ = 0.0;
    has_dir_ = false;
    last_move_ms_ = 0;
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
    return std::max(dx, dy);
}

std::optional<EvadeRect> CursorEvader::update(int cursor_x, int cursor_y, std::int64_t now_ms) {
    if (screen_width_ <= 0 || screen_height_ <= 0 || widget_width_ <= 0 ||
        widget_height_ <= 0) {
        return std::nullopt;
    }
    // --- cursor kinematics (smoothed per-update velocity) ----------
    if (has_cursor_) {
        vel_x_ = 0.65 * vel_x_ + 0.35 * static_cast<double>(cursor_x - last_cursor_x_);
        vel_y_ = 0.65 * vel_y_ + 0.35 * static_cast<double>(cursor_y - last_cursor_y_);
    } else {
        vel_x_ = 0.0;
        vel_y_ = 0.0;
    }
    last_cursor_x_ = cursor_x;
    last_cursor_y_ = cursor_y;
    has_cursor_ = true;
    const int pred_x = static_cast<int>(std::round(cursor_x + vel_x_ * kLeadUpdates));
    const int pred_y = static_cast<int>(std::round(cursor_y + vel_y_ * kLeadUpdates));

    // --- threat assessment -------------------------------------------
    const int clear_now = distance_to_rect(cursor_x, cursor_y, current_);
    const int clear_pred = distance_to_rect(pred_x, pred_y, current_);
    const bool inside = clear_now == 0;
    const bool threatened = inside || clear_now < kEmergencyClearancePx ||
                            clear_pred < kThreatMarginPx;
    if (!threatened) {
        return std::nullopt;
    }
    if (!inside && now_ms > 0 && last_move_ms_ > 0 && now_ms - last_move_ms_ < kDwellMs) {
        return std::nullopt; // dwell: just dodged, don't jitter (escape is exempt)
    }

    // --- candidate generation (fraction grid + jitter)---------------
    const int w = std::min(widget_width_, screen_width_);
    const int h = std::min(widget_height_, screen_height_);
    const int max_x = std::max(0, screen_width_ - w);
    const int max_y = std::max(0, screen_height_ - h);
    struct Scored {
        EvadeRect rect;
        int score;
    };
    const auto score_of = [&](const EvadeRect& rect) {
        const int clearance = distance_to_rect(pred_x, pred_y, rect);
        const int travel = std::max(std::abs(rect.x - current_.x), std::abs(rect.y - current_.y));
        int score = clearance - travel;
        if (clearance < kComfortClearancePx) {
            score -= (kComfortClearancePx - clearance) * 2;
        }
        if (has_dir_) {
            const double dx = static_cast<double>(rect.x - current_.x);
            const double dy = static_cast<double>(rect.y - current_.y);
            const double len = std::max({std::abs(dx), std::abs(dy), 1.0});
            const double align = (dx * dir_x_ + dy * dir_y_) / len;
            score += static_cast<int>(std::clamp(align * 100.0, -100.0, 100.0));
        }
        if (avoid_.has_value() && intersects(rect, *avoid_)) {
            score -= 100000;
        }
        return score;
    };
    const int current_score = score_of(current_);
    std::vector<Scored> scored;
    int best_score = current_score;
    constexpr int kFractions = 9; // 0, 1/8, ..., 1
    std::uniform_int_distribution<int> jitter_x(-std::max(1, max_x / 40), std::max(1, max_x / 40));
    std::uniform_int_distribution<int> jitter_y(-std::max(1, max_y / 40), std::max(1, max_y / 40));
    for (int i = 0; i < kFractions; ++i) {
        for (int j = 0; j < kFractions; ++j) {
            const int base_x = (max_x * i) / (kFractions - 1);
            const int base_y = (max_y * j) / (kFractions - 1);
            EvadeRect rect{std::clamp(base_x + jitter_x(rng_), 0, max_x),
                           std::clamp(base_y + jitter_y(rng_), 0, max_y), w, h};
            if (rect.x == current_.x && rect.y == current_.y) {
                continue;
            }
            const int score = score_of(rect);
            scored.push_back({rect, score});
            best_score = std::max(best_score, score);
        }
    }
    // Tiered hysteresis: imminent contact (inside now, or predicted
    // within the emergency band) escapes on ANY improvement; mild
    // predicted threats keep the anti-oscillation margin so effort
    // scoring does not veto every early sidestep into paralysis.
    const int hysteresis =
        (inside || clear_pred < kEmergencyClearancePx) ? 0 : kHysteresisScore;
    if (best_score < current_score + hysteresis) {
        return std::nullopt; // nowhere meaningfully better; stay (no oscillation)
    }
    std::vector<Scored> near_best;
    for (const Scored& c : scored) {
        if (c.score >= best_score - kNearBestBand) {
            near_best.push_back(c);
        }
    }
    if (near_best.empty()) {
        return std::nullopt;
    }
    std::uniform_int_distribution<std::size_t> pick(0, near_best.size() - 1);
    const EvadeRect chosen = near_best[pick(rng_)].rect;
    dir_x_ = static_cast<double>(chosen.x - current_.x);
    dir_y_ = static_cast<double>(chosen.y - current_.y);
    has_dir_ = dir_x_ != 0.0 || dir_y_ != 0.0;
    if (now_ms > 0) {
        last_move_ms_ = now_ms;
    }
    current_ = chosen;
    return chosen;
}

} // namespace realmheart::services::companion
