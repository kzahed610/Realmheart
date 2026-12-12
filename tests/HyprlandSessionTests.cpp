#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <unistd.h>

#include "services/HyprlandSession.hpp"

using namespace realmheart::services;


namespace {

class TemporaryHyprctl {
public:
    explicit TemporaryHyprctl(std::string_view script_body) {
        root_ = std::filesystem::temp_directory_path() /
            ("realmheart-hyprland-session-" + std::to_string(::getpid()));
        std::filesystem::remove_all(root_);
        std::filesystem::create_directories(root_);
        output_ = root_ / "arguments.txt";

        const auto executable = root_ / "hyprctl";
        std::ofstream script(executable);
        script << "#!/bin/sh\n" << script_body;
        script.close();
        std::filesystem::permissions(
            executable,
            std::filesystem::perms::owner_read |
                std::filesystem::perms::owner_write |
                std::filesystem::perms::owner_exec,
            std::filesystem::perm_options::replace
        );

        const char* old_path = std::getenv("PATH");
        old_path_ = old_path == nullptr ? std::string{} : std::string(old_path);
        const std::string path = root_.string() +
            (old_path_.empty() ? std::string{} : ":" + old_path_);
        ::setenv("PATH", path.c_str(), 1);
        ::setenv("REALMHEART_HYPRCTL_TEST_OUTPUT", output_.c_str(), 1);
    }

    ~TemporaryHyprctl() {
        ::setenv("PATH", old_path_.c_str(), 1);
        ::unsetenv("REALMHEART_HYPRCTL_TEST_OUTPUT");
        std::error_code error;
        std::filesystem::remove_all(root_, error);
    }

    [[nodiscard]] std::string output() const {
        std::ifstream recorded(output_);
        return {
            std::istreambuf_iterator<char>(recorded),
            std::istreambuf_iterator<char>()
        };
    }

private:
    std::filesystem::path root_;
    std::filesystem::path output_;
    std::string old_path_;
};

} // namespace

TEST(HyprlandSessionTest, ParsesMappedClientsAndActiveWindow) {
    const auto snapshot = HyprlandSession::parse(
        R"json([
          {
            "address": "0xabc",
            "mapped": true,
            "class": "zen",
            "title": "Launcher design",
            "workspace": {"id": 2},
            "focusHistoryID": 0,
            "at": [100, 50],
            "size": [1200, 800],
            "monitor": 0
          },
          {
            "address": "0xdef",
            "mapped": true,
            "class": "kitty",
            "title": "Realmheart build",
            "workspace": {"id": 1},
            "focusHistoryID": 1
          }
        ])json",
        R"json({"address":"0xabc"})json"
    );

    ASSERT_TRUE(snapshot.available);
    ASSERT_EQ(snapshot.windows.size(), 2U);
    EXPECT_EQ(snapshot.windows[0].app_id, "zen");
    EXPECT_EQ(snapshot.windows[0].title, "Launcher design");
    EXPECT_EQ(snapshot.windows[0].workspace_id, 2);
    EXPECT_TRUE(snapshot.windows[0].active);
    EXPECT_TRUE(snapshot.windows[0].has_geometry);
    EXPECT_EQ(snapshot.windows[0].at_x, 100);
    EXPECT_EQ(snapshot.windows[0].at_y, 50);
    EXPECT_EQ(snapshot.windows[0].width, 1200);
    EXPECT_EQ(snapshot.windows[0].height, 800);
    EXPECT_EQ(snapshot.windows[0].monitor_id, 0);
    EXPECT_FALSE(snapshot.windows[1].has_geometry);
    EXPECT_EQ(snapshot.windows[1].app_id, "kitty");
    EXPECT_FALSE(snapshot.windows[1].active);
}

TEST(HyprlandSessionTest, ParsesFullscreenBoolAndIntForms) {
    // H-01: older Hyprland emits bool, newer emits int mode.
    const auto snapshot = HyprlandSession::parse(
        R"json([
          {"address":"0xabc","mapped":true,"class":"game","fullscreen":true},
          {"address":"0xdef","mapped":true,"class":"steam_app_123","fullscreen":2},
          {"address":"0x123","mapped":true,"class":"kitty","fullscreen":0},
          {"address":"0x999","mapped":true,"class":"editor"}
        ])json",
        R"json({"address":"0xabc"})json"
    );

    ASSERT_TRUE(snapshot.available);
    ASSERT_EQ(snapshot.windows.size(), 4U);
    // parse() sorts active-first, then by address — look up by class.
    const auto by_class = [&snapshot](const char* cls) {
        for (const auto& w : snapshot.windows) {
            if (w.app_id == cls) return w.fullscreen;
        }
        return false;
    };
    EXPECT_TRUE(by_class("game"));
    EXPECT_TRUE(by_class("steam_app_123"));
    EXPECT_FALSE(by_class("kitty"));
    EXPECT_FALSE(by_class("editor"));
}

TEST(HyprlandSessionTest, SkipsUnmappedAndMalformedClients) {
    const auto snapshot = HyprlandSession::parse(
        R"json([
          {"address":"0xabc","mapped":false,"class":"hidden"},
          {"address":"","mapped":true,"class":"missing-address"},
          {"address":"0xdef","mapped":true,"class":""},
          {"address":"0x123","mapped":true,"initialClass":"dolphin","initialTitle":"Files"}
        ])json"
    );

    ASSERT_TRUE(snapshot.available);
    ASSERT_EQ(snapshot.windows.size(), 1U);
    EXPECT_EQ(snapshot.windows.front().app_id, "dolphin");
    EXPECT_EQ(snapshot.windows.front().title, "Files");
}

TEST(HyprlandSessionTest, RejectsInvalidJson) {
    const auto snapshot = HyprlandSession::parse("not-json");
    EXPECT_FALSE(snapshot.available);
    EXPECT_TRUE(snapshot.windows.empty());
}

TEST(HyprlandSessionTest, RejectsInvalidWorkspaceMoveRequests) {
    EXPECT_FALSE(HyprlandSession::move_window_to_workspace("", 2));
    EXPECT_FALSE(HyprlandSession::move_window_to_workspace("not-an-address", 2));
    EXPECT_FALSE(HyprlandSession::move_window_to_workspace("0xabc", 0));
}

TEST(HyprlandSessionTest, MarksActiveWindowFailureAsPartialState) {
    TemporaryHyprctl hyprctl(
        "case \"$1\" in\n"
        "  clients) printf '%s\\n' '[{\"address\":\"0xabc\",\"class\":\"kitty\"}]' ;;\n"
        "  activewindow) exit 1 ;;\n"
        "esac\n"
    );

    const auto snapshot = HyprlandSession::read();
    ASSERT_TRUE(snapshot.available);
    EXPECT_TRUE(snapshot.partial);
    EXPECT_FALSE(snapshot.windows.empty());
    EXPECT_FALSE(snapshot.windows.front().active);
    EXPECT_FALSE(snapshot.error.empty());
}


TEST(HyprlandSessionTest, MovesExactWindowWithLuaDispatcher) {
    TemporaryHyprctl hyprctl(
        "printf '%s\\n' \"$*\" > \"$REALMHEART_HYPRCTL_TEST_OUTPUT\"\n"
        "printf '%s\\n' 'ok'\n"
    );

    EXPECT_TRUE(HyprlandSession::move_window_to_workspace("ABC", 4));
    EXPECT_EQ(
        hyprctl.output(),
        "dispatch hl.dsp.window.move({ workspace = 4, follow = false, "
        "window = \"address:0xabc\" })\n"
    );
}

TEST(HyprlandSessionTest, FallsBackToLegacyMoveDispatcher) {
    TemporaryHyprctl hyprctl(
        "printf '%s\\n' \"$*\" >> \"$REALMHEART_HYPRCTL_TEST_OUTPUT\"\n"
        "case \"$2\" in\n"
        "  hl.dsp.window.move*) printf '%s\\n' 'error: unsupported dispatcher' ;;\n"
        "  *) printf '%s\\n' 'ok' ;;\n"
        "esac\n"
    );

    EXPECT_TRUE(HyprlandSession::move_window_to_workspace("0xabc", 2));
    EXPECT_EQ(
        hyprctl.output(),
        "dispatch hl.dsp.window.move({ workspace = 2, follow = false, "
        "window = \"address:0xabc\" })\n"
        "dispatch movetoworkspacesilent 2,address:0xabc\n"
    );
}

TEST(HyprlandSessionTest, FormatsWindowsSummaryGroupedByWorkspace) {
    const auto snapshot = HyprlandSession::parse(
        R"json([
          {"address":"0xabc","mapped":true,"class":"zen","title":"Teams - Zen Browser","workspace":{"id":1},"focusHistoryID":0},
          {"address":"0xdef","mapped":true,"class":"kitty","title":"build log","workspace":{"id":2},"focusHistoryID":1},
          {"address":"0x123","mapped":true,"class":"org.kde.dolphin","title":"Projects","workspace":{"id":2},"focusHistoryID":2}
        ])json",
        R"json({"address":"0xdef"})json"
    );
    const std::string summary = format_windows_summary(snapshot);
    EXPECT_NE(summary.find("Focused: kitty \"build log\" (workspace 2)"), std::string::npos);
    EXPECT_NE(summary.find("ws1: zen \"Teams - Zen Browser\""), std::string::npos);
    EXPECT_NE(summary.find("ws2: kitty \"build log\"; org.kde.dolphin \"Projects\""),
              std::string::npos);
}

TEST(HyprlandSessionTest, FormatsWindowsSummaryEmptyWhenUnavailable) {
    HyprlandSessionSnapshot unavailable;
    EXPECT_TRUE(format_windows_summary(unavailable).empty());
    HyprlandSessionSnapshot empty;
    empty.available = true;
    EXPECT_TRUE(format_windows_summary(empty).empty());
}
