// CursorEvader: pure slot-choice logic for mark-mode widget dodging.
#include "services/companion/CursorEvader.hpp"

#include <cstdio>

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

    // Geometry: 1920x1080 screen, 560x360 widget.
    {
        CursorEvader evader;
        evader.reset(1920, 1080, 560, 360);
        const auto tl = evader.rect_for(EvadeSlot::TopLeft);
        const auto tc = evader.rect_for(EvadeSlot::TopCenter);
        const auto br = evader.rect_for(EvadeSlot::BottomRight);
        require(tl.x == 0 && tl.y == 0 && tl.width == 560 && tl.height == 360, "topleft rect");
        require(tc.x == (1920 - 560) / 2 && tc.y == 0, "topcenter rect");
        require(br.x == 1920 - 560 && br.y == 1080 - 360, "bottomright rect");
    }

    // Cursor far away: no move.
    {
        CursorEvader evader;
        evader.reset(1920, 1080, 560, 360);
        require(!evader.update(960, 900).has_value(), "far cursor: stay");
        require(evader.slot() == EvadeSlot::TopCenter, "far cursor: still home");
        require(!evader.moved_away(), "far cursor: not moved away");
    }

    // Cursor on the widget (top-center): must dodge to a far slot.
    {
        CursorEvader evader;
        evader.reset(1920, 1080, 560, 360);
        const auto moved = evader.update(960, 100);
        require(moved.has_value(), "cursor on widget: moves");
        require(moved.value() != EvadeSlot::TopCenter, "cursor on widget: leaves home");
        require(evader.moved_away(), "cursor on widget: marked moved away");
        const int clearance = CursorEvader::distance_to_rect(
            960, 100, evader.current_rect());
        require(clearance >= 240, "cursor on widget: new slot clears by >=240px");
    }

    // Cursor near bottom-right after a dodge: should not ping-pong back
    // when the current slot is already comfortably clear of it.
    {
        CursorEvader evader;
        evader.reset(1920, 1080, 560, 360);
        (void)evader.update(960, 100); // dodge away from top-center
        const EvadeSlot after_first = evader.slot();
        require(!evader.update(960, 100).has_value(), "same cursor: stays after dodge");
        require(evader.slot() == after_first, "same cursor: slot stable");
    }

    // Corner cursor: bottom-right corner threatens only BR; widget at
    // home (top-center) is safe, and evading from BR picks farthest.
    {
        CursorEvader evader;
        evader.reset(1920, 1080, 560, 360);
        require(!evader.update(1900, 1060).has_value(), "far corner cursor: stay home");
        // Force current to BottomRight via repeated threats is internal;
        // emulate by go_home symmetry instead: verify rect distance math.
        require(CursorEvader::distance_to_rect(1900, 1060, {1360, 720, 560, 360}) == 0,
                "distance: inside rect is zero");
        require(CursorEvader::distance_to_rect(0, 0, {100, 0, 560, 360}) == 100,
                "distance: left gap");
    }

    // go_home resets the slot for the next mark session.
    {
        CursorEvader evader;
        evader.reset(1920, 1080, 560, 360);
        (void)evader.update(960, 100);
        evader.go_home();
        require(evader.slot() == EvadeSlot::TopCenter, "go_home resets slot");
        require(!evader.moved_away(), "go_home clears moved-away");
    }

    // Undersized screen (widget nearly fills it): never crash, may stay.
    {
        CursorEvader evader;
        evader.reset(600, 400, 560, 360);
        (void)evader.update(300, 200);
        require(evader.current_rect().width <= 600, "tiny screen: rect clamped");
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
