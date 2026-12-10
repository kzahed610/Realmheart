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

    if (failures == 0) {
        std::printf("CursorEvader tests passed (%d checks)\n", checks);
        return 0;
    }
    std::printf("CursorEvader tests FAILED (%d/%d)\n", failures, checks);
    return 1;
}
