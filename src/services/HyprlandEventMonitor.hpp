#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <stop_token>
#include <string_view>
#include <thread>

namespace realmheart::services {

// Watches Hyprland's event socket and coalesces only events that can change the
// workspace strip. The callback runs on the monitor thread and must not touch
// GTK directly. Opt-in focus events (activewindow/fullscreen) let consumers
// that track the focused window (companion quiet + Live desktop context)
// react to focus-only changes the workspace strip does not care about
// (owner 2026-12-29: Live continual workspace awareness, test #10).
class HyprlandEventMonitor {
public:
    using ChangedCallback = std::function<void()>;

    explicit HyprlandEventMonitor(ChangedCallback callback,
                                  bool include_focus_events = false);
    ~HyprlandEventMonitor();

    HyprlandEventMonitor(const HyprlandEventMonitor&) = delete;
    HyprlandEventMonitor& operator=(const HyprlandEventMonitor&) = delete;

    void start();
    void stop();

    [[nodiscard]] static std::optional<std::filesystem::path> event_socket_path();
    [[nodiscard]] static bool is_workspace_event(std::string_view line);
    [[nodiscard]] static bool is_focus_event(std::string_view line);

private:
    void run(std::stop_token stop_token);

    ChangedCallback callback_;
    bool include_focus_events_ = false;
    std::jthread worker_;
};

} // namespace realmheart::services
