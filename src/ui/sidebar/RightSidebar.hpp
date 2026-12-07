#pragma once

#include "core/DisplayTier.hpp"
#include "core/MonitorContext.hpp"
#include "animation/character/CharacterHairMode.hpp"
#include "animation/character/CharacterQualityPreset.hpp"
#include "ui/sidebar/SidebarGeometry.hpp"
#include "effects/core/EffectFrame.hpp"
#include "services/KeepAwake.hpp"
#include "services/Notifications.hpp"
#include "services/PowerProfiles.hpp"
#include "ui/components/BaseWidget.hpp"

#include <array>
#include <atomic>
#include <functional>
#include <gtk/gtk.h>
#include <memory>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

namespace realmheart::services {
class ConnectivityMonitor;
}

namespace realmheart::animation::character {
class CharacterCompositor;
}

namespace realmheart::ui::components {
class NotificationWidget;
class SliderWidget;
}

namespace realmheart::ui::sidebar {

struct SidebarPlacement {
    int height = 760;
    int top_margin = 76;
    int monitor_width = 0;
    int monitor_height = 0;
    int monitor_index = 0;
    core::DisplayTier display_tier = core::DisplayTier::P1080;
    core::DisplayTier asset_tier = core::DisplayTier::P1080;
    core::MonitorAspectClass aspect = core::MonitorAspectClass::Standard;
    SidebarFrameLayout frame_layout = kDefaultSidebarFrameLayout;
};

// Shared by the sidebar surface and its edge hotspot so both remain exactly
// aligned if the height fraction changes later.
[[nodiscard]] SidebarPlacement sidebar_placement_for(GtkWidget* widget, int monitor_index = -1);

class SidebarFrame;
class QuickControlTile;
class WifiManagerPopover;
class BluetoothManagerPopover;
class NightLightPanel;
class AudioStreamsPanel;

class RightSidebar {
public:
    RightSidebar(
        GtkApplication* app,
        services::NotificationHistory& notification_history,
        std::function<void(double)> show_volume_osd = {},
        std::function<void(double)> show_brightness_osd = {},
        std::function<void(const services::NotificationEntry&, const std::string&)>
            activate_notification = {},
        int monitor_index = -1
    );
    ~RightSidebar();

    RightSidebar(const RightSidebar&) = delete;
    RightSidebar& operator=(const RightSidebar&) = delete;

    void refresh();
    void apply_geometry();
    void toggle_character();
    bool set_character_hair_mode(std::string_view mode_name);
    // Future settings-panel hook. Deliberately not wired to the sidebar's
    // existing system power-profile buttons.
    bool set_character_quality_preset(
        realmheart::animation::character::CharacterQualityPreset preset
    );
    void animate_character_in();
    void set_surface_effect(effects::EffectId effect, double progress);
    [[nodiscard]] bool animate_character_out(std::function<void()> completion);

    // Keeps the layer surface mapped between opens instead of unmapping it.
    // When `mapped` is true the window is shown (opacity 1, interactive). When
    // false the window stays mapped but at opacity 0 with an empty input region
    // (fully click-through), so the next open skips the expensive layer-surface
    // map round-trip (surface commit -> configure -> ack -> first frame) that
    // otherwise cost ~100ms of dead time before the slide animation begins.
    void set_surface_mapped(bool mapped);

    // Invisible but genuinely mapped idle state: content at 1/255 alpha so GTK
    // commits a buffer, empty input region so the surface is click-through.
    // Used for the boot warm-up and between opens so the next open skips the
    // layer-surface map round-trip.
    void set_surface_warm();
    [[nodiscard]] bool character_enabled() const noexcept { return character_enabled_; }
    GtkWidget* get_window() const { return window_; }
    // One-time boot warmup: maps the panel once at opacity 0 for a single
    // frame tick so the first real open skips first-map pipeline costs.
    // No-op after the first call; never grabs keyboard (OnDemand mode).
    void prewarm();
    // Aborts an in-flight prewarm frame (restores opacity, drops the tick).
    // Called by the real toggle path so a warm-frame unmap can never fight
    // a genuine open.
    void cancel_prewarm();

private:
    void update_geometry_on_realize(GtkWidget* widget);
    static gboolean retry_geometry(gpointer raw);
    void schedule_geometry_retry();
    struct AsyncUiState {
        std::atomic<bool> alive{true};
        std::atomic<std::uint64_t> generation{0};
        std::atomic<bool> refresh_in_flight{false};
        std::atomic<bool> refresh_pending{false};
        std::atomic<bool> wifi_refresh_in_flight{false};
        std::atomic<bool> wifi_refresh_pending{false};
        std::atomic<bool> bluetooth_refresh_in_flight{false};
        std::atomic<bool> bluetooth_refresh_pending{false};
        std::mutex operation_mutex;
        RightSidebar* owner = nullptr; // GTK main thread only
    };

    struct ControlRefreshResult {
        std::shared_ptr<AsyncUiState> state;
        std::optional<bool> night_light_enabled;
        bool night_light_recovery_available = false;
        std::optional<std::string> active_profile;
        std::optional<double> brightness_percent;
        std::optional<double> volume_percent;
        std::optional<double> microphone_percent;
        std::uint64_t brightness_generation = 0;
        std::uint64_t volume_generation = 0;
        std::uint64_t microphone_generation = 0;
    };

    struct ConnectivityRefreshResult {
        std::shared_ptr<AsyncUiState> state;
        bool wifi = false;
        std::optional<std::string> wifi_status;
        bool wifi_active = false;
        std::optional<bool> bluetooth_powered;
    };

    void setup_layout();
    void apply_content_layout();
    void initialize_character_compositor();
    void cancel_character_hide_timeout();
    static gboolean finish_character_hide(gpointer raw);
    void set_character_enabled(bool enabled);
    bool apply_character_hair_mode(
        realmheart::animation::character::CharacterHairMode mode
    );
    void populate_modules();
    void build_identity_header();
    void build_quick_controls();
    void build_power_profiles();
    void install_panel_click_away();
    void refresh_controls();
    void refresh_connectivity();
    void refresh_wifi_status();
    void refresh_bluetooth_status();
    static gboolean finish_control_refresh(gpointer raw);
    static void destroy_control_refresh_result(gpointer raw);
    static gboolean finish_connectivity_refresh(gpointer raw);
    static void destroy_connectivity_refresh_result(gpointer raw);
    void post_control_action(
        std::function<void()> action,
        std::function<void()> completion = {}
    );
    void set_power_profile(const std::string& profile);
    void show_power_profile_feedback(
        GtkWidget* button,
        services::PowerProfileMutationStatus status,
        std::string_view detail = {}
    );
    void clear_power_profile_feedback();

    GtkApplication* app_ = nullptr;
    GtkWidget* window_ = nullptr;
    GtkWidget* content_overlay_ = nullptr;
    GtkWidget* effect_view_ = nullptr;
    GtkWidget* container_ = nullptr;
    std::unique_ptr<SidebarFrame> frame_;
    std::unique_ptr<realmheart::animation::character::CharacterCompositor> character_compositor_;
    bool character_enabled_ = true;
    realmheart::animation::character::CharacterHairMode character_hair_mode_ =
        realmheart::animation::character::CharacterHairMode::Mesh;
    bool sidebar_presented_ = false;
    bool prewarmed_ = false;
    bool prewarm_frame_active_ = false;
    int monitor_index_ = -1;
    core::DisplayTier display_tier_ = core::DisplayTier::P1080;
    core::DisplayTier asset_tier_ = core::DisplayTier::P1080;
    SidebarFrameLayout frame_layout_ = kDefaultSidebarFrameLayout;
    int sidebar_height_ = 760;
    bool geometry_initialized_ = false;
    guint geometry_retry_id_ = 0;
    guint prewarm_tick_id_ = 0;
    guint character_hide_timeout_ = 0;
    std::function<void()> character_hide_completion_;
    std::vector<std::unique_ptr<components::BaseWidget>> modules_;
    std::shared_ptr<services::KeepAwake> keep_awake_;
    services::NotificationHistory& notification_history_;
    std::function<void(double)> show_volume_osd_;
    std::function<void(double)> show_brightness_osd_;
    std::function<void(const services::NotificationEntry&, const std::string&)>
        activate_notification_;
    GtkWidget* online_label_ = nullptr;
    GtkWidget* uptime_label_ = nullptr;
    std::vector<GtkWidget*> sidebar_sections_;
    GtkWidget* quick_grid_ = nullptr;
    GtkWidget* slider_chamber_ = nullptr;
    std::array<GtkWidget*, 3> power_profile_buttons_{};
    std::string pending_power_profile_;
    guint power_feedback_timeout_ = 0;
    std::unique_ptr<QuickControlTile> wifi_tile_;
    std::unique_ptr<QuickControlTile> bluetooth_tile_;
    std::unique_ptr<QuickControlTile> night_light_tile_;
    std::unique_ptr<QuickControlTile> keep_awake_tile_;
    components::SliderWidget* brightness_slider_ = nullptr;
    components::SliderWidget* volume_slider_ = nullptr;
    components::SliderWidget* microphone_slider_ = nullptr;
    components::NotificationWidget* notification_widget_ = nullptr;
    std::unique_ptr<WifiManagerPopover> wifi_panel_;
    std::unique_ptr<BluetoothManagerPopover> bluetooth_panel_;
    std::unique_ptr<NightLightPanel> night_light_panel_;
    std::unique_ptr<AudioStreamsPanel> playback_panel_;
    std::unique_ptr<AudioStreamsPanel> microphone_panel_;
    std::unique_ptr<services::ConnectivityMonitor> connectivity_monitor_;
    std::shared_ptr<AsyncUiState> async_ui_state_ = std::make_shared<AsyncUiState>();
};

} // namespace realmheart::ui::sidebar
