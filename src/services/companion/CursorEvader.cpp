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
    dot_mode_ = false;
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
    // The avoid region (growing drag selection) is itself a threat:
    // sitting inside tomorrow's crop box is wrong even with the
    // cursor far away.
    const int clear_now = distance_to_rect(cursor_x, cursor_y, current_);
    const int clear_pred = distance_to_rect(pred_x, pred_y, current_);
    const bool inside = clear_now == 0;
    const bool avoid_threat = avoid_.has_value() && intersects(current_, *avoid_);
    const bool threatened = inside || avoid_threat || clear_now < kEmergencyClearancePx ||
                            clear_pred < kThreatMarginPx;
    if (!threatened) {
        if (dot_mode_) {
            // Space freed up: grow back to full size at the clamped spot.
            dot_mode_ = false;
            const int w = std::min(widget_width_, screen_width_);
            const int h = std::min(widget_height_, screen_height_);
            current_ = {std::clamp(current_.x, 0, std::max(0, screen_width_ - w)),
                        std::clamp(current_.y, 0, std::max(0, screen_height_ - h)), w, h};
            return current_;
        }
        return std::nullopt;
    }
    if (!inside && !avoid_threat && now_ms > 0 && last_move_ms_ > 0 &&
        now_ms - last_move_ms_ < kDwellMs) {
        return std::nullopt; // dwell: just dodged, don't jitter (escapes exempt)
    }

    // --- scoring ------------------------------------------------------
    struct Scored {
        EvadeRect rect;
        int score;
        int clearance;
        bool hits_avoid;
    };
    const auto score_of = [&](const EvadeRect& rect) {
        const int clearance = distance_to_rect(pred_x, pred_y, rect);
        const int travel =
            std::max(std::abs(rect.x - current_.x), std::abs(rect.y - current_.y));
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
        bool hits = false;
        if (avoid_.has_value() && intersects(rect, *avoid_)) {
            hits = true;
            const int overlap_x = std::min(rect.x + rect.width, avoid_->x + avoid_->width) -
                                  std::max(rect.x, avoid_->x);
            const int overlap_y = std::min(rect.y + rect.height, avoid_->y + avoid_->height) -
                                  std::max(rect.y, avoid_->y);
            score -= 100000 + std::max(0, overlap_x) * std::max(0, overlap_y) / 100;
        }
        return Scored{rect, score, clearance, hits};
    };
    const auto collect = [&](int cw, int ch) {
        std::vector<Scored> out;
        const int max_x = std::max(0, screen_width_ - cw);
        const int max_y = std::max(0, screen_height_ - ch);
        std::uniform_int_distribution<int> jitter_x(-std::max(1, max_x / 40),
                                                    std::max(1, max_x / 40));
        std::uniform_int_distribution<int> jitter_y(-std::max(1, max_y / 40),
                                                    std::max(1, max_y / 40));
        constexpr int kFractions = 9; // 0, 1/8, ..., 1
        for (int i = 0; i < kFractions; ++i) {
            for (int j = 0; j < kFractions; ++j) {
                const int base_x = (max_x * i) / (kFractions - 1);
                const int base_y = (max_y * j) / (kFractions - 1);
                EvadeRect rect{std::clamp(base_x + jitter_x(rng_), 0, max_x),
                               std::clamp(base_y + jitter_y(rng_), 0, max_y), cw, ch};
                if (rect.x == current_.x && rect.y == current_.y &&
                    rect.width == current_.width) {
                    continue;
                }
                out.push_back(score_of(rect));
            }
        }
        return out;
    };
    const auto pick_near_best = [&](const std::vector<Scored>& scored) -> std::optional<Scored> {
        if (scored.empty()) {
            return std::nullopt;
        }
        int best = scored.front().score;
        for (const Scored& c : scored) {
            best = std::max(best, c.score);
        }
        std::vector<Scored> near_best;
        for (const Scored& c : scored) {
            if (c.score >= best - kNearBestBand) {
                near_best.push_back(c);
            }
        }
        std::uniform_int_distribution<std::size_t> pick(0, near_best.size() - 1);
        return near_best[pick(rng_)];
    };

    const int w = std::min(widget_width_, screen_width_);
    const int h = std::min(widget_height_, screen_height_);
    const int current_score = score_of(current_).score;
    // Tiered hysteresis: imminent contact or being inside the avoid
    // region escapes on ANY improvement; mild threats keep the margin.
    const int hysteresis =
        (inside || avoid_threat || clear_pred < kEmergencyClearancePx) ? 0 : kHysteresisScore;

    // Full-size refuge first.
    if (const auto full = pick_near_best(collect(w, h));
        full.has_value() && full->score >= current_score + hysteresis &&
        full->clearance >= kComfortClearancePx && !full->hits_avoid) {
        dir_x_ = static_cast<double>(full->rect.x - current_.x);
        dir_y_ = static_cast<double>(full->rect.y - current_.y);
        has_dir_ = dir_x_ != 0.0 || dir_y_ != 0.0;
        if (now_ms > 0) {
            last_move_ms_ = now_ms;
        }
        dot_mode_ = false;
        current_ = full->rect;
        return current_;
    }

    // No full-size refuge: shrink to a dot that fits the gaps.
    if (const auto dot = pick_near_best(collect(kDotSize, kDotSize));
        dot.has_value() && (dot_mode_ || dot->score >= current_score + hysteresis)) {
        dir_x_ = static_cast<double>(dot->rect.x - current_.x);
        dir_y_ = static_cast<double>(dot->rect.y - current_.y);
        has_dir_ = dir_x_ != 0.0 || dir_y_ != 0.0;
        if (now_ms > 0) {
            last_move_ms_ = now_ms;
        }
        dot_mode_ = true;
        current_ = dot->rect;
        return current_;
    }
    return std::nullopt;
}

} // namespace realmheart::services::companion
