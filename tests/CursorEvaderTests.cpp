// CursorEvader: pure free-placement dodge logic for mark-mode evasion.
#include "services/companion/CursorEvader.hpp"

#include <cstdio>
#include <set>
#include <utility>

namespace {

int checks = 0;
int failures = 0;

void require(bool condition, const char* label) {
    ++checks;
    if (!condition) {
        ++failures;
        std::printf("FAIL: %s\n", label);
    }
}

} // namespace

int main() {
    using namespace realmheart::services::companion;

    // Home geometry: 1920x1080 screen, 560x360 widget -> top-center.
    {
        CursorEvader evader;
        evader.reset(1920, 1080, 560, 360);
        const auto home = evader.home_rect();
        require(home.x == (1920 - 560) / 2 && home.y == 0 && home.width == 560 &&
                    home.height == 360,
                "home rect is top-center");
        require(evader.current_rect().x == home.x && evader.current_rect().y == home.y,
                "reset lands on home");
    }

    // Cursor far away: no move.
    {
        CursorEvader evader;
        evader.reset(1920, 1080, 560, 360);
        require(!evader.update(960, 900).has_value(), "far cursor: stay");
        require(!evader.moved_away(), "far cursor: not moved away");
    }

    // Cursor on the widget (top-center): must dodge far away.
    {
        CursorEvader evader;
        evader.set_seed(42);
        evader.reset(1920, 1080, 560, 360);
        const auto moved = evader.update(960, 100);
        require(moved.has_value(), "cursor on widget: moves");
        require(evader.moved_away(), "cursor on widget: marked moved away");
        const int clearance = CursorEvader::distance_to_rect(960, 100, evader.current_rect());
        require(clearance >= 240, "cursor on widget: new rect clears by >=240px");
        require(evader.current_rect().x >= 0 && evader.current_rect().y >= 0 &&
                    evader.current_rect().x + evader.current_rect().width <= 1920 &&
                    evader.current_rect().y + evader.current_rect().height <= 1080,
                "dodge target stays on screen");
    }

    // Same cursor again: stays (hysteresis, no ping-pong).
    {
        CursorEvader evader;
        evader.set_seed(7);
        evader.reset(1920, 1080, 560, 360);
        (void)evader.update(960, 100);
        const EvadeRect after_first = evader.current_rect();
        require(!evader.update(960, 100).has_value(), "same cursor: stays after dodge");
        require(evader.current_rect().x == after_first.x &&
                    evader.current_rect().y == after_first.y,
                "same cursor: rect stable");
    }

    // Randomization: different seeds explore different dodge targets
    // for the same threat (variety of up/down/left/right motion).
    {
        std::set<std::pair<int, int>> targets;
        for (std::uint64_t seed = 1; seed <= 12; ++seed) {
            CursorEvader evader;
            evader.set_seed(seed * 7919);
            evader.reset(1920, 1080, 560, 360);
            if (const auto moved = evader.update(960, 100)) {
                targets.insert({moved->x, moved->y});
            }
        }
        require(targets.size() >= 3, "seeded dodges vary target (randomized direction mix)");
        bool any_vertical = false;
        bool any_horizontal = false;
        for (const auto& [x, y] : targets) {
            if (y > 0) {
                any_vertical = true;
            }
            if (x != (1920 - 560) / 2) {
                any_horizontal = true;
            }
        }
        require(any_vertical && any_horizontal, "dodges mix vertical and horizontal moves");
    }

    // Far corner cursor does not threaten home.
    {
        CursorEvader evader;
        evader.reset(1920, 1080, 560, 360);
        require(!evader.update(1900, 1060).has_value(), "far corner cursor: stay home");
        require(CursorEvader::distance_to_rect(1900, 1060, {1360, 720, 560, 360}) == 0,
                "distance: inside rect is zero");
        require(CursorEvader::distance_to_rect(0, 0, {100, 0, 560, 360}) == 100,
                "distance: left gap");
    }

    // go_home resets for the next mark session.
    {
        CursorEvader evader;
        evader.reset(1920, 1080, 560, 360);
        (void)evader.update(960, 100);
        evader.go_home();
        require(evader.current_rect().x == evader.home_rect().x &&
                    evader.current_rect().y == evader.home_rect().y,
                "go_home resets rect");
        require(!evader.moved_away(), "go_home clears moved-away");
    }

    // Undersized screen (widget nearly fills it): rects stay clamped.
    {
        CursorEvader evader;
        evader.set_seed(3);
        evader.reset(600, 400, 560, 360);
        (void)evader.update(300, 200);
        require(evader.current_rect().width <= 600 && evader.current_rect().height <= 400,
                "tiny screen: rect clamped");
    }

    // Unreset evader: update is a safe no-op.
    {
        CursorEvader evader;
        require(!evader.update(10, 10).has_value(), "unreset: stay");
    }

    // --- v2: effort-aware scoring -------------------------------------
    // Threat from the right side: median dodge travel stays a sidestep,
    // not a leap to the farthest corner.
    {
        int travel_sum = 0;
        int moves = 0;
        for (std::uint64_t seed = 1; seed <= 16; ++seed) {
            CursorEvader evader;
            evader.set_seed(seed * 31);
            evader.reset(1920, 1080, 560, 360);
            if (const auto moved = evader.update(1340, 180, 1000)) {
                const int travel = std::max(std::abs(moved->x - 680), std::abs(moved->y - 0));
                travel_sum += travel;
                ++moves;
            }
        }
        require(moves >= 12, "effort: threat reliably triggers moves");
        require(moves > 0 && travel_sum / moves < 900,
                "effort: median dodge is a sidestep, not a corner leap");
    }

    // --- v2: velocity prediction --------------------------------------
    // Same depth, fast approach dodges; slow drift stays.
    {
        CursorEvader fast;
        fast.set_seed(5);
        fast.reset(1920, 1080, 560, 360);
        (void)fast.update(960, 700, 1000);
        (void)fast.update(960, 620, 1016);
        const auto fast_move = fast.update(960, 545, 1032);
        // The rush triggers by the 2nd or 3rd sample (prediction crosses
        // the threat margin before the cursor itself arrives).
        require(fast_move.has_value() || fast.moved_away(),
                "velocity: approaching cursor dodges early");

        CursorEvader slow;
        slow.set_seed(5);
        slow.reset(1920, 1080, 560, 360);
        (void)slow.update(960, 548, 1000);
        (void)slow.update(960, 545, 1016);
        const auto slow_move = slow.update(960, 543, 1032);
        require(!slow_move.has_value(), "velocity: slow drift at same depth stays");
    }

    // --- v2: dwell -----------------------------------------------------
    // Inside-rect escape is immediate even within the dwell window.
    {
        CursorEvader evader;
        evader.set_seed(11);
        evader.reset(1920, 1080, 560, 360);
        const auto first = evader.update(960, 100, 1000);
        require(first.has_value(), "dwell: first dodge happens");
        const auto r = evader.current_rect();
        // Feed the rect center repeatedly: velocity spike from an instant
        // teleport decays over samples; once prediction settles inside,
        // escape must fire despite the dwell window.
        bool escaped = false;
        for (int i = 0; i < 5; ++i) {
            escaped = evader.update(r.x + r.width / 2, r.y + r.height / 2, 1100 + i * 20)
                          .has_value();
            if (escaped) {
                break;
            }
        }
        require(escaped, "dwell: inside-rect escape is immediate");
    }

    // --- v2: avoid rect (drag quadrant) --------------------------------
    {
        const auto intersects = [](const EvadeRect& a, const EvadeRect& b) {
            return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height &&
                   b.y < a.y + a.height;
        };
        bool ok = true;
        for (std::uint64_t seed = 1; seed <= 10; ++seed) {
            CursorEvader evader;
            evader.set_seed(seed * 17);
            evader.reset(1920, 1080, 560, 360);
            const EvadeRect avoid{960, 0, 960, 1080};
            evader.set_avoid_rect(avoid);
            if (const auto moved = evader.update(1000, 120, 1000)) {
                if (intersects(*moved, avoid)) {
                    ok = false;
                }
            }
        }
        require(ok, "avoid: landings stay out of the forbidden rect");
    }

    // --- v2.1: avoid-region threat + dot shrink ------------------------
    {
        const auto intersects = [](const EvadeRect& a, const EvadeRect& b) {
            return a.x < b.x + b.width && b.x < a.x + a.width && a.y < b.y + b.height &&
                   b.y < a.y + a.height;
        };
        // Avoid rect covering the home spot: widget must leave even with
        // the cursor far away (drag-quadrant threat, not cursor threat).
        {
            CursorEvader evader;
            evader.set_seed(21);
            evader.reset(1920, 1080, 560, 360);
            evader.set_avoid_rect(EvadeRect{600, 0, 720, 400});
            const auto moved = evader.update(100, 900, 1000);
            require(moved.has_value(), "avoid-threat: occupying drag box forces a move");
            require(!intersects(evader.current_rect(), EvadeRect{600, 0, 720, 400}),
                    "avoid-threat: landing clears the drag box");
        }
        // Screen mostly forbidden: no full-size refuge -> dot form.
        // Coverage >=65% under the drag box dots immediately (geometric
        // fact, stable while dragging); regrow waits out min dot dwell.
        {
            CursorEvader evader;
            evader.set_seed(9);
            evader.reset(1920, 1080, 560, 360);
            evader.set_avoid_rect(EvadeRect{0, 0, 1800, 1080});
            const auto moved = evader.update(960, 540, 1000);
            require(moved.has_value(), "dot: cramped screen still answers");
            require(evader.is_dot(), "dot: coverage-boxed enters dot mode at once");
            require(evader.current_rect().width == 28 && evader.current_rect().height == 28,
                    "dot: rect is dot-sized");
            require(!intersects(evader.current_rect(), EvadeRect{0, 0, 1800, 1080}),
                    "dot: fits in the remaining gap");
            // Space frees up but min dot dwell (600ms) has not passed.
            evader.set_avoid_rect(std::nullopt);
            (void)evader.update(100, 1000, 1500);
            require(evader.is_dot(), "dot: holds through min dwell after freeing");
            const auto regrown = evader.update(100, 1000, 1700);
            require(regrown.has_value() && !evader.is_dot() &&
                        evader.current_rect().width == 560,
                    "dot: regrows when space frees");
        }
        // Sustained absence below coverage threshold: dots after ~350ms.
        {
            CursorEvader evader;
            evader.set_seed(13);
            evader.reset(1920, 1080, 560, 360);
            evader.set_avoid_rect(EvadeRect{0, 0, 1500, 800}); // ~58% coverage
            (void)evader.update(960, 540, 1000);
            require(!evader.is_dot(), "sustained: first cramped update holds full size");
            (void)evader.update(960, 540, 1300);
            (void)evader.update(960, 540, 1400);
            require(evader.is_dot(), "sustained: dots once cramp persists");
        }
    }

    // --- v2.2: dot flicker resistance -----------------------------------
    {
        CursorEvader evader;
        evader.set_seed(4);
        evader.reset(1920, 1080, 560, 360);
        bool ever_dot = false;
        for (int i = 0; i < 8; ++i) {
            if (i % 2 == 0) {
                evader.set_avoid_rect(EvadeRect{0, 0, 1200, 1080});
            } else {
                evader.set_avoid_rect(std::nullopt);
            }
            (void)evader.update(960, 540, 1000 + i * 300);
            ever_dot = ever_dot || evader.is_dot();
        }
        require(!ever_dot, "flicker: alternating cramp never enters dot mode");
    }

    if (failures == 0) {
        std::printf("CursorEvader tests passed (%d checks)\n", checks);
        return 0;
    }
    std::printf("CursorEvader tests FAILED (%d/%d)\n", failures, checks);
    return 1;
}
