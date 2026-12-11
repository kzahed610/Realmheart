// Browser-focus predicate for agent-initiated annotation (point_at).
// Captures themselves are user-initiated only and ungated by design
// (Proactivity amendments 2026-12-09 A2); the OCR secret-scanning
// gate was removed with the double-capture flow.
#include "services/companion/CaptureService.hpp"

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
    using realmheart::services::companion::window_class_is_browser;

    // Browsers (Hyprland classes vary by vendor packaging; match is
    // case-insensitive substring by design).
    require(window_class_is_browser("firefox"), "firefox");
    require(window_class_is_browser("Firefox"), "Firefox case");
    require(window_class_is_browser("firefox-nightly"), "firefox-nightly");
    require(window_class_is_browser("librewolf"), "librewolf");
    require(window_class_is_browser("zen"), "zen");
    require(window_class_is_browser("chromium"), "chromium");
    require(window_class_is_browser("google-chrome"), "google-chrome");
    require(window_class_is_browser("Brave-browser"), "Brave-browser");
    require(window_class_is_browser("microsoft-edge"), "microsoft-edge");
    require(window_class_is_browser("vivaldi"), "vivaldi");
    require(window_class_is_browser("opera"), "opera");
    require(window_class_is_browser("falkon"), "falkon");
    require(window_class_is_browser("org.gnome.Epiphany"), "epiphany");

    // Non-browsers that must never match.
    require(!window_class_is_browser("kitty"), "kitty allowed");
    require(!window_class_is_browser("foot"), "foot allowed");
    require(!window_class_is_browser("code-oss"), "code allowed");
    require(!window_class_is_browser("org.telegram.desktop"), "telegram allowed");
    require(!window_class_is_browser("steam"), "steam allowed");
    require(!window_class_is_browser(""), "empty allowed");
    require(!window_class_is_browser("wezterm"), "wezterm allowed");

    // M-09 false positives: short needles inside unrelated tokens.
    require(!window_class_is_browser("org.gnome.TextEditor"), "TextEditor allowed (tor)");
    require(!window_class_is_browser("searchd"), "searchd allowed (arc)");
    require(!window_class_is_browser("zenity"), "zenity allowed (zen)");
    require(!window_class_is_browser("ledger-wallet"), "ledger allowed (edge)");
    require(!window_class_is_browser("org.example.webstorm"), "webstorm allowed (web glued)");

    // M-09 false negatives: glued/compound browser classes.
    require(window_class_is_browser("qutebrowser"), "qutebrowser denied");
    require(window_class_is_browser("floorp"), "floorp denied");
    require(window_class_is_browser("konqueror"), "konqueror denied");
    require(window_class_is_browser("org.torproject.torbrowser"), "torbrowser denied");
    require(window_class_is_browser("arc"), "bare arc token denied");

    if (failures == 0) {
        std::printf("CaptureContext tests passed (%d checks)\n", checks);
        return 0;
    }
    std::printf("CaptureContext tests FAILED (%d/%d)\n", failures, checks);
    return 1;
}
