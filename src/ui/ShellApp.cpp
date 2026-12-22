#include "ui/ShellApp.hpp"

#include <algorithm>
#include <cctype>
#include <gio/gio.h>

#include "core/ShellControl.hpp"
#include "core/DoctorBoot.hpp"
#include "core/RestartHandshake.hpp"
#include "core/TaskExecutor.hpp"
#include "effects/core/EffectRegistry.hpp"
#include "effects/core/TransitionTimeline.hpp"
#include "services/Audio.hpp"
#include "services/AudioMonitor.hpp"
#include "services/BatteryService.hpp"
#include "services/Brightness.hpp"
#include "services/HyprlandSession.hpp"
#include "services/HyprlandWorkspaces.hpp"
#include "services/LauncherService.hpp"
#include "services/MediaService.hpp"
#include "services/NotesService.hpp"
#include "services/NotificationDaemon.hpp"
#include "services/NotificationServer.hpp"
#include "services/Notifications.hpp"
#include "services/SessionManager.hpp"
#include "services/ThemeService.hpp"
#include "services/UtilityManager.hpp"
#include "services/WallpaperLibraryIndex.hpp"
#include "services/WallpaperRotator.hpp"
#include "ui/ImageFileFilters.hpp"
#include "ui/LayerSurface.hpp"
#include "ui/MonitorResolver.hpp"
#include "ui/NotesOverlay.hpp"
#include "ui/NotificationToast.hpp"
#include "ui/NowPlayingOverlay.hpp"
#include "ui/OSDOverlay.hpp"
#include "ui/ShellState.hpp"
#include "ui/ThemeStyles.hpp"
#include "ui/events/EventSurface.hpp"
#include "ui/bar/VerticalBar.hpp"
#include "ui/launcher/CommandReceiptOverlay.hpp"
#include "ui/launcher/LauncherOverlay.hpp"
#include "ui/lockscreen/LockSurface.hpp"
#include "ui/powermenu/PowerMenuProcess.hpp"
#include "ui/sidebar/RightSidebar.hpp"
#include "ui/companion/CompanionWidget.hpp"
#include "ui/sidebar/SidebarFrame.hpp"
#include "ui/wallpaper/WallpaperBackend.hpp"
#include "ui/wallpaper/WallpaperController.hpp"
#include "ui/wallpaper/WallpaperStartupPlan.hpp"
#include "ui/wallpaper/WallpaperTransaction.hpp"
#include "ui/workspace/WorkspaceOverviewOverlay.hpp"
#include "mana_core/ManaCoresSelector.hpp"

#include <gtk/gtk.h>
#include <gtk4-layer-shell/gtk4-layer-shell.h>
#include <gtk4-layer-shell/gtk4-session-lock.h>
#include <glib-unix.h>

#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <csignal>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <functional>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <utility>
#include <unordered_map>
#include <vector>
#include <unistd.h>

namespace realmheart::ui {
namespace {

// Stable notification identity for wallpaper backend state, so the situation is
// announced in one place that updates instead of a stack of toasts.
constexpr std::uint32_t kWallpaperBackendNotificationId = 0x57414C4CU;

std::string current_executable_path() {
    std::array<char, 4096> buffer{};
    const ssize_t length = ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
    if (length <= 0) return {};
    return std::string(buffer.data(), static_cast<std::size_t>(length));
}

std::filesystem::path user_media_directory(GUserDirectory directory, const char* fallback_name) {
    if (const char* configured = g_get_user_special_dir(directory);
        configured != nullptr && *configured != '\0') {
        return configured;
    }
    if (const char* home = g_get_home_dir(); home != nullptr && *home != '\0') {
        return std::filesystem::path(home) / fallback_name;
    }
    return std::filesystem::temp_directory_path() / "realmheart" / fallback_name;
}

// Boot-idle delay before the workspace overview prewarm fires. Long enough
// to stay out of the startup critical path, short enough to be warm before
// a user realistically presses the overview keybind.
constexpr int kWorkspaceOverviewPrewarmDelayMs = 12000;
// Warm the retained sidebar soon after activation so its first interaction is
// not the cold construction/map path. This runs well before the overview warmup.
constexpr int kRightSidebarPrewarmDelayMs = 1000;
constexpr std::string_view kManaCoresWorkspaceName = "realmheart-mana-core";
// Empty named workspace the lock choreography slides windows off to.
constexpr std::string_view kLockWorkspaceName = "realmheart-lock";
// Hyprland submap entered while the lockscreen is up. It declares no binds,
// so every compositor keybind (SUPER+num workspace peeks included) goes
// dead while locked; the lockscreen's own layer-shell keyboard grab still
// receives keystrokes for the password entry.
constexpr std::string_view kLockSubmapName = "realmheart-locked";
constexpr std::string_view kNativeLockReadyStatus = "native";
constexpr std::string_view kLockFailureStatus = "failed";
constexpr int kNativeLockReadyTimeoutMs = 5000;

template <typename... Args>
void sidebar_input_debug(Args&&... args) {
    std::ofstream log(
        "/tmp/realmheart-sidebar-input.log",
        std::ios::app
    );
    if (!log) return;

    log << g_get_monotonic_time() << " ";
    (log << ... << std::forward<Args>(args));
    log << '\n';
}

std::string ascii_lower_copy(std::string value) {
    std::transform(
        value.begin(),
        value.end(),
        value.begin(),
        [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); }
    );
    return value;
}

std::string strip_desktop_suffix_copy(std::string value) {
    constexpr std::string_view suffix = ".desktop";
    if (value.size() > suffix.size() &&
        value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0) {
        value.resize(value.size() - suffix.size());
    }
    return value;
}

// Fallback activation for notifications without sender actions: focus an
// existing sender window when one matches, otherwise launch the sender app.
// Runs on the task executor (bounded hyprctl capture stays off GTK thread).
void activate_notification_app(const services::NotificationEntry& entry) {
    std::vector<std::string> candidates;
    const auto add_candidate = [&candidates](std::string value) {
        if (value.empty()) return;
        candidates.push_back(ascii_lower_copy(std::move(value)));
    };
    add_candidate(entry.desktop_entry);
    add_candidate(strip_desktop_suffix_copy(entry.desktop_entry));
    add_candidate(entry.app_name);

    const auto snapshot = services::HyprlandSession::read();
    if (snapshot.available) {
        for (const auto& window : snapshot.windows) {
            const std::string app_id = ascii_lower_copy(window.app_id);
            const bool matches = std::any_of(
                candidates.begin(),
                candidates.end(),
                [&app_id](const std::string& candidate) { return candidate == app_id; }
            );
            if (matches && services::HyprlandSession::focus_window(window.address)) {
                return;
            }
        }
    }

    const auto launch_app = [](GAppInfo* app) {
        if (app == nullptr) return false;
        GError* error = nullptr;
        const bool launched = g_app_info_launch(app, nullptr, nullptr, &error) != FALSE;
        if (error != nullptr) {
            std::cerr << "[Notifications] launch failed: " << error->message << '\n';
            g_error_free(error);
        }
        return launched;
    };

    if (!entry.desktop_entry.empty()) {
        const std::string stripped = strip_desktop_suffix_copy(entry.desktop_entry);
        const std::string id_candidates[] = {
            entry.desktop_entry,
            entry.desktop_entry + ".desktop",
            stripped,
            stripped + ".desktop",
        };
        // GIO has no public lookup-by-id; scan the app list for an exact id.
        for (const auto& id : id_candidates) {
            GList* apps = g_app_info_get_all();
            bool launched = false;
            for (GList* node = apps; node != nullptr && !launched; node = node->next) {
                auto* app = static_cast<GAppInfo*>(node->data);
                if (id != g_app_info_get_id(app)) continue;
                launched = launch_app(app);
            }
            for (GList* node = apps; node != nullptr; node = node->next) {
                g_object_unref(node->data);
            }
            g_list_free(apps);
            if (launched) return;
        }
    }

    GList* apps = g_app_info_get_all();
    GAppInfo* matched = nullptr;
    for (GList* node = apps; node != nullptr && matched == nullptr; node = node->next) {
        auto* app = static_cast<GAppInfo*>(node->data);
        const std::string id = ascii_lower_copy(g_app_info_get_id(app));
        const std::string id_base = ascii_lower_copy(
            strip_desktop_suffix_copy(g_app_info_get_id(app))
        );
        const std::string name = ascii_lower_copy(g_app_info_get_name(app));
        const bool by_candidate = std::any_of(
            candidates.begin(),
            candidates.end(),
            [&id, &id_base, &name](const std::string& candidate) {
                return candidate == id || candidate == id_base || candidate == name;
            }
        );
        if (by_candidate) matched = app;
    }
    static_cast<void>(launch_app(matched));
    for (GList* node = apps; node != nullptr; node = node->next) {
        g_object_unref(node->data);
    }
    g_list_free(apps);
}

constexpr int kHotspotInputCommitFrames = 30;
const effects::EffectId kSidebarSurfaceEffect = effects::resolve_effect(
    effects::EffectId::SlideFromRight,
    effects::EffectTargetType::Sidebar
);

effects::TransitionDurations sidebar_transition_durations() noexcept {
    const auto* effect = effects::find_effect(kSidebarSurfaceEffect);
    if (effect == nullptr) return {};
    return {
        effect->default_open_duration_seconds,
        effect->default_close_duration_seconds,
    };
}

struct HotspotInputSetup {
    int frames_remaining = kHotspotInputCommitFrames;
};

struct BackdropInputSetup {
    int frames_remaining = kHotspotInputCommitFrames;
    int sidebar_top_margin = 0;
    int sidebar_height = 1;
    int sidebar_width = sidebar::kDefaultSidebarFrameLayout.surface_width();
    int sidebar_right_margin = sidebar::kDefaultSidebarFrameLayout.right_margin;
    int hotspot_hit_width = sidebar::kDefaultSidebarFrameLayout.hotspot_hit_width;
};

void draw_hotspot_commit_pixel(
    GtkDrawingArea*,
    cairo_t* cr,
    int width,
    int height,
    gpointer
) {
    if (width <= 0 || height <= 0) return;

    // A single almost-transparent pixel column prevents GTK/GSK from
    // collapsing this otherwise visually empty layer surface. At 1/255 alpha
    // it is effectively invisible, while still guaranteeing a buffer commit.
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 1.0 / 255.0);
    cairo_rectangle(cr, static_cast<double>(width - 1), 0.0, 1.0, height);
    cairo_fill(cr);
    cairo_restore(cr);
}

void draw_backdrop_commit_fill(
    GtkDrawingArea*,
    cairo_t* cr,
    int width,
    int height,
    gpointer
) {
    if (width <= 0 || height <= 0) return;

    // Keep a real full-screen buffer alive at the minimum practical alpha.
    // This is visually indistinguishable from transparent, but prevents GTK
    // from collapsing the backdrop into an empty, click-through surface.
    cairo_save(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    // Keep one almost-transparent committed buffer so GTK/GSK does not
    // collapse the input-only backdrop surface.
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 1.0 / 255.0);
    cairo_paint(cr);
    cairo_restore(cr);
}

bool apply_hotspot_input_region(GtkWidget* widget) {
    GtkNative* native = gtk_widget_get_native(widget);
    if (native == nullptr) return false;

    GdkSurface* surface = gtk_native_get_surface(native);
    if (surface == nullptr || !gdk_surface_get_mapped(surface)) return false;

    const int width = gdk_surface_get_width(surface);
    const int height = gdk_surface_get_height(surface);
    if (width <= 0 || height <= 0) return false;

    const cairo_rectangle_int_t rectangle{0, 0, width, height};
    cairo_region_t* region = cairo_region_create_rectangle(&rectangle);
    gdk_surface_set_input_region(surface, region);
    cairo_region_destroy(region);

    // Wayland input-region state is committed with the next surface commit.
    // Force a render while the setup callback is active so the region cannot
    // remain pending on an otherwise static transparent surface.
    gdk_surface_queue_render(surface);
    return true;
}

gboolean enforce_hotspot_input_region_on_tick(
    GtkWidget* widget,
    GdkFrameClock*,
    gpointer data
) {
    auto* setup = static_cast<HotspotInputSetup*>(data);

    if (!apply_hotspot_input_region(widget)) {
        return G_SOURCE_CONTINUE;
    }

    gtk_widget_queue_draw(widget);
    --setup->frames_remaining;
    return setup->frames_remaining > 0 ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

void destroy_hotspot_input_setup(gpointer data) {
    delete static_cast<HotspotInputSetup*>(data);
}

void enforce_hotspot_input_region(GtkWindow* window) {
    gtk_widget_add_tick_callback(
        GTK_WIDGET(window),
        enforce_hotspot_input_region_on_tick,
        new HotspotInputSetup{},
        destroy_hotspot_input_setup
    );
}

bool apply_sidebar_backdrop_input_region(
    GtkWidget* widget,
    const BackdropInputSetup& setup
) {
    GtkNative* native = gtk_widget_get_native(widget);
    if (native == nullptr) return false;

    GdkSurface* surface = gtk_native_get_surface(native);
    if (surface == nullptr || !gdk_surface_get_mapped(surface)) return false;

    const int width = gdk_surface_get_width(surface);
    const int height = gdk_surface_get_height(surface);
    if (width <= 0 || height <= 0) return false;

    const cairo_rectangle_int_t full_surface{0, 0, width, height};
    cairo_region_t* region = cairo_region_create_rectangle(&full_surface);

    // Keep the fullscreen Overlay surface reactive only outside the sidebar.
    // If the backdrop is stacked above the sidebar, the carved-out region lets
    // input fall through; if it is below, the result is identical.
    const int sidebar_x = std::max(
        width - setup.sidebar_right_margin - setup.sidebar_width,
        0
    );
    const int sidebar_y = std::clamp(setup.sidebar_top_margin, 0, height);
    const int sidebar_region_width = std::clamp(
        setup.sidebar_width,
        0,
        width - sidebar_x
    );
    const int sidebar_region_height = std::clamp(
        setup.sidebar_height,
        0,
        height - sidebar_y
    );

    if (sidebar_region_width > 0 && sidebar_region_height > 0) {
        const cairo_rectangle_int_t sidebar_rectangle{
            sidebar_x,
            sidebar_y,
            sidebar_region_width,
            sidebar_region_height
        };
        cairo_region_subtract_rectangle(region, &sidebar_rectangle);

        // The same invisible edge remains a close target while the sidebar is
        // open, even though most of the sidebar rectangle is click-through.
        const int edge_x = std::max(width - setup.hotspot_hit_width, 0);
        const cairo_rectangle_int_t edge_rectangle{
            edge_x,
            sidebar_y,
            width - edge_x,
            sidebar_region_height
        };
        cairo_region_union_rectangle(region, &edge_rectangle);
    }

    sidebar_input_debug(
        "backdrop region: surface=", width, "x", height,
        " sidebar=", sidebar_x, ",", sidebar_y, " ",
        sidebar_region_width, "x", sidebar_region_height,
        " edge_width=", setup.hotspot_hit_width
    );

    gdk_surface_set_input_region(surface, region);
    cairo_region_destroy(region);
    gdk_surface_queue_render(surface);
    return true;
}

gboolean enforce_sidebar_backdrop_input_region_on_tick(
    GtkWidget* widget,
    GdkFrameClock*,
    gpointer data
) {
    auto* setup = static_cast<BackdropInputSetup*>(data);

    if (!apply_sidebar_backdrop_input_region(widget, *setup)) {
        // Surface not mapped yet; keep waiting for it to appear.
        return G_SOURCE_CONTINUE;
    }

    // The input region is a pure function of the surface size and the fixed
    // placement inputs. Once it has been applied successfully the region is
    // correct until the geometry changes, and the geometry-change path invokes
    // enforce_sidebar_backdrop_input_region() again to rebuild it. Rebuilding
    // an identical fullscreen cairo region and calling gdk_surface_queue_render
    // on every one of the 30 warmup frames was pure waste: it forced a
    // fullscreen backdrop redraw per frame during the sidebar transition, which
    // is exactly when the frame budget is tightest.
    return G_SOURCE_REMOVE;
}

void destroy_backdrop_input_setup(gpointer data) {
    delete static_cast<BackdropInputSetup*>(data);
}

void enforce_sidebar_backdrop_input_region(
    GtkWindow* window,
    const sidebar::SidebarPlacement& placement
) {
    auto* setup = new BackdropInputSetup{};
    setup->sidebar_top_margin = placement.top_margin;
    setup->sidebar_height = placement.height;
    setup->sidebar_width = placement.frame_layout.surface_width();
    setup->sidebar_right_margin = placement.frame_layout.right_margin;
    setup->hotspot_hit_width = placement.frame_layout.hotspot_hit_width;

    gtk_widget_add_tick_callback(
        GTK_WIDGET(window),
        enforce_sidebar_backdrop_input_region_on_tick,
        setup,
        destroy_backdrop_input_setup
    );
}

} // namespace

class ShellRuntime {
private:
    struct RuntimeAsyncState {
        std::atomic<bool> alive{true};
        std::atomic<ShellRuntime*> owner{nullptr};
        std::atomic<std::uint64_t> volume_generation{0};
        std::atomic<std::uint64_t> brightness_generation{0};
        std::atomic<std::uint64_t> theme_generation{0};
    };

    struct NowPlayingAsyncState {
        std::atomic<bool> alive{true};
        std::atomic<std::uint64_t> generation{0};
        std::atomic<bool> refresh_in_flight{false};
        std::atomic<bool> refresh_pending{false};
        std::atomic<ShellRuntime*> owner{nullptr};
    };

    struct MonitorHotspot {
        int monitor_index = 0;
        GtkWindow* window = nullptr;
        GtkWidget* button = nullptr;
        GtkWidget* commit_pixel = nullptr;
    };

    struct MonitorPropertyWatch {
        GdkMonitor* monitor = nullptr;
        gulong signal_id = 0;
    };

    struct SidebarFrameTick {
        ShellRuntime* runtime = nullptr;
        std::uint64_t generation = 0;
    };

    struct LockRestorePoint {
        std::string connector;
        int workspace_id = 0;
    };

    struct MonitorWorkspaceSnapshot {
        std::string connector;
        services::WorkspaceSnapshot snapshot;
    };

public:
    struct RestartHandoff {
        int fd = -1;
        pid_t replacement_pid = -1;
        std::string backend_name;
    };

    ShellRuntime(
        GtkApplication* application,
        wallpaper::WallpaperBackendType wallpaper_backend,
        int restart_readiness_fd = -1
    )
        : application_(application),
          requested_wallpaper_backend_(wallpaper_backend),
          restart_readiness_fd_(restart_readiness_fd),
          notification_server_(notification_history_),
          notification_daemon_(notification_server_, notification_history_),
          theme_service_(std::make_shared<services::ThemeService>()),
          utilities_(std::make_shared<services::UtilityManager>(theme_service_)),
          session_(std::make_unique<services::SessionManager>()),
          battery_(std::make_unique<services::BatteryService>()),
          media_(std::make_shared<services::MediaService>()) {
        runtime_async_state_->owner.store(this);
        now_playing_async_state_->owner.store(this);

        notification_server_.set_transient_handler([this](const auto& entry, int timeout_ms) {
            const int monitor_index = invocation_monitor_index();
            ensure_toast_overlay(monitor_index);
            toast_->show(entry, timeout_ms);
        });
        notification_server_.set_closed_observer([this](std::uint32_t id, std::uint32_t reason) {
            if (toast_ != nullptr) toast_->close(id, reason);
        });

        if (!notification_daemon_.start()) {
            std::cerr << "Unable to start Realmheart notification daemon\n";
        }
    }

    void report_restart_startup_ready() {
        if (restart_readiness_fd_ < 0) return;
        const int fd = std::exchange(restart_readiness_fd_, -1);
        static_cast<void>(core::restart_handshake::send_message(
            fd,
            core::restart_handshake::MessageType::ShellReady
        ));
        ::close(fd);
    }

    void report_restart_startup_failure(int error_code) {
        if (restart_readiness_fd_ < 0) return;
        const int fd = std::exchange(restart_readiness_fd_, -1);
        if (error_code <= 0) error_code = EIO;
        static_cast<void>(core::restart_handshake::send_message(
            fd,
            core::restart_handshake::MessageType::Failure,
            error_code
        ));
        ::close(fd);
    }

    void handle_lock_control_call(
        GDBusMethodInvocation* invocation,
        const char* request_token
    ) {
        if (invocation == nullptr || request_token == nullptr ||
            *request_token == '\0') {
            g_dbus_method_invocation_return_error(
                invocation,
                G_IO_ERROR,
                G_IO_ERROR_INVALID_ARGUMENT,
                "LockSession requires a non-empty request token"
            );
            return;
        }
        const std::string token(request_token);
        if (lock_control_invocations_.contains(token)) {
            g_dbus_method_invocation_return_error(
                invocation,
                G_IO_ERROR,
                G_IO_ERROR_EXISTS,
                "LockSession request token is already active"
            );
            return;
        }
        lock_control_invocations_.emplace(token, g_object_ref(invocation));
        lock_session(token);
    }

    std::optional<RestartHandoff> take_restart_handoff() {
        if (restart_handoff_fd_ < 0) return std::nullopt;
        return RestartHandoff{
            .fd = std::exchange(restart_handoff_fd_, -1),
            .replacement_pid = std::exchange(restart_helper_pid_, -1),
            .backend_name = std::move(restart_backend_name_),
        };
    }

    ~ShellRuntime() {
        power_menu_process_.close();

        cancel_workspace_overview_prewarm();
        cancel_right_sidebar_prewarm();
        cancel_launcher_prewarm();

        // Stop callbacks that capture this before tearing down UI/controllers.
        if (terminal_lock_watch_id_ != 0) {
            g_source_remove(terminal_lock_watch_id_);
            terminal_lock_watch_id_ = 0;
        }
        cancel_hyprlock_fallback_watchdog();
        runtime_async_state_->alive.store(false);
        runtime_async_state_->owner.store(nullptr);
        // Cancellation prevents queued work from starting, but a worker may
        // already have passed its cancellation check. Drain the shared pool
        // while media_ and battery_ are still alive before member teardown.
        if (command_receipts_ != nullptr) {
            command_receipts_->detach();
        }
        core::shared_task_executor().wait_for_idle();
        for (auto& [token, invocation] : lock_control_invocations_) {
            if (invocation != nullptr) {
                g_dbus_method_invocation_return_value(
                    invocation,
                    g_variant_new("(s)", kLockFailureStatus.data())
                );
                g_object_unref(invocation);
            }
        }
        lock_control_invocations_.clear();
        if (session_lock_ != nullptr) {
            release_session_lock();
        }
        if (lock_surface_ != nullptr) {
            lock_surface_->hide_immediately();
        }
        for (const auto& mirror : lock_mirror_surfaces_) {
            if (mirror != nullptr) mirror->hide_immediately();
        }
        // The lock submap is compositor-global, so it must be restored before
        // the surfaces that normally complete the unlock choreography vanish.
        // This is idempotent and also covers normal quit/restart while locked.
        if (!lock_failure_terminal_ &&
            !services::HyprlandWorkspaces::set_submap("reset")) {
            std::cerr << "[Lockscreen] unable to restore the compositor bind map during shutdown\n";
        }
        ++lock_choreography_generation_;
        ++runtime_async_state_->volume_generation;
        ++runtime_async_state_->brightness_generation;
        ++runtime_async_state_->theme_generation;
        now_playing_async_state_->alive.store(false);
        now_playing_async_state_->owner.store(nullptr);
        if (now_playing_monitor_retry_id_ != 0) {
            g_source_remove(now_playing_monitor_retry_id_);
            now_playing_monitor_retry_id_ = 0;
        }
        now_playing_subscription_.reset();
        notification_server_.set_notification_handler({});
        notification_server_.set_transient_handler({});
        notification_server_.set_closed_observer({});
        notification_daemon_.stop();
        ++mana_cores_launch_generation_;
        if (mana_cores_selector_ != nullptr) {
            mana_cores_selector_.reset();
        }
        if (restart_readiness_fd_ >= 0) {
            ::close(restart_readiness_fd_);
            restart_readiness_fd_ = -1;
        }
        if (restart_handoff_fd_ >= 0) {
            ::close(restart_handoff_fd_);
            restart_handoff_fd_ = -1;
        }
        audio_monitor_.reset();

        wallpaper_controller_.reset();
        workspace_overview_.reset();
        launcher_overlay_.reset();
        command_receipts_.reset();
        lock_mirror_surfaces_.clear();
        lock_surface_.reset();
        notes_overlay_.reset();
        toast_.reset();
        osd_.reset();
        now_playing_.reset();

        cancel_right_sidebar_frame();
        sidebar_.reset();
        secondary_bars_.clear();
        bar_.reset();

        if (sidebar_backdrop_ != nullptr) {
            gtk_window_destroy(sidebar_backdrop_);
            sidebar_backdrop_ = nullptr;
        }
        destroy_monitor_hotspots();

        if (monitor_rebuild_idle_id_ != 0) {
            g_source_remove(monitor_rebuild_idle_id_);
            monitor_rebuild_idle_id_ = 0;
        }
        if (monitor_geometry_refresh_idle_id_ != 0) {
            g_source_remove(monitor_geometry_refresh_idle_id_);
            monitor_geometry_refresh_idle_id_ = 0;
        }
        clear_monitor_property_watchers();
        if (monitor_model_ != nullptr && monitor_model_signal_id_ != 0) {
            g_signal_handler_disconnect(monitor_model_, monitor_model_signal_id_);
            monitor_model_signal_id_ = 0;
        }
        monitor_model_ = nullptr;

        // Event Surface and the companion own GTK widgets; tear them
        // down before the display-wide stylesheet provider disappears.
        // (Companion was missing here: its window outlived the provider
        // and re-rendered unstyled — a white silhouette flash — for the
        // whole worker-join duration of its destructor on restart.)
        companion_.reset();
        event_surface_.reset();

        // Unsubscribe/remove the display-wide CSS provider while GTK is alive.
        theme_styles_.reset();
    }

    void activate() {
        ensure_core_initialized();
        if (!doctor_boot_spawned_) {
            doctor_boot_spawned_ = true;
            // Best-effort detached one-shot; the Doctor dedupes per compositor
            // session and shell startup never waits on it.
            static_cast<void>(core::spawn_doctor_boot(core::current_executable_directory()));
        }
        state_.show_bar();
        apply_bar_visibility();
        schedule_workspace_overview_prewarm();
        schedule_right_sidebar_prewarm();
        schedule_launcher_prewarm();
        const auto current_source = utilities_->load_wallpaper_source();
        if (!current_source) {
            theme_service_->ensure_safe_palette();
        }
        // Resolve the effective wallpaper per output before the first visible
        // commit. Applying the global fallback to every output first makes a
        // stale global image flash before that output's saved override.
        restore_monitor_wallpapers(current_source);
        report_restart_startup_ready();
    }

    void toggle_character() {
        ensure_sidebar_initialized(invocation_monitor_index());
        sidebar_->toggle_character();
    }

    void set_character_hair_mode(std::string_view mode_name) {
        ensure_sidebar_initialized(invocation_monitor_index());
        static_cast<void>(sidebar_->set_character_hair_mode(mode_name));
    }

    void toggle_right_sidebar() {
        toggle_right_sidebar_on_monitor(invocation_monitor_index());
    }

    void toggle_companion_widget() {
        ensure_companion();
        companion_->toggle();
    }

    void show_companion_widget() {
        ensure_companion();
        companion_->show();
    }

    void hide_companion_widget() {
        if (companion_) {
            companion_->hide();
        }
    }

    void toggle_companion_panel() {
        ensure_companion();
        companion_->toggle_demo_panel();
    }

    void ensure_companion() {
        // ThemeStyles (and the other core services) must exist before
        // any companion window maps: otherwise the first frames paint
        // with the host gtk.css window background — the restart flash.
        // Every sibling ensure_* follows this pattern; companion was
        // the one exception.
        ensure_core_initialized();
        const int monitor_index = invocation_monitor_index();
        if (companion_ && companion_monitor_index_ != monitor_index) {
            companion_.reset();
        }
        if (!companion_) {
            companion_monitor_index_ = monitor_index;
            companion_ = std::make_unique<companion::CompanionController>(application_, monitor_index);
        }
    }

    // Hotspot hover warm-up: map the sidebar invisibly (content at 1/255 alpha,
    // empty input region) so the click that follows opens instantly instead of
    // paying the ~100ms layer-surface map round-trip. A fresh surface commits
    // the empty region with its first frame, so this state is click-through.
    void warm_right_sidebar_on_monitor(int monitor_index) {
        // Never warm mid-transition: the pointer sits on the hotspot when the
        // edge is used to close, and the surface reappearing at 1/255 alpha
        // mid-slide reads as the panel blinking out. Only warm a settled,
        // fully closed sidebar.
        if (state_.right_sidebar_visible()) return;
        if (sidebar_transition_.state() != effects::TransitionState::Hidden) {
            return;
        }
        ensure_sidebar_initialized(monitor_index);
        if (sidebar_ != nullptr) sidebar_->set_surface_warm();
    }

    // Notification activation from sidebar action pills. Sender-provided
    // actions go through the server (ActionInvoked to the app); the
    // synthesized "default" key on action-less entries resolves locally
    // by focusing or launching the sending app.
    void activate_notification(
        const services::NotificationEntry& entry,
        const std::string& action_key
    ) {
        const bool offered = std::any_of(
            entry.actions.begin(),
            entry.actions.end(),
            [&action_key](const services::NotificationAction& action) {
                return action.key == action_key;
            }
        );
        if (offered && notification_server_.invoke_action(entry.id, action_key)) {
            return;
        }

        const auto entry_copy = entry;
        static_cast<void>(core::shared_task_executor().post([entry_copy] {
            activate_notification_app(entry_copy);
        }));
    }

    void toggle_right_sidebar_on_monitor(int monitor_index) {
        cancel_right_sidebar_prewarm();

        if (sidebar_ != nullptr && sidebar_monitor_index_ != monitor_index &&
            state_.right_sidebar_visible()) {
            gtk_widget_set_visible(sidebar_->get_window(), FALSE);
            if (sidebar_backdrop_ != nullptr) {
                gtk_widget_set_visible(GTK_WIDGET(sidebar_backdrop_), FALSE);
            }
            state_.set_right_sidebar_visible(false);
            sidebar_transition_.snap_hidden();
            cancel_right_sidebar_frame();
            sidebar_.reset();
            if (sidebar_backdrop_ != nullptr) {
                gtk_window_destroy(sidebar_backdrop_);
                sidebar_backdrop_ = nullptr;
            }
        }

        active_monitor_index_ = monitor_index;
        ensure_sidebar_initialized(monitor_index);
        sidebar_->cancel_prewarm();
        const bool before = state_.right_sidebar_visible();
        state_.toggle_right_sidebar();
        if (state_.right_sidebar_visible()) {
            sidebar_transition_.open();
        } else {
            sidebar_transition_.close();
        }
        sidebar_input_debug(
            "toggle_right_sidebar[monitor=", monitor_index, "]: ",
            before ? "open" : "closed",
            " -> ",
            state_.right_sidebar_visible() ? "open" : "closed"
        );
        apply_right_sidebar_visibility();
    }

    void show_osd_volume_value(double value, int monitor_index = -1) {
        if (monitor_index < 0) monitor_index = invocation_monitor_index();
        ensure_osd_overlay(monitor_index);
        osd_->show_volume(value);
    }

    void show_osd_brightness_value(double value, int monitor_index = -1) {
        if (monitor_index < 0) monitor_index = invocation_monitor_index();
        ensure_osd_overlay(monitor_index);
        osd_->show_brightness(value);
    }

    void show_osd_volume() {
        ensure_core_initialized();
        const int monitor_index = invocation_monitor_index();
        const auto state = runtime_async_state_;
        const std::uint64_t generation = state->volume_generation.fetch_add(1) + 1;
        static_cast<void>(core::shared_task_executor().post([state, generation, monitor_index] {
            std::optional<double> percent;
            if (const auto audio = services::Audio::read_default_sink()) {
                double volume = audio->volume;
                if (volume > 1.0) {
                    const auto normalized = services::Audio::set_default_sink_volume(1.0);
                    volume = normalized.success ? normalized.state.volume : 1.0;
                }
                percent = std::clamp(volume * 100.0, 0.0, 100.0);
            }

            struct Payload {
                std::shared_ptr<RuntimeAsyncState> state;
                std::uint64_t generation = 0;
                std::optional<double> percent;
                int monitor_index = 0;
            };
            g_idle_add_full(
                G_PRIORITY_DEFAULT_IDLE,
                +[](gpointer raw) -> gboolean {
                    auto* payload = static_cast<Payload*>(raw);
                    auto* owner = payload->state->owner.load();
                    if (payload->state->alive.load() && owner != nullptr &&
                        payload->state->volume_generation.load() == payload->generation &&
                        payload->percent) {
                        owner->show_osd_volume_value(
                            *payload->percent,
                            payload->monitor_index
                        );
                    }
                    return G_SOURCE_REMOVE;
                },
                new Payload{state, generation, percent, monitor_index},
                +[](gpointer raw) { delete static_cast<Payload*>(raw); }
            );
        }));
    }

    void show_osd_brightness() {
        ensure_core_initialized();
        const int monitor_index = invocation_monitor_index();
        const auto state = runtime_async_state_;
        const std::uint64_t generation = state->brightness_generation.fetch_add(1) + 1;
        static_cast<void>(core::shared_task_executor().post([state, generation, monitor_index] {
            std::optional<double> percent;
            if (const auto brightness = services::Brightness::read()) {
                percent = brightness->percent;
            }

            struct Payload {
                std::shared_ptr<RuntimeAsyncState> state;
                std::uint64_t generation = 0;
                std::optional<double> percent;
                int monitor_index = 0;
            };
            g_idle_add_full(
                G_PRIORITY_DEFAULT_IDLE,
                +[](gpointer raw) -> gboolean {
                    auto* payload = static_cast<Payload*>(raw);
                    auto* owner = payload->state->owner.load();
                    if (payload->state->alive.load() && owner != nullptr &&
                        payload->state->brightness_generation.load() == payload->generation &&
                        payload->percent) {
                        owner->show_osd_brightness_value(
                            *payload->percent,
                            payload->monitor_index
                        );
                    }
                    return G_SOURCE_REMOVE;
                },
                new Payload{state, generation, percent, monitor_index},
                +[](gpointer raw) { delete static_cast<Payload*>(raw); }
            );
        }));
    }

    void toggle_bar() {
        ensure_core_initialized();
        state_.toggle_bar();
        apply_bar_visibility();
    }

    void take_screenshot_full() {
        utilities_->launch_screenshot_tool();
    }

    void take_screenshot_area() {
        utilities_->launch_screenshot_tool();
    }
    void extract_ocr_area() {
        utilities_->launch_screenshot_tool();
    }

    void launch_launcher() {
        launch_launcher_on_monitor(invocation_monitor_index());
    }

    void launch_launcher_on_monitor(int monitor_index) {
        cancel_launcher_prewarm();
        active_monitor_index_ = monitor_index;
        ensure_launcher_initialized(monitor_index);
        launcher_overlay_->toggle();
    }

    void launch_launcher_query(const std::string& query) {
        cancel_launcher_prewarm();
        const int monitor_index = invocation_monitor_index();
        active_monitor_index_ = monitor_index;
        ensure_launcher_initialized(monitor_index);
        launcher_overlay_->show_with_query(query);
    }

    [[nodiscard]] const services::WorkspaceSnapshot& workspace_snapshot_for_monitor(
        int monitor_index
    ) const {
        if (monitor_index < 0 || static_cast<std::size_t>(monitor_index) >=
                monitor_workspace_snapshots_.size()) {
            return empty_workspace_snapshot_;
        }
        const std::string connector = monitor_connector_for_index(
            gdk_display_get_default(), monitor_index
        );
        const auto& entry = monitor_workspace_snapshots_[
            static_cast<std::size_t>(monitor_index)
        ];
        if (connector.empty() || entry.connector != connector) {
            return empty_workspace_snapshot_;
        }
        return entry.snapshot;
    }

    void apply_workspace_snapshot(
        int monitor_index,
        services::WorkspaceSnapshot snapshot
    ) {
        if (monitor_index >= 0) {
            const std::size_t index = static_cast<std::size_t>(monitor_index);
            if (monitor_workspace_snapshots_.size() <= index) {
                monitor_workspace_snapshots_.resize(index + 1);
            }
            monitor_workspace_snapshots_[index].connector = monitor_connector_for_index(
                gdk_display_get_default(), monitor_index
            );
            monitor_workspace_snapshots_[index].snapshot = std::move(snapshot);
        }
        if (workspace_overview_ && overview_monitor_index_ == monitor_index) {
            workspace_overview_->set_workspace_snapshot(
                workspace_snapshot_for_monitor(monitor_index)
            );
        }
    }

    void activate_overview_workspace(int workspace_id) {
        if (workspace_id <= 0) return;
        const std::string monitor = monitor_connector_for_index(
            gdk_display_get_default(), overview_monitor_index_
        );
        static_cast<void>(realmheart::core::shared_task_executor().post(
            [workspace_id, monitor] {
                const bool activated = monitor.empty()
                    ? services::HyprlandWorkspaces::switch_to(workspace_id)
                    : services::HyprlandWorkspaces::switch_to_on_monitor(
                          workspace_id, monitor
                      );
                if (!activated) {
                    std::cerr
                        << "[WorkspaceOverview] unable to activate workspace "
                        << workspace_id << '\n';
                }
            }
        ));
    }

    void activate_overview_window(int workspace_id, std::string address) {
        if (workspace_id <= 0 || address.empty()) {
            activate_overview_workspace(workspace_id);
            return;
        }

        const std::string monitor = monitor_connector_for_index(
            gdk_display_get_default(), overview_monitor_index_
        );
        static_cast<void>(realmheart::core::shared_task_executor().post(
            [workspace_id, address = std::move(address), monitor] {
                const bool workspace_activated = monitor.empty()
                    ? services::HyprlandWorkspaces::switch_to(workspace_id)
                    : services::HyprlandWorkspaces::switch_to_on_monitor(
                          workspace_id, monitor
                      );
                if (!workspace_activated) {
                    std::cerr
                        << "[WorkspaceOverview] unable to activate workspace "
                        << workspace_id << " before focusing window " << address << '\n';
                    return;
                }
                if (services::HyprlandSession::focus_window(address)) return;

                std::cerr
                    << "[WorkspaceOverview] unable to focus window "
                    << address << " on workspace " << workspace_id;
                if (!workspace_activated) {
                    std::cerr << " (workspace activation also failed)";
                }
                std::cerr << '\n';
            }
        ));
    }

    void move_overview_window(int workspace_id, std::string address) {
        if (workspace_id <= 0 || address.empty()) return;

        static_cast<void>(realmheart::core::shared_task_executor().post(
            [workspace_id, address = std::move(address)] {
                if (services::HyprlandSession::move_window_to_workspace(
                        address,
                        workspace_id
                    )) {
                    return;
                }
                std::cerr
                    << "[WorkspaceOverview] unable to move window "
                    << address << " to workspace " << workspace_id << '\n';
            }
        ));
    }

    void ensure_workspace_overview(int monitor_index) {
        if (workspace_overview_ != nullptr && overview_monitor_index_ != monitor_index) {
            workspace_overview_->hide();
            workspace_overview_.reset();
        }
        if (workspace_overview_) return;
        overview_monitor_index_ = monitor_index;
        workspace_overview_ =
            std::make_unique<workspace::WorkspaceOverviewOverlay>(
                application_,
                [this](int workspace_id) {
                    activate_overview_workspace(workspace_id);
                },
                [this](int workspace_id, std::string address) {
                    activate_overview_window(
                        workspace_id,
                        std::move(address)
                    );
                },
                [this](int workspace_id, std::string address) {
                    move_overview_window(
                        workspace_id,
                        std::move(address)
                    );
                },
                [this](bool active) {
                    if (auto* bar = bar_for_monitor(overview_monitor_index_)) {
                        bar->set_workspace_morph_active(active);
                    }
                },
                [this](double progress) {
                    if (auto* bar = bar_for_monitor(overview_monitor_index_)) {
                        bar->set_workspace_morph_progress(progress);
                    }
                },
                monitor_index
            );
    }

    // One-time boot warmup: the overview's first open costs ~600 ms of asset
    // decode + overlay rasterization + first-surface GL pipeline warmup. Pay
    // that at boot-idle instead of on the user's first keybind press. The
    // hidden-frame warm map keeps the surface mapped-but-invisible; measured
    // idle cost is ~0.7 MB RSS and zero GPU work when not animating.
    void prewarm_workspace_overview() {
        ensure_workspace_overview(0);
        workspace_overview_->set_workspace_snapshot(
            workspace_snapshot_for_monitor(0)
        );
        workspace_overview_->prewarm();
    }

    void schedule_workspace_overview_prewarm() {
        if (workspace_overview_prewarm_id_ != 0) return;
        workspace_overview_prewarm_id_ = g_timeout_add_full(
            G_PRIORITY_LOW,
            kWorkspaceOverviewPrewarmDelayMs,
            +[](gpointer raw) -> gint {
                auto* runtime = static_cast<ShellRuntime*>(raw);
                runtime->workspace_overview_prewarm_id_ = 0;
                runtime->prewarm_workspace_overview();
                return G_SOURCE_REMOVE;
            },
            this,
            nullptr
        );
    }

    void cancel_workspace_overview_prewarm() {
        if (workspace_overview_prewarm_id_ != 0) {
            g_source_remove(workspace_overview_prewarm_id_);
            workspace_overview_prewarm_id_ = 0;
        }
    }

    // One-time boot warmup for the right sidebar: constructing the panel and
    // its fullscreen backdrop costs ~450ms on the first toggle. Build both at
    // boot-idle (mapping nothing), then map the panel once at opacity 0 for a
    // single frame tick so its first real open is as cheap as later ones.
    // The backdrop is deliberately NOT mapped - its first map is cheap and a
    // fullscreen input surface has no business appearing uninvited.
    void prewarm_right_sidebar() {
        ensure_sidebar_initialized(0);
        sidebar_->prewarm();
    }

    void schedule_right_sidebar_prewarm() {
        if (right_sidebar_prewarm_id_ != 0) return;
        right_sidebar_prewarm_id_ = g_timeout_add_full(
            G_PRIORITY_LOW,
            kRightSidebarPrewarmDelayMs,
            +[](gpointer raw) -> gint {
                auto* runtime = static_cast<ShellRuntime*>(raw);
                runtime->right_sidebar_prewarm_id_ = 0;
                runtime->prewarm_right_sidebar();
                return G_SOURCE_REMOVE;
            },
            this,
            nullptr
        );
    }

    void cancel_right_sidebar_prewarm() {
        if (right_sidebar_prewarm_id_ != 0) {
            g_source_remove(right_sidebar_prewarm_id_);
            right_sidebar_prewarm_id_ = 0;
        }
    }

    void prewarm_launcher() {
        if (launcher_overlay_ != nullptr) {
            launcher_overlay_->prewarm();
            return;
        }

        int monitor_index = invocation_monitor_index();
        if (monitor_index < 0) monitor_index = active_monitor_index_;
        ensure_launcher_initialized(monitor_index);
        launcher_overlay_->prewarm();
    }

    void schedule_launcher_prewarm() {
        if (launcher_prewarm_id_ != 0) return;
        launcher_prewarm_id_ = g_idle_add_full(
            G_PRIORITY_LOW,
            +[](gpointer raw) -> gboolean {
                auto* runtime = static_cast<ShellRuntime*>(raw);
                runtime->launcher_prewarm_id_ = 0;
                runtime->prewarm_launcher();
                return G_SOURCE_REMOVE;
            },
            this,
            nullptr
        );
    }

    void cancel_launcher_prewarm() {
        if (launcher_prewarm_id_ != 0) {
            g_source_remove(launcher_prewarm_id_);
            launcher_prewarm_id_ = 0;
        }
    }

    void toggle_workspace_overview() {
        toggle_workspace_overview_on_monitor(invocation_monitor_index());
    }

    void toggle_workspace_overview_on_monitor(int monitor_index) {
        cancel_workspace_overview_prewarm();
        ensure_core_initialized();
        active_monitor_index_ = monitor_index;
        ensure_workspace_overview(monitor_index);
        // Refresh the snapshot on every toggle so a boot-time prewarm never
        // serves stale workspace data at open time.
        workspace_overview_->set_workspace_snapshot(
            workspace_snapshot_for_monitor(monitor_index)
        );
        if (auto* bar = bar_for_monitor(monitor_index)) {
            workspace_overview_->set_morph_sources(bar->workspace_morph_sources());
        } else {
            workspace_overview_->set_morph_sources({});
        }
        workspace_overview_->toggle();
    }

    void toggle_mana_cores() {
        const int monitor_index = invocation_monitor_index();
        active_monitor_index_ = monitor_index;
        auto* invocation_bar = bar_for_monitor(monitor_index);
        if (invocation_bar == nullptr ||
            !gtk_widget_get_realized(invocation_bar->get_window())) {
            if (mana_cores_deferred_toggle_count_++ >= 10) {
                mana_cores_deferred_toggle_count_ = 0;
                std::cerr << "[ManaCores] bar not realized after retries, aborting toggle\n";
                return;
            }
            g_idle_add_full(
                G_PRIORITY_DEFAULT_IDLE,
                +[](gpointer raw) -> gboolean {
                    auto* runtime = static_cast<ShellRuntime*>(raw);
                    runtime->toggle_mana_cores();
                    return G_SOURCE_REMOVE;
                },
                this,
                nullptr
            );
            return;
        }

        mana_cores_deferred_toggle_count_ = 0;
        ensure_core_initialized();

        if (mana_cores_launch_pending_ ||
            mana_cores_restore_pending_) {
            return;
        }

        // Check if ManaCores selector is already active
        if (mana_cores_selector_ && mana_cores_selector_->is_visible()) {
            mana_cores_selector_->request_dismiss();
            // request_dismiss() triggers the animated dismiss sequence
            // (Contraction -> Slide -> dismiss_callback restores workspace/bar).
            return;
        }

        const std::string monitor_connector = monitor_connector_for_index(
            gdk_display_get_default(), monitor_index
        );
        // No active wallpaper is fine: load_wallpapers_from_library() discovers
        // ~/Pictures/Wallpapers on its own and picks index 0 when the path is empty.
        // Prefer this output's persisted override so the selector previews the
        // wallpaper that is actually visible on the monitor where it opened.
        std::string current_path = utilities_->load_wallpaper_path();
        if (!monitor_connector.empty()) {
            if (services::WallpaperService* service =
                    utilities_->get_wallpaper_service()) {
                if (const auto output_path =
                        service->load_output_path(monitor_connector)) {
                    current_path = output_path->string();
                }
            }
        }

        // Dismiss transient shell surfaces and hide the bar
        power_menu_process_.close();
        if (launcher_overlay_) launcher_overlay_->hide();
        if (workspace_overview_ && workspace_overview_->visible()) {
            workspace_overview_->hide();
        }
        if (state_.right_sidebar_visible()) {
            toggle_right_sidebar_on_monitor(
                sidebar_monitor_index_ >= 0 ? sidebar_monitor_index_ : monitor_index
            );
        }

        mana_cores_bar_was_visible_ = bar_ != nullptr && state_.bar_visible();
        if (mana_cores_bar_was_visible_) hide_all_bars();

        mana_cores_launch_pending_ = true;
        const std::uint64_t generation = ++mana_cores_launch_generation_;
        const std::uint64_t topology_generation = monitor_topology_generation_;
        const auto& monitor_workspace = workspace_snapshot_for_monitor(monitor_index);
        const int cached_workspace = monitor_workspace.available
            ? monitor_workspace.active_id
            : 0;
        const auto async_state = runtime_async_state_;

        const bool posted = core::shared_task_executor().post([
            async_state,
            generation,
            cached_workspace,
            current_path,
            monitor_index,
            monitor_connector,
            topology_generation
        ] {
            int original_workspace = cached_workspace;
            if (!monitor_connector.empty()) {
                const auto snapshot =
                    services::HyprlandWorkspaces::read_for_monitor(monitor_connector);
                if (snapshot.available) original_workspace = snapshot.active_id;
            } else if (const auto active =
                           services::HyprlandWorkspaces::active_workspace_id()) {
                original_workspace = *active;
            }

            const bool switched = original_workspace != 0 &&
                (monitor_connector.empty()
                    ? services::HyprlandWorkspaces::switch_to_named(
                          kManaCoresWorkspaceName
                      )
                    : services::HyprlandWorkspaces::switch_to_named_on_monitor(
                          kManaCoresWorkspaceName, monitor_connector
                      ));

            struct Payload {
                std::shared_ptr<RuntimeAsyncState> state;
                std::uint64_t generation = 0;
                std::string current_path;
                int original_workspace = 0;
                bool switched = false;
                int monitor_index = 0;
                std::string monitor_connector;
                std::uint64_t topology_generation = 0;
            };

            g_idle_add_full(
                G_PRIORITY_DEFAULT_IDLE,
                +[](gpointer raw) -> gboolean {
                    auto* payload = static_cast<Payload*>(raw);
                    ShellRuntime* owner = payload->state->owner.load();
                    if (payload->state->alive.load() && owner != nullptr) {
                        owner->finish_mana_cores_launch(
                            payload->generation,
                            std::move(payload->current_path),
                            payload->original_workspace,
                            payload->switched,
                            payload->monitor_index,
                            std::move(payload->monitor_connector),
                            payload->topology_generation
                        );
                    }
                    return G_SOURCE_REMOVE;
                },
                new Payload{
                    async_state,
                    generation,
                    current_path,
                    original_workspace,
                    switched,
                    monitor_index,
                    monitor_connector,
                    topology_generation,
                },
                +[](gpointer raw) { delete static_cast<Payload*>(raw); }
            );
        });

        if (!posted) {
            mana_cores_launch_pending_ = false;
            restore_mana_cores_chrome();
            std::cerr << "[ManaCores] unable to queue workspace handoff\n";
        }
    }

    void set_wallpaper(const std::string& path = {}) {
        ensure_core_initialized();
        if (mana_cores_launch_pending_ || mana_cores_restore_pending_) {
            std::cerr
                << "[ManaCores] wallpaper changes are locked during an active transaction\n";
            return;
        }
        if (path.empty()) {
            choose_wallpaper_native();
            return;
        }

        request_wallpaper(
            wallpaper::WallpaperSource(std::filesystem::path(path)),
            "Unable to set wallpaper"
        );
    }

    // BUG-2. The wallpaper backend the shell actually ended up on, and what
    // that means for the wallpaper the user picked, surfaced where they will
    // look for it instead of a log line nobody sees.
    void report_wallpaper_backend_status(
        const wallpaper::WallpaperController::BackendStatus& status
    ) {
        const std::string active =
            wallpaper::wallpaper_backend_type_name(status.active) == "native"
            ? "native renderer"
            : "GTK fallback";
        const std::string body = status.fell_back
            ? "The native wallpaper renderer is unavailable (" + status.reason +
                  "), so wallpapers are rendering through the GTK fallback. "
                  "Live wallpapers cannot play on it; still images are unaffected."
            : (status.live_wallpapers_playable
                   ? "The native renderer is active. Live wallpapers play normally."
                   : "Wallpapers are rendering through the GTK backend; live "
                     "wallpapers need the native renderer.");

        // One notification, always in the same place: a repeated fallback
        // updates this entry rather than stacking a new one each time.
        notification_server_.notify(
            "realmheart-wallpaper",
            kWallpaperBackendNotificationId,
            status.fell_back
                ? "Wallpaper renderer unavailable — using the fallback backend"
                : "Wallpaper renderer: " + active,
            body,
            8000
        );
    }

    void show_wallpaper_backend_status() {
        ensure_core_initialized();
        if (wallpaper_controller_ == nullptr) {
            std::cerr << "Wallpaper backend status is unavailable\n";
            return;
        }
        report_wallpaper_backend_status(
            wallpaper_controller_->backend_status()
        );
    }

    void switch_wallpaper_backend(const std::string& backend_name) {
        ensure_core_initialized();
        if (mana_cores_launch_pending_ || mana_cores_restore_pending_) {
            std::cerr
                << "[ManaCores] wallpaper backend changes are locked during an active transaction\n";
            return;
        }
        const auto backend = wallpaper::parse_wallpaper_backend_type(backend_name);
        if (!backend) {
            std::cerr << "Unknown wallpaper backend: " << backend_name
                      << " (expected gtk or native)\n";
            return;
        }

        const auto selected_backend = *backend;
        wallpaper_controller_->switch_backend_async(
            selected_backend,
            [this, selected_backend, backend_name](
                bool success,
                std::string error_message
            ) {
                if (!success) {
                    std::cerr << "Unable to switch wallpaper backend to "
                              << backend_name << ": " << error_message << '\n';
                    return;
                }
                requested_wallpaper_backend_ = selected_backend;
                std::cerr << "Wallpaper backend switched to " << backend_name << '\n';
            }
        );
    }

    void inject_stress_notifications(std::size_t count) {
        for (std::size_t index = 0; index < count; ++index) {
            notification_server_.notify(
                "realmheart-lifetime-stress",
                0,
                "Lifetime notification " + std::to_string(index),
                "Exercises bounded active IDs and coalesced GTK refreshes"
            );
        }
    }

    void choose_wallpaper_native() {
        GtkFileDialog* dialog = gtk_file_dialog_new();
        gtk_file_dialog_set_title(dialog, "Choose Wallpaper");

        GListModel* filters = create_image_file_filters();
        gtk_file_dialog_set_filters(dialog, filters);
        g_object_unref(filters);

        gtk_file_dialog_open(
            dialog,
            nullptr,
            nullptr,
            +[](GObject* source, GAsyncResult* result, gpointer data) {
                auto* runtime = static_cast<ShellRuntime*>(data);
                GError* error = nullptr;
                GFile* file = gtk_file_dialog_open_finish(
                    GTK_FILE_DIALOG(source),
                    result,
                    &error
                );
                if (file != nullptr) {
                    char* path = g_file_get_path(file);
                    if (path != nullptr) {
                        runtime->set_wallpaper(path);
                        g_free(path);
                    }
                    g_object_unref(file);
                } else if (error != nullptr) {
                    if (!g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED)) {
                        std::cerr << "Wallpaper picker failed: " << error->message << '\n';
                    }
                    g_error_free(error);
                }
            },
            this
        );
        g_object_unref(dialog);
    }

    void generate_theme() {
        if (const auto source = utilities_->load_wallpaper_source()) {
            generate_theme_for(*source);
        }
    }

    void start_recording() {
        const auto path = user_media_directory(G_USER_DIRECTORY_VIDEOS, "Videos") /
            "Recordings" /
            ("rec_" + std::to_string(std::time(nullptr)) + ".mp4");
        utilities_->start_recording(path.string());
    }

    void stop_recording() {
        utilities_->stop_recording();
    }

    void toggle_notes() {
        const int monitor_index = invocation_monitor_index();
        active_monitor_index_ = monitor_index;
        ensure_notes_overlay(monitor_index);
        notes_overlay_->toggle();
    }

    void ensure_lock_surfaces(
        int primary_monitor_index,
        bool session_lock_surface
    ) {
        GdkDisplay* display = gdk_display_get_default();
        const int count = std::max(monitor_count(display), 1);
        primary_monitor_index = std::clamp(primary_monitor_index, 0, count - 1);

        const bool topology_matches = lock_surface_ != nullptr &&
            lock_surface_->monitor_index() == primary_monitor_index &&
            lock_surface_->uses_session_lock() == session_lock_surface &&
            static_cast<int>(lock_mirror_surfaces_.size()) == count - 1;
        if (topology_matches) return;

        if (lock_surface_ != nullptr) lock_surface_->hide_immediately();
        for (const auto& mirror : lock_mirror_surfaces_) {
            if (mirror != nullptr) mirror->hide_immediately();
        }
        lock_mirror_surfaces_.clear();
        lock_surface_.reset();

        lock_surface_ = std::make_unique<lockscreen::LockSurface>(
            application_, primary_monitor_index, true, session_lock_surface
        );
        lock_surface_->set_unlock_started_callback([this] {
            if (session_lock_ != nullptr) return;
            for (const auto& mirror : lock_mirror_surfaces_) {
                if (mirror != nullptr) mirror->hide();
            }
        });
        lock_surface_->set_unlocked_callback([async_state = runtime_async_state_] {
            // Do not destroy/release the LockSurface synchronously from inside
            // its own animation tick. Finish the protocol teardown on the next
            // main-loop turn so advance_frame() and the current GLib source can
            // unwind first.
            g_idle_add_full(
                G_PRIORITY_DEFAULT,
                +[](gpointer data) -> gboolean {
                    auto* state = static_cast<std::shared_ptr<RuntimeAsyncState>*>(data);
                    ShellRuntime* owner = (*state)->owner.load();
                    if ((*state)->alive.load() && owner != nullptr) {
                        owner->finish_lock_unlock();
                    }
                    return G_SOURCE_REMOVE;
                },
                new std::shared_ptr<RuntimeAsyncState>(async_state),
                +[](gpointer data) {
                    delete static_cast<std::shared_ptr<RuntimeAsyncState>*>(data);
                }
            );
        });

        lock_mirror_surfaces_.reserve(static_cast<std::size_t>(count - 1));
        for (int index = 0; index < count; ++index) {
            if (index == primary_monitor_index) continue;
            lock_mirror_surfaces_.push_back(
                std::make_unique<lockscreen::LockSurface>(
                    application_, index, false, session_lock_surface
                )
            );
        }
        lock_monitor_index_ = primary_monitor_index;
    }

    [[nodiscard]] bool all_native_lock_surfaces_visible() const {
        if (lock_surface_ == nullptr || !lock_surface_->mapped()) return false;
        for (const auto& mirror : lock_mirror_surfaces_) {
            if (mirror == nullptr || !mirror->mapped()) return false;
        }
        return true;
    }

    void hide_native_lock_surfaces_immediately() {
        if (lock_surface_ != nullptr) lock_surface_->hide_immediately();
        for (const auto& mirror : lock_mirror_surfaces_) {
            if (mirror != nullptr) mirror->hide_immediately();
        }
    }

    void remember_lock_request(std::string_view request_token) {
        if (request_token.empty() || request_token == lock_request_token_) return;
        if (std::find(
                lock_waiting_tokens_.begin(),
                lock_waiting_tokens_.end(),
                request_token
            ) == lock_waiting_tokens_.end()) {
            lock_waiting_tokens_.emplace_back(request_token);
        }
    }

    void publish_lock_status(
        std::string_view request_token,
        std::string_view status
    ) {
        if (request_token.empty()) return;
        const auto it = lock_control_invocations_.find(std::string(request_token));
        if (it == lock_control_invocations_.end()) return;
        if (it->second != nullptr) {
            g_dbus_method_invocation_return_value(
                it->second,
                g_variant_new("(s)", std::string(status).c_str())
            );
            g_object_unref(it->second);
        }
        lock_control_invocations_.erase(it);
    }

    void publish_pending_lock_status(std::string_view status) {
        publish_lock_status(lock_request_token_, status);
        for (const auto& request_token : lock_waiting_tokens_) {
            publish_lock_status(request_token, status);
        }
        lock_request_token_.clear();
        lock_waiting_tokens_.clear();
    }

    void cancel_lock_surface_coverage_watch() {
        if (terminal_lock_watch_id_ != 0) {
            g_source_remove(terminal_lock_watch_id_);
            terminal_lock_watch_id_ = 0;
        }
    }

    void watch_lock_surface_coverage(
        bool terminal_state,
        std::string_view failure_reason
    ) {
        cancel_lock_surface_coverage_watch();
        if (all_lock_surfaces_mapped()) return;

        struct LockSurfaceCoverageWatch {
            std::shared_ptr<RuntimeAsyncState> state;
            gint64 deadline_us = 0;
            bool terminal_state = false;
            std::string failure_reason;
        };
        terminal_lock_watch_id_ = g_timeout_add_full(
            G_PRIORITY_DEFAULT,
            50,
            +[](gpointer raw) -> gboolean {
                auto* watch = static_cast<LockSurfaceCoverageWatch*>(raw);
                ShellRuntime* owner = watch->state->owner.load();
                if (!watch->state->alive.load() || owner == nullptr) {
                    if (owner != nullptr) owner->terminal_lock_watch_id_ = 0;
                    return G_SOURCE_REMOVE;
                }
                if (owner->all_lock_surfaces_mapped()) {
                    owner->terminal_lock_watch_id_ = 0;
                    return G_SOURCE_REMOVE;
                }
                if (g_get_monotonic_time() < watch->deadline_us) {
                    return G_SOURCE_CONTINUE;
                }
                owner->terminal_lock_watch_id_ = 0;
                if (watch->terminal_state) {
                    // This is only a best-effort external request. Its exit
                    // status is never treated as proof of lock coverage.
                    owner->session_->request_emergency_lock();
                    std::cerr << "[Lockscreen] terminal lock surfaces did not map; "
                                 "emergency lock requested, retaining the coverage watchdog\n";
                    // loginctl has no completion protocol that Realmheart can
                    // verify. Re-present and rebind the terminal surfaces before
                    // retrying the watchdog; never turn an unverified emergency
                    // request into readiness.
                    owner->show_terminal_lock_surfaces();
                } else {
                    owner->enter_terminal_lock_failure(watch->failure_reason);
                }
                return G_SOURCE_REMOVE;
            },
            new LockSurfaceCoverageWatch{
                runtime_async_state_,
                g_get_monotonic_time() +
                    static_cast<gint64>(kNativeLockReadyTimeoutMs) * 1000,
                terminal_state,
                std::string(failure_reason)
            },
            +[](gpointer raw) { delete static_cast<LockSurfaceCoverageWatch*>(raw); }
        );
    }

    void show_terminal_lock_surfaces() {
        // ext-session-lock surfaces cannot remain after their protocol object
        // is released. Rebuild them as fullscreen overlay surfaces so a failed
        // native/fallback lock still covers every output and owns keyboard
        // focus, even when the compositor submap was never established.
        release_session_lock();
        ensure_lock_surfaces(invocation_monitor_index(), false);
        if (lock_surface_ != nullptr) {
            lock_surface_->set_authentication_enabled(false);
        }
        for (const auto& mirror : lock_mirror_surfaces_) {
            if (mirror != nullptr) mirror->show();
        }
        if (lock_surface_ != nullptr) lock_surface_->show();

        watch_lock_surface_coverage(
            true,
            "terminal lock surfaces did not map"
        );
    }

    [[nodiscard]] bool all_lock_surfaces_mapped() const {
        if (lock_surface_ == nullptr || !lock_surface_->coverage_verified()) return false;
        for (const auto& mirror : lock_mirror_surfaces_) {
            if (mirror == nullptr || !mirror->coverage_verified()) return false;
        }
        return true;
    }

    void cancel_hyprlock_fallback_watchdog() {
        if (hyprlock_watch_id_ != 0) {
            g_source_remove(hyprlock_watch_id_);
            hyprlock_watch_id_ = 0;
        }
        const pid_t pid = std::exchange(
            hyprlock_fallback_pid_,
            static_cast<pid_t>(-1)
        );
        if (pid <= 0) return;

        errno = 0;
        const bool running = ::kill(pid, 0) == 0 || errno == EPERM;
        if (running) static_cast<void>(::kill(pid, SIGTERM));

        int status = 0;
        pid_t waited = -1;
        do {
            waited = ::waitpid(pid, &status, WNOHANG);
        } while (waited < 0 && errno == EINTR);
        if (waited == 0) {
            static_cast<void>(::kill(pid, SIGKILL));
            do {
                waited = ::waitpid(pid, &status, 0);
            } while (waited < 0 && errno == EINTR);
        }
    }

    void finish_hyprlock_fallback(int status) {
        if (lock_failure_terminal_) return;
        // hyprlock's successful exit is not an authentication result: its
        // documented SIGUSR1 handler exits with status 0 after unlocking.
        // There is no authenticated completion protocol we can consume here,
        // so every child exit remains terminal and fail-closed.
        enter_terminal_lock_failure(
            WIFEXITED(status) && WEXITSTATUS(status) == 0
                ? "hyprlock fallback exited without a verifiable authentication result"
                : "unexpected hyprlock fallback exit"
        );
    }

    void release_session_lock() {
        if (session_lock_ == nullptr) return;
        const bool was_locked = session_lock_locked_ ||
            gtk_session_lock_instance_is_locked(session_lock_);
        if (was_locked) {
            session_lock_unlocking_ = true;
            gtk_session_lock_instance_unlock(session_lock_);
            session_lock_unlocking_ = false;
        }
        g_signal_handlers_disconnect_by_data(session_lock_, this);
        g_object_unref(session_lock_);
        session_lock_ = nullptr;
        session_lock_locked_ = false;
        session_lock_unlocking_ = false;
        lock_mirror_surfaces_.clear();
        lock_surface_.reset();
        lock_monitor_index_ = -1;
    }

    void session_lock_failed() {
        if (session_lock_ == nullptr || session_lock_locked_) return;
        const auto async_state = runtime_async_state_;
        g_idle_add_full(
            G_PRIORITY_DEFAULT,
            +[](gpointer data) -> gboolean {
                auto* state = static_cast<std::shared_ptr<RuntimeAsyncState>*>(data);
                ShellRuntime* owner = (*state)->owner.load();
                if ((*state)->alive.load() && owner != nullptr &&
                    owner->session_lock_ != nullptr &&
                    !owner->session_lock_locked_) {
                    owner->release_session_lock();
                    owner->fallback_to_hyprlock(
                        "compositor refused the native session lock"
                    );
                }
                return G_SOURCE_REMOVE;
            },
            new std::shared_ptr<RuntimeAsyncState>(async_state),
            +[](gpointer data) {
                delete static_cast<std::shared_ptr<RuntimeAsyncState>*>(data);
            }
        );
    }

    void session_lock_locked() {
        if (session_lock_ == nullptr || lock_failure_terminal_) return;
        session_lock_locked_ = true;
        publish_pending_lock_status(kNativeLockReadyStatus);
    }

    void session_lock_unlocked() {
        if (session_lock_unlocking_ || lock_failure_terminal_) return;
        enter_terminal_lock_failure("native session lock ended unexpectedly");
    }

    bool begin_session_lock() {
        if (!gtk_session_lock_is_supported()) return false;
        session_lock_ = gtk_session_lock_instance_new();
        if (session_lock_ == nullptr) return false;
        g_signal_connect(
            session_lock_,
            "locked",
            G_CALLBACK(+[](GtkSessionLockInstance*, gpointer data) {
                static_cast<ShellRuntime*>(data)->session_lock_locked();
            }),
            this
        );
        g_signal_connect(
            session_lock_,
            "failed",
            G_CALLBACK(+[](GtkSessionLockInstance*, gpointer data) {
                static_cast<ShellRuntime*>(data)->session_lock_failed();
            }),
            this
        );
        g_signal_connect(
            session_lock_,
            "unlocked",
            G_CALLBACK(+[](GtkSessionLockInstance*, gpointer data) {
                static_cast<ShellRuntime*>(data)->session_lock_unlocked();
            }),
            this
        );
        if (!gtk_session_lock_instance_lock(session_lock_)) {
            release_session_lock();
            return false;
        }
        if (session_lock_ == nullptr) return false;

        GdkDisplay* display = gdk_display_get_default();
        const int count = std::max(monitor_count(display), 1);
        if (lock_surface_ == nullptr ||
            !lock_surface_->uses_session_lock() ||
            static_cast<int>(lock_mirror_surfaces_.size()) != count - 1) {
            release_session_lock();
            return false;
        }
        GListModel* monitors = gdk_display_get_monitors(display);
        if (monitors == nullptr ||
            g_list_model_get_n_items(monitors) < static_cast<guint>(count)) {
            release_session_lock();
            return false;
        }
        const auto monitor_at = [monitors](int index) -> GdkMonitor* {
            if (index < 0 || static_cast<guint>(index) >=
                g_list_model_get_n_items(monitors)) {
                return nullptr;
            }
            return GDK_MONITOR(g_list_model_get_item(
                monitors,
                static_cast<guint>(index)
            ));
        };
        GdkMonitor* primary_monitor = monitor_at(lock_surface_->monitor_index());
        if (primary_monitor == nullptr) {
            release_session_lock();
            return false;
        }
        gtk_session_lock_instance_assign_window_to_monitor(
            session_lock_,
            lock_surface_->window(),
            primary_monitor
        );
        g_object_unref(primary_monitor);
        int mirror_index = 0;
        for (int index = 0; index < count; ++index) {
            if (index == lock_surface_->monitor_index()) continue;
            auto& mirror = lock_mirror_surfaces_[static_cast<std::size_t>(mirror_index++)];
            GdkMonitor* monitor = monitor_at(index);
            if (monitor == nullptr) {
                release_session_lock();
                return false;
            }
            gtk_session_lock_instance_assign_window_to_monitor(
                session_lock_,
                mirror->window(),
                monitor
            );
            g_object_unref(monitor);
        }
        return true;
    }

    void enter_terminal_lock_failure(std::string_view reason) {
        // The lock submap and any isolated workspaces are deliberately kept in
        // place. Restoring the desktop after both native lock and hyprlock
        // failed would turn an operational failure into a fail-open boundary.
        lock_choreography_pending_ = false;
        lock_hyprlock_fallback_active_ = true;
        lock_failure_terminal_ = true;
        ++lock_choreography_generation_;
        publish_pending_lock_status(kLockFailureStatus);
        cancel_hyprlock_fallback_watchdog();
        hide_all_bars();
        show_terminal_lock_surfaces();
        std::cerr << "[Lockscreen] terminal fail-closed lock state: " << reason
                  << "\n";
    }

    void fallback_to_hyprlock(std::string_view reason) {
        if (lock_hyprlock_fallback_active_ || lock_failure_terminal_) return;
        if (session_lock_locked_) {
            enter_terminal_lock_failure("native session lock cannot be replaced after lock");
            return;
        }
        lock_hyprlock_fallback_active_ = true;
        lock_choreography_pending_ = false;
        ++lock_choreography_generation_;
        publish_pending_lock_status(kLockFailureStatus);
        std::cerr << "[Lockscreen] " << reason
                  << "; falling back to hyprlock\n";
        if (session_lock_ != nullptr && !session_lock_locked_) {
            release_session_lock();
        }
        // Keep shell chrome hidden for the complete fallback lifetime; a
        // transparent lock surface must never reveal a normal bar during a
        // failed native-lock transition or a monitor rebuild.
        hide_all_bars();
        // Keep a Realmheart-owned exclusive surface visible while the legacy
        // fallback starts. Hyprlock has no authenticated readiness signal, so
        // its liveness must never be the event that uncovers the desktop.
        ensure_lock_surfaces(invocation_monitor_index(), false);
        for (const auto& mirror : lock_mirror_surfaces_) {
            if (mirror != nullptr) mirror->show();
        }
        if (lock_surface_ != nullptr) lock_surface_->show();
        watch_lock_surface_coverage(
            false,
            "hyprlock fallback lock surfaces failed to map after startup"
        );
        const auto fallback_pid = session_->fallback_lock_tracked();
        if (!fallback_pid) {
            std::cerr << "[Lockscreen] unable to launch hyprlock fallback\n";
            enter_terminal_lock_failure("native lock and hyprlock fallback are unavailable");
            return;
        }
        hyprlock_fallback_pid_ = *fallback_pid;

        struct HyprlockWatch {
            std::shared_ptr<RuntimeAsyncState> state;
            pid_t pid = -1;
            gint64 startup_deadline_us = 0;
            gint64 kill_deadline_us = 0;
            bool terminating = false;
        };
        hyprlock_watch_id_ = g_timeout_add_full(
            G_PRIORITY_DEFAULT,
            50,
            +[](gpointer raw) -> gboolean {
                auto* watch = static_cast<HyprlockWatch*>(raw);
                ShellRuntime* owner = watch->state->owner.load();
                if (!watch->state->alive.load() || owner == nullptr) {
                    return G_SOURCE_REMOVE;
                }
                int status = 0;
                const pid_t waited = ::waitpid(watch->pid, &status, WNOHANG);
                if (waited == watch->pid) {
                    owner->hyprlock_fallback_pid_ = -1;
                    owner->hyprlock_watch_id_ = 0;
                    owner->finish_hyprlock_fallback(status);
                    return G_SOURCE_REMOVE;
                }
                if (waited < 0 && errno != EINTR) {
                    owner->hyprlock_fallback_pid_ = -1;
                    owner->hyprlock_watch_id_ = 0;
                    owner->enter_terminal_lock_failure(
                        "hyprlock fallback process could not be monitored"
                    );
                    return G_SOURCE_REMOVE;
                }
                const gint64 now_us = g_get_monotonic_time();
                if (!watch->terminating && now_us >= watch->startup_deadline_us) {
                    static_cast<void>(::kill(watch->pid, SIGTERM));
                    watch->terminating = true;
                    watch->kill_deadline_us = now_us + 1000000;
                    owner->enter_terminal_lock_failure(
                        "hyprlock fallback exposed no authenticated readiness signal"
                    );
                    return G_SOURCE_REMOVE;
                } else if (watch->terminating && now_us >= watch->kill_deadline_us) {
                    static_cast<void>(::kill(watch->pid, SIGKILL));
                    watch->kill_deadline_us = now_us + 1000000;
                }
                return G_SOURCE_CONTINUE;
            },
            new HyprlockWatch{
                runtime_async_state_,
                *fallback_pid,
                g_get_monotonic_time() +
                    static_cast<gint64>(kNativeLockReadyTimeoutMs) * 1000,
                0,
                false
            },
            +[](gpointer raw) { delete static_cast<HyprlockWatch*>(raw); }
        );
    }

    void lock_session(std::string_view request_token = {}) {
        // Ignore re-entry while already locked (SUPER+L while locked must not
        // toggle back to the desktop).
        if (lock_failure_terminal_) {
            publish_lock_status(request_token, kLockFailureStatus);
            return;
        }
        if (lock_hyprlock_fallback_active_) {
            publish_lock_status(request_token, kLockFailureStatus);
            return;
        }
        if (lock_choreography_pending_ ||
            (session_lock_ != nullptr && !session_lock_locked_)) {
            remember_lock_request(request_token);
            return;
        }
        if (lock_surface_ != nullptr && lock_surface_->visible()) {
            publish_lock_status(request_token, kNativeLockReadyStatus);
            return;
        }

        lock_request_token_ = request_token;
        lock_waiting_tokens_.clear();
        lock_choreography_bar_was_visible_ =
            bar_ != nullptr && state_.bar_visible();
        if (lock_choreography_bar_was_visible_) hide_all_bars();

        const int primary_monitor_index = invocation_monitor_index();
        if (!gtk_session_lock_is_supported()) {
            // A layer-shell window cannot satisfy hypridle's lock-notify
            // barrier. Jail compositor binds first, then use the explicit
            // tracked hyprlock fallback rather than pretending native lock is
            // ready.
            ensure_lock_surfaces(primary_monitor_index, false);
        } else {
            ensure_lock_surfaces(primary_monitor_index, true);
        }

        // Lock choreography (mana-core style): every output moves to its own
        // empty named workspace, then a Broken Seal surface is mapped on every
        // monitor. Only the invoking monitor owns password input; the others
        // are visual mirrors, so the custom lockscreen stays Realmheart-native
        // without competing exclusive keyboard grabs.
        lock_choreography_pending_ = true;
        hide_native_lock_surfaces_immediately();

        // Jail compositor binds BEFORE anything else: from this instant,
        // SUPER+num and friends cannot move focus to a workspace with real
        // windows. The interactive layer-shell surface receives password input.
        if (!services::HyprlandWorkspaces::set_submap(kLockSubmapName)) {
            enter_terminal_lock_failure("unable to activate compositor lock submap");
            return;
        }
        lock_jail_established_ = true;
        if (!gtk_session_lock_is_supported()) {
            fallback_to_hyprlock("native session lock protocol is unavailable");
            return;
        }
        if (!begin_session_lock()) {
            fallback_to_hyprlock("unable to establish native session lock");
            return;
        }

        GdkDisplay* display = gdk_display_get_default();
        const int count = std::max(monitor_count(display), 1);
        std::vector<std::string> connectors;
        connectors.reserve(static_cast<std::size_t>(count));
        for (int index = 0; index < count; ++index) {
            connectors.push_back(monitor_connector_for_index(display, index));
        }

        const std::uint64_t generation = ++lock_choreography_generation_;
        const auto async_state = runtime_async_state_;
        const bool posted = core::shared_task_executor().post([
            async_state,
            generation,
            connectors = std::move(connectors)
        ]() mutable {
            bool switched = true;
            std::vector<LockRestorePoint> restore_points;
            restore_points.reserve(connectors.size());

            for (std::size_t index = 0; index < connectors.size(); ++index) {
                const std::string& connector = connectors[index];
                int original_workspace = 0;

                if (!connector.empty()) {
                    const auto snapshot =
                        services::HyprlandWorkspaces::read_for_monitor(connector);
                    if (snapshot.available) original_workspace = snapshot.active_id;
                } else if (connectors.size() == 1) {
                    original_workspace =
                        services::HyprlandWorkspaces::active_workspace_id().value_or(0);
                }

                restore_points.push_back({connector, original_workspace});
                if (original_workspace <= 0) {
                    switched = false;
                    continue;
                }

                const std::string workspace_name = connectors.size() == 1
                    ? std::string{kLockWorkspaceName}
                    : std::string{kLockWorkspaceName} + "-" +
                        std::to_string(index);
                const bool ok = connector.empty()
                    ? services::HyprlandWorkspaces::switch_to_named(workspace_name)
                    : services::HyprlandWorkspaces::switch_to_named_on_monitor(
                          workspace_name, connector
                      );
                switched = switched && ok;
            }

            struct Payload {
                std::shared_ptr<RuntimeAsyncState> state;
                std::uint64_t generation = 0;
                bool switched = false;
                std::vector<LockRestorePoint> restore_points;
            };
            g_idle_add_full(
                G_PRIORITY_DEFAULT_IDLE,
                +[](gpointer raw) -> gboolean {
                    auto* payload = static_cast<Payload*>(raw);
                    ShellRuntime* owner = payload->state->owner.load();
                    if (payload->state->alive.load() && owner != nullptr) {
                        owner->finish_lock_choreography(
                            payload->generation,
                            payload->switched,
                            std::move(payload->restore_points)
                        );
                    }
                    return G_SOURCE_REMOVE;
                },
                new Payload{
                    async_state,
                    generation,
                    switched,
                    std::move(restore_points)
                },
                +[](gpointer raw) { delete static_cast<Payload*>(raw); }
            );
        });

        if (!posted) {
            lock_choreography_pending_ = false;
            fallback_to_hyprlock("unable to queue multi-monitor lock choreography");
        }
    }

    void finish_lock_choreography(
        std::uint64_t generation,
        bool switched,
        std::vector<LockRestorePoint> restore_points
    ) {
        if (generation != lock_choreography_generation_) return;
        lock_choreography_pending_ = false;
        lock_choreography_switched_ = switched;
        lock_restore_points_ = std::move(restore_points);

        if (lock_topology_dirty_) {
            fallback_to_hyprlock(
                "monitor topology changed during Broken Seal lock choreography"
            );
            return;
        }

        if (!switched) {
            fallback_to_hyprlock("unable to isolate every monitor workspace");
            return;
        }

        // No compositor blur by design: every output now shows an empty lock
        // workspace over its wallpaper. Map mirrors first, then the interactive
        // surface last so keyboard focus deterministically lands there.
        for (const auto& mirror : lock_mirror_surfaces_) {
            if (mirror != nullptr) mirror->show();
        }
        if (lock_surface_ != nullptr) lock_surface_->show();

        const auto async_state = runtime_async_state_;
        const std::uint64_t fallback_generation = generation;
        struct LockVisibilityWatch {
            std::shared_ptr<RuntimeAsyncState> state;
            std::uint64_t generation = 0;
            gint64 deadline_us = 0;
        };
        g_timeout_add(50, +[](gpointer raw) -> gboolean {
            auto* payload = static_cast<LockVisibilityWatch*>(raw);
            ShellRuntime* owner = payload->state->owner.load();
            if (!payload->state->alive.load() || owner == nullptr ||
                owner->lock_choreography_generation_ != payload->generation) {
                delete payload;
                return G_SOURCE_REMOVE;
            }
            if (owner->session_lock_ != nullptr &&
                gtk_session_lock_instance_is_locked(owner->session_lock_)) {
                owner->session_lock_locked_ = true;
                owner->publish_pending_lock_status(kNativeLockReadyStatus);
                delete payload;
                return G_SOURCE_REMOVE;
            }
            if (g_get_monotonic_time() < payload->deadline_us) {
                return G_SOURCE_CONTINUE;
            }
            owner->fallback_to_hyprlock(
                "one or more Broken Seal monitor surfaces failed to map"
            );
            delete payload;
            return G_SOURCE_REMOVE;
        }, new LockVisibilityWatch{
            async_state,
            fallback_generation,
            g_get_monotonic_time() +
                static_cast<gint64>(kNativeLockReadyTimeoutMs) * 1000
        });
    }

    void finish_lock_unlock() {
        cancel_lock_surface_coverage_watch();
        cancel_hyprlock_fallback_watchdog();
        if (lock_failure_terminal_) return;

        // Invalidate the post-map visibility watchdog before restoring the
        // desktop. Otherwise a fast native unlock can leave that stale timer
        // observing hidden lock surfaces and relock the now-unlocked session.
        ++lock_choreography_generation_;

        // Reverse choreography: release the compositor-owned session-lock
        // windows first, then binds return, then each monitor goes back to the
        // workspace it owned before locking.
        if (session_lock_ != nullptr) {
            release_session_lock();
        } else {
            for (const auto& mirror : lock_mirror_surfaces_) {
                if (mirror != nullptr) mirror->hide_immediately();
            }
        }
        if (!services::HyprlandWorkspaces::set_submap("reset")) {
            // Never restore normal workspaces while the compositor remains in
            // the lock submap. A second fallback would recurse when the
            // compositor or hyprlock is unavailable, so retain the jailed
            // state permanently instead.
            std::cerr << "[Lockscreen] unable to restore compositor binds after unlock\n";
            enter_terminal_lock_failure("compositor bind-map reset failed after unlock");
            return;
        }
        lock_jail_established_ = false;

        // Restore every monitor for which we captured an original workspace.
        // This is intentionally independent of the aggregate `switched` flag:
        // if one output failed to enter its lock workspace after another one
        // succeeded, the successful output still has to be restored.
        for (const auto& restore : lock_restore_points_) {
            if (restore.workspace_id <= 0) continue;
            if (!restore.connector.empty()) {
                services::HyprlandWorkspaces::switch_to_on_monitor(
                    restore.workspace_id, restore.connector
                );
            } else {
                services::HyprlandWorkspaces::switch_to(restore.workspace_id);
            }
        }
        lock_restore_points_.clear();

        if (lock_choreography_bar_was_visible_ && state_.bar_visible()) {
            present_all_bars();
        }
        lock_choreography_pending_ = false;
        lock_choreography_switched_ = false;
        lock_choreography_bar_was_visible_ = false;
        lock_hyprlock_fallback_active_ = false;

        // If the monitor model changed while Broken Seal was active, its old
        // wl_output-bound surfaces are intentionally kept alive until the
        // fallback/unlock completes. Drop them now so the next lock rebuilds
        // against the new topology instead of reusing stale output bindings.
        if (lock_topology_dirty_) {
            hide_native_lock_surfaces_immediately();
            lock_mirror_surfaces_.clear();
            lock_surface_.reset();
            lock_monitor_index_ = -1;
            lock_topology_dirty_ = false;
        }
    }

    void open_logout_menu(
        double origin_x = 24.0 / 1920.0,
        double origin_y = 1048.0 / 1080.0
    ) {
        power_menu_process_.toggle(invocation_monitor_index(), origin_x, origin_y);
    }

    void open_logout_menu_on_monitor(
        int monitor_index,
        double origin_x,
        double origin_y
    ) {
        active_monitor_index_ = monitor_index;
        power_menu_process_.toggle(monitor_index, origin_x, origin_y);
    }

    void quit() {
        g_application_quit(G_APPLICATION(application_));
    }

    void restart() {
        const auto backend = wallpaper_controller_ != nullptr
            ? wallpaper_controller_->active_backend()
            : requested_wallpaper_backend_;
        const std::string executable = current_executable_path();
        if (executable.empty()) {
            std::cerr << "Unable to restart Realmheart: /proc/self/exe could not be resolved: "
                      << std::strerror(errno) << '\n';
            return;
        }

        const std::string old_pid = std::to_string(::getpid());
        const std::string backend_name(
            wallpaper::wallpaper_backend_type_name(backend)
        );

        int handoff_socket[2] = {-1, -1};
        if (::socketpair(
                AF_UNIX,
                SOCK_STREAM | SOCK_CLOEXEC,
                0,
                handoff_socket
            ) != 0) {
            std::cerr << "Unable to restart Realmheart: socketpair failed: "
                      << std::strerror(errno) << '\n';
            return;
        }

        const pid_t helper = ::fork();
        if (helper < 0) {
            ::close(handoff_socket[0]);
            ::close(handoff_socket[1]);
            std::cerr << "Unable to restart Realmheart: fork failed: "
                      << std::strerror(errno) << '\n';
            return;
        }
        if (helper == 0) {
            ::close(handoff_socket[0]);
            if (handoff_socket[1] != core::restart_handshake::kInheritedFd) {
                if (::dup2(
                        handoff_socket[1],
                        core::restart_handshake::kInheritedFd
                    ) < 0) {
                    _exit(127);
                }
                ::close(handoff_socket[1]);
            }
            int descriptor_flags = ::fcntl(
                core::restart_handshake::kInheritedFd,
                F_GETFD
            );
            if (descriptor_flags < 0 || ::fcntl(
                    core::restart_handshake::kInheritedFd,
                    F_SETFD,
                    descriptor_flags & ~FD_CLOEXEC
                ) < 0) {
                _exit(127);
            }
            static_cast<void>(::setsid());
            const std::string handoff_fd = std::to_string(
                core::restart_handshake::kInheritedFd
            );
            ::execl(
                executable.c_str(),
                executable.c_str(),
                "--restart-helper",
                old_pid.c_str(),
                backend_name.c_str(),
                handoff_fd.c_str(),
                static_cast<char*>(nullptr)
            );
            const int exec_error = errno;
            static_cast<void>(core::restart_handshake::send_message(
                core::restart_handshake::kInheritedFd,
                core::restart_handshake::MessageType::Failure,
                exec_error
            ));
            _exit(127);
        }

        ::close(handoff_socket[1]);
        core::restart_handshake::Message helper_message;
        if (!core::restart_handshake::wait_for_message(
                handoff_socket[0],
                helper_message,
                1000
            ) || helper_message.type !=
                core::restart_handshake::MessageType::HelperReady) {
            const int handshake_error = errno != 0 ? errno : EPROTO;
            std::cerr << "Unable to start Realmheart restart helper: "
                      << std::strerror(handshake_error) << '\n';
            static_cast<void>(::kill(helper, SIGKILL));
            int status = 0;
            while (::waitpid(helper, &status, 0) < 0 && errno == EINTR) {
            }
            ::close(handoff_socket[0]);
            return;
        }

        restart_handoff_fd_ = handoff_socket[0];
        restart_helper_pid_ = helper;
        restart_backend_name_ = backend_name;
        g_application_quit(G_APPLICATION(application_));
    }

private:
    void request_now_playing_refresh() {
        const auto state = now_playing_async_state_;
        if (state->refresh_in_flight.exchange(true)) {
            state->refresh_pending = true;
            return;
        }

        const std::uint64_t generation = state->generation.fetch_add(1) + 1;
        const auto service = media_;
        const bool queued = core::shared_task_executor().post(
            [state, service, generation] {
                if (!state->alive.load() || !service) {
                    state->refresh_in_flight = false;
                    return;
                }
                auto info = service->get_current_media();

                struct Payload {
                    std::shared_ptr<NowPlayingAsyncState> state;
                    std::uint64_t generation = 0;
                    std::optional<services::MediaInfo> info;
                };

                g_idle_add_full(
                    G_PRIORITY_DEFAULT_IDLE,
                    +[](gpointer raw) -> gboolean {
                        auto* payload = static_cast<Payload*>(raw);
                        auto& state = *payload->state;
                        ShellRuntime* owner = state.owner.load();
                        if (state.alive.load() &&
                            state.generation.load() == payload->generation &&
                            owner != nullptr) {
                            owner->apply_now_playing_media(std::move(payload->info));
                        }

                        state.refresh_in_flight = false;
                        if (state.alive.load() && owner != nullptr &&
                            state.refresh_pending.exchange(false)) {
                            owner->request_now_playing_refresh();
                        }
                        return G_SOURCE_REMOVE;
                    },
                    new Payload{state, generation, std::move(info)},
                    +[](gpointer raw) { delete static_cast<Payload*>(raw); }
                );
            }
        );
        if (!queued) state->refresh_in_flight = false;
    }

    void start_now_playing_monitor() {
        if (now_playing_monitor_started_) return;
        now_playing_subscription_ = media_->subscribe([state = now_playing_async_state_] {
            ShellRuntime* owner = state->owner.load();
            if (!state->alive.load() || owner == nullptr) return;
            owner->request_now_playing_refresh();
        });
        now_playing_monitor_started_ = media_->signal_monitor_active();
        if (now_playing_monitor_started_) {
            now_playing_monitor_retry_attempts_ = 0;
        } else {
            schedule_now_playing_monitor_retry();
        }
        request_now_playing_refresh();
    }

    void schedule_now_playing_monitor_retry() {
        if (now_playing_monitor_retry_id_ != 0 ||
            now_playing_monitor_retry_attempts_ >= 5) {
            return;
        }
        const guint delay_ms = std::min(
            8000U,
            1000U << std::min(now_playing_monitor_retry_attempts_, 3U)
        );
        now_playing_monitor_retry_id_ = g_timeout_add_full(
            G_PRIORITY_DEFAULT,
            delay_ms,
            +[](gpointer raw) -> gboolean {
                auto* self = static_cast<ShellRuntime*>(raw);
                self->now_playing_monitor_retry_id_ = 0;
                if (!self->now_playing_async_state_->alive.load()) {
                    return G_SOURCE_REMOVE;
                }
                ++self->now_playing_monitor_retry_attempts_;
                self->now_playing_monitor_started_ = false;
                self->start_now_playing_monitor();
                if (!self->now_playing_monitor_started_) {
                    self->schedule_now_playing_monitor_retry();
                }
                return G_SOURCE_REMOVE;
            },
            this,
            nullptr
        );
    }

    void apply_now_playing_media(std::optional<services::MediaInfo> info) {
        std::string identity;
        if (info) {
            identity.reserve(
                info->player_bus_name.size() + info->track_id.size() +
                info->title.size() + info->artist.size() + info->album.size() + 8
            );
            identity.append(info->player_bus_name);
            identity.push_back('\x1f');
            if (!info->track_id.empty()) {
                identity.append("track:");
                identity.append(info->track_id);
            } else if (!info->title.empty() || !info->artist.empty() ||
                       !info->album.empty()) {
                // Some browser bridges omit mpris:trackid. Fall back to stable
                // metadata, but deliberately ignore artwork and playback state
                // so late artwork loads and pause/resume cannot duplicate a toast.
                identity.append("metadata:");
                identity.append(info->title);
                identity.push_back('\x1f');
                identity.append(info->artist);
                identity.push_back('\x1f');
                identity.append(info->album);
            } else {
                identity.clear();
            }
        }

        if (!now_playing_seeded_) {
            now_playing_seeded_ = true;
            last_now_playing_identity_ = std::move(identity);
            return;
        }

        if (identity.empty()) {
            last_now_playing_identity_.clear();
            return;
        }
        if (identity == last_now_playing_identity_) return;

        last_now_playing_identity_ = std::move(identity);
        if (!info) return;
        ensure_now_playing_overlay(invocation_monitor_index());
        const std::string title = info->title.empty()
            ? "Unknown track"
            : info->title;
        const std::string artist = info->artist.empty() ? info->album : info->artist;
        now_playing_->show(title, artist);
    }

    void finish_mana_cores_launch(
        std::uint64_t generation,
        std::string current_path,
        int original_workspace,
        bool switched,
        int monitor_index,
        std::string monitor_connector,
        std::uint64_t topology_generation
    ) {
        if (generation != mana_cores_launch_generation_) return;
        mana_cores_launch_pending_ = false;

        const std::string current_connector = monitor_connector_for_index(
            gdk_display_get_default(), monitor_index
        );
        if (topology_generation != monitor_topology_generation_ ||
            monitor_connector.empty() || current_connector != monitor_connector) {
            std::cerr << "[ManaCores] monitor topology changed before presentation; aborting launch\n";
            if (switched) {
                mana_cores_restore_workspace_id_ = original_workspace;
                mana_cores_restore_monitor_connector_ = std::move(monitor_connector);
                restore_mana_cores_workspace();
            } else {
                restore_mana_cores_chrome();
            }
            return;
        }

        if (!switched) {
            restore_mana_cores_chrome();
            std::cerr << "[ManaCores] unable to enter the empty ManaCores workspace\n";
            return;
        }

        // Create and present the ManaCores selector
        if (!mana_cores_selector_) {
            mana_cores_selector_ = std::make_unique<realmheart::mana_core::ManaCoresSelector>();
        }
        const wallpaper::WallpaperOutputTarget wallpaper_target{
            monitor_index,
            monitor_connector
        };
        // Set dismiss callback to restore workspace + bar when selector closes.
        // Keep the connector in wallpaper_target before moving our local copy
        // into the dismiss callback.
        mana_cores_selector_->set_dismiss_callback([
            this,
            original_workspace,
            monitor_connector = std::move(monitor_connector)
        ] {
            handle_mana_cores_dismiss(original_workspace, monitor_connector);
        });
        mana_cores_selector_->set_apply_prepare_callback([
            this, wallpaper_target, topology_generation
        ](const std::string& path, mana_core::ApplyCompletion completion) {
            if (monitor_topology_generation_ != topology_generation ||
                monitor_connector_for_index(
                    gdk_display_get_default(), wallpaper_target.monitor_index
                ) != wallpaper_target.connector) {
                completion(false, "wallpaper output changed during preparation");
                return;
            }
            if (!wallpaper_controller_) {
                completion(false, "wallpaper controller is unavailable");
                return;
            }
            wallpaper_controller_->prepare_wallpaper_for_output_async(
                wallpaper::WallpaperSource(std::filesystem::path(path)),
                wallpaper_target,
                [this, wallpaper_target, topology_generation,
                 completion = std::move(completion)](
                    bool prepared,
                    std::string error
                ) mutable {
                    if (!prepared) {
                        completion(false, std::move(error));
                        return;
                    }
                    if (monitor_topology_generation_ != topology_generation ||
                        monitor_connector_for_index(
                            gdk_display_get_default(), wallpaper_target.monitor_index
                        ) != wallpaper_target.connector) {
                        if (wallpaper_controller_) {
                            wallpaper_controller_->discard_prepared_wallpaper();
                        }
                        completion(false, "wallpaper output changed during preparation");
                        return;
                    }
                    completion(true, {});
                }
            );
        });
        mana_cores_selector_->set_apply_abort_callback([this] {
            if (wallpaper_controller_) {
                wallpaper_controller_->discard_prepared_wallpaper();
            }
        });
        // Set apply callback to commit the selected wallpaper only to the
        // output that owns this Mana Cores session. The selector is a
        // monitor-local surface; applying from monitor A must never mutate
        // monitor B's wallpaper.
        mana_cores_selector_->set_apply_callback([
            this, wallpaper_target, topology_generation
        ](const std::string& path, mana_core::ApplyCompletion completion) {
            if (monitor_topology_generation_ != topology_generation ||
                monitor_connector_for_index(
                    gdk_display_get_default(), wallpaper_target.monitor_index
                ) != wallpaper_target.connector) {
                std::cerr << "[ManaCores] refusing wallpaper apply for stale monitor target\n";
                if (wallpaper_controller_) {
                    wallpaper_controller_->discard_prepared_wallpaper();
                }
                completion(false, "wallpaper output changed before commit");
                return;
            }
            if (!wallpaper_controller_) {
                completion(false, "wallpaper controller is unavailable");
                return;
            }
            {
                const auto utilities = utilities_;
                const std::optional<wallpaper::WallpaperSource> previous_source =
                    [&utilities, wallpaper_target]() ->
                        std::optional<wallpaper::WallpaperSource> {
                        if (services::WallpaperService* service =
                                utilities->get_wallpaper_service()) {
                            if (!wallpaper_target.connector.empty()) {
                                if (const auto output_path = service->load_output_path(
                                        wallpaper_target.connector
                                    )) {
                                    return wallpaper::WallpaperSource(*output_path);
                                }
                            }
                            return service->load_source();
                        }
                        return std::optional<wallpaper::WallpaperSource>{};
                    }();
                const auto initial_prepared = std::make_shared<bool>(true);
                const auto apply_output = [
                    this, wallpaper_target, initial_prepared
                ](
                    const wallpaper::WallpaperSource& requested_source,
                    wallpaper::WallpaperTransaction::Completion callback
                ) {
                    if (wallpaper_controller_ == nullptr) {
                        callback(false, "wallpaper controller is unavailable");
                        return;
                    }
                    if (std::exchange(*initial_prepared, false)) {
                        wallpaper_controller_->commit_prepared_wallpaper_async(
                            std::move(callback)
                        );
                        return;
                    }
                    wallpaper_controller_->prepare_wallpaper_for_output_async(
                        requested_source,
                        wallpaper_target,
                        [this, callback = std::move(callback)](
                            bool prepared,
                            std::string prepare_error
                        ) mutable {
                            if (!prepared) {
                                callback(false, std::move(prepare_error));
                                return;
                            }
                            wallpaper_controller_->commit_prepared_wallpaper_async(
                                std::move(callback)
                            );
                        }
                    );
                };
                wallpaper::WallpaperTransaction::run({
                    wallpaper::WallpaperSource(std::filesystem::path(path)),
                    previous_source,
                    apply_output,
                    apply_output,
                    [utilities, wallpaper_target](
                        const wallpaper::WallpaperSource& requested_source,
                        std::string* error_message
                    ) {
                        services::WallpaperService* service =
                            utilities->get_wallpaper_service();
                        if (service == nullptr) {
                            if (error_message != nullptr) {
                                *error_message = "wallpaper service is unavailable";
                            }
                            return false;
                        }
                        if (wallpaper_target.connector.empty()) {
                            if (error_message != nullptr) {
                                *error_message =
                                    "output connector unavailable; override is not durable";
                            }
                            return false;
                        }
                        const auto requested_path = requested_source.external_path();
                        if (requested_path && service->persist_output_path(
                                wallpaper_target.connector,
                                *requested_path
                            )) {
                            return true;
                        }
                        if (error_message != nullptr) {
                            *error_message =
                                "output-specific wallpaper path could not be persisted";
                        }
                        return false;
                    },
                    [this, path, completion = std::move(completion)](
                        bool success,
                        std::string error_msg
                    ) mutable {
                        if (!success) {
                            std::cerr
                                << "[ManaCores] wallpaper transaction failed: "
                                << error_msg << "\n";
                            completion(false, std::move(error_msg));
                            return;
                        }
                        monitor_wallpaper_restore_uses_output_plan_ = true;
                        generate_theme_for(
                            wallpaper::WallpaperSource(std::filesystem::path(path))
                        );
                        completion(true, {});
                    }
                });
            }
        });

        // Use the stored application reference
        mana_cores_selector_->present(application_, monitor_index);

        // Load wallpapers from the library for the selector
        mana_cores_selector_->load_wallpapers_from_library(std::filesystem::path(current_path));
    }

    void restore_mana_cores_workspace() {
        const int workspace_id = mana_cores_restore_workspace_id_;
        const std::string monitor_connector =
            std::exchange(mana_cores_restore_monitor_connector_, {});
        mana_cores_restore_workspace_id_ = 0;
        ++mana_cores_launch_generation_;
        mana_cores_launch_pending_ = false;

        if (workspace_id <= 0) {
            mana_cores_restore_pending_ = false;
            restore_mana_cores_chrome();
            return;
        }

        mana_cores_restore_pending_ = true;
        const auto async_state = runtime_async_state_;
        const bool posted = core::shared_task_executor().post([
            async_state,
            workspace_id,
            monitor_connector
        ] {
            const bool restored = monitor_connector.empty()
                ? services::HyprlandWorkspaces::switch_to(workspace_id)
                : services::HyprlandWorkspaces::switch_to_on_monitor(
                      workspace_id, monitor_connector
                  );

            struct Payload {
                std::shared_ptr<RuntimeAsyncState> state;
                int workspace_id = 0;
                bool restored = false;
            };
            g_idle_add_full(
                G_PRIORITY_DEFAULT_IDLE,
                +[](gpointer raw) -> gboolean {
                    auto* payload = static_cast<Payload*>(raw);
                    ShellRuntime* owner = payload->state->owner.load();
                    if (payload->state->alive.load() && owner != nullptr) {
                        owner->mana_cores_restore_pending_ = false;
                        if (!payload->restored) {
                            std::cerr
                                << "[ManaCores] unable to restore workspace "
                                << payload->workspace_id << '\n';
                        }
                        owner->restore_mana_cores_chrome();
                    }
                    return G_SOURCE_REMOVE;
                },
                new Payload{async_state, workspace_id, restored},
                +[](gpointer raw) { delete static_cast<Payload*>(raw); }
            );
        });

        if (!posted) {
            mana_cores_restore_pending_ = false;
            restore_mana_cores_chrome();
        }
    }

    void restore_mana_cores_chrome() {
        if (mana_cores_bar_was_visible_ && state_.bar_visible()) {
            present_all_bars();
        }
        mana_cores_bar_was_visible_ = false;
    }

    void handle_mana_cores_dismiss(
        int original_workspace,
        const std::string& monitor_connector
    ) {
        // Restore the exact output/workspace pair that owned the selector.
        mana_cores_restore_workspace_id_ = original_workspace;
        mana_cores_restore_monitor_connector_ = monitor_connector;
        restore_mana_cores_workspace();
    }

    void restore_monitor_wallpapers(
        const std::optional<wallpaper::WallpaperSource>& global_fallback,
        bool allow_global_apply = true
    ) {
        monitor_wallpaper_restore_jobs_.clear();
        monitor_wallpaper_restore_index_ = 0;
        if (wallpaper_controller_ == nullptr) return;

        services::WallpaperService* service = utilities_->get_wallpaper_service();
        GdkDisplay* display = gdk_display_get_default();
        GListModel* monitors = display != nullptr
            ? gdk_display_get_monitors(display)
            : nullptr;
        if (monitors == nullptr) {
            monitor_wallpaper_restore_uses_output_plan_ = !allow_global_apply;
            if (allow_global_apply && global_fallback && !global_fallback->empty()) {
                request_wallpaper(*global_fallback, "Unable to restore wallpaper");
            }
            return;
        }

        std::vector<wallpaper::WallpaperStartupOutput> outputs;
        const guint count = g_list_model_get_n_items(monitors);
        outputs.reserve(count);
        for (guint index = 0; index < count; ++index) {
            const std::string connector = monitor_connector_for_index(
                display, static_cast<int>(index)
            );
            if (connector.empty()) continue;
            std::optional<wallpaper::WallpaperSource> output_source;
            if (service != nullptr) {
                if (const auto path = service->load_output_path(connector)) {
                    output_source.emplace(*path);
                }
            }
            outputs.push_back({
                wallpaper::WallpaperOutputTarget{
                    static_cast<int>(index), connector
                },
                std::move(output_source)
            });
        }
        auto startup_plan = wallpaper::make_startup_wallpaper_plan(
            outputs,
            global_fallback
        );
        monitor_wallpaper_restore_uses_output_plan_ =
            startup_plan.has_output_overrides || !allow_global_apply;
        if (!startup_plan.has_output_overrides && allow_global_apply && global_fallback &&
            !global_fallback->empty()) {
            request_wallpaper(*global_fallback, "Unable to restore wallpaper");
            return;
        }
        monitor_wallpaper_restore_jobs_ = std::move(startup_plan.jobs);
        if (allow_global_apply && global_fallback && !global_fallback->empty()) {
            generate_theme_for(*global_fallback);
        }
        restore_next_monitor_wallpaper();
    }

    void restore_next_monitor_wallpaper() {
        if (wallpaper_controller_ == nullptr ||
            monitor_wallpaper_restore_index_ >=
                monitor_wallpaper_restore_jobs_.size()) {
            monitor_wallpaper_restore_jobs_.clear();
            monitor_wallpaper_restore_index_ = 0;
            return;
        }

        const wallpaper::WallpaperStartupJob job =
            monitor_wallpaper_restore_jobs_[monitor_wallpaper_restore_index_++];
        wallpaper_controller_->prepare_wallpaper_for_output_async(
            job.source,
            job.target,
            [this, job](bool success, std::string error_message) {
                if (!success) {
                    std::cerr
                        << "Unable to restore wallpaper for output "
                        << job.target.connector << ": " << error_message << '\n';
                    restore_next_monitor_wallpaper();
                    return;
                }
                wallpaper_controller_->commit_prepared_wallpaper_async(
                    [this, job](bool commit_success, std::string commit_error) {
                        if (!commit_success) {
                            std::cerr
                                << "Unable to commit wallpaper for output "
                                << job.target.connector << ": "
                                << commit_error << '\n';
                        }
                        restore_next_monitor_wallpaper();
                    }
                );
            }
        );
    }

    using WallpaperRequestCompletion =
        std::function<void(bool, std::string)>;

    void request_wallpaper(
        const wallpaper::WallpaperSource& source,
        const char* failure_prefix,
        WallpaperRequestCompletion completion = {}
    ) {
        if (source.empty() || wallpaper_controller_ == nullptr) {
            if (completion) completion(false, "wallpaper controller is unavailable");
            return;
        }
        const auto utilities = utilities_;
        const std::optional<wallpaper::WallpaperSource> previous_source = [&utilities] {
            if (services::WallpaperService* service = utilities->get_wallpaper_service()) {
                return service->load_source();
            }
            return std::optional<wallpaper::WallpaperSource>{};
        }();
        const std::string failure_prefix_copy = failure_prefix;
        wallpaper::WallpaperTransaction::run({
            source,
            previous_source,
            [this](const wallpaper::WallpaperSource& requested_source,
                   wallpaper::WallpaperTransaction::Completion callback) {
                if (wallpaper_controller_ == nullptr) {
                    callback(false, "wallpaper controller is unavailable");
                    return;
                }
                wallpaper_controller_->set_wallpaper_async(
                    requested_source,
                    std::move(callback)
                );
            },
            [this](const wallpaper::WallpaperSource& rollback_source,
                   wallpaper::WallpaperTransaction::Completion callback) {
                if (wallpaper_controller_ == nullptr) {
                    callback(false, "wallpaper controller is unavailable");
                    return;
                }
                wallpaper_controller_->set_wallpaper_async(
                    rollback_source,
                    std::move(callback)
                );
            },
            [utilities](const wallpaper::WallpaperSource& requested_source,
                        std::string* error_message) {
                services::WallpaperService* service =
                    utilities->get_wallpaper_service();
                if (service == nullptr) {
                    if (error_message != nullptr) {
                        *error_message = "wallpaper service is unavailable";
                    }
                    return false;
                }
                const auto requested_path = requested_source.external_path();
                if (requested_path && service->update_state(*requested_path)) return true;
                if (error_message != nullptr) {
                    *error_message = "wallpaper path could not be persisted";
                }
                return false;
            },
            [this, failure_prefix_copy, completion = std::move(completion), source](
                bool success,
                std::string error_message
            ) mutable {
                if (!success) {
                    std::cerr << failure_prefix_copy << ": " << error_message << '\n';
                    if (completion) {
                        completion(false, std::move(error_message));
                    }
                    return;
                }
                generate_theme_for(source);
                if (completion) completion(true, {});
            }
        });
    }

    void generate_theme_for(const wallpaper::WallpaperSource& source) {
        if (source.empty()) return;
        const auto state = runtime_async_state_;
        const auto utilities = utilities_;
        const auto theme_service = theme_service_;
        const std::uint64_t generation = state->theme_generation.fetch_add(1) + 1;
        const bool posted = core::shared_task_executor().post(
        [state, utilities, theme_service, source, generation] {
            auto palette = utilities->generate_palette(source, [state, generation] {
                return !state->alive.load() ||
                       state->theme_generation.load() != generation;
            });

            struct Payload {
                std::shared_ptr<RuntimeAsyncState> state;
                std::shared_ptr<services::ThemeService> theme_service;
                std::uint64_t generation = 0;
                std::optional<services::Palette> palette;
            };
            g_idle_add_full(
                G_PRIORITY_DEFAULT_IDLE,
                +[](gpointer raw) -> gboolean {
                    auto* payload = static_cast<Payload*>(raw);
                    if (!payload->state->alive.load() ||
                        payload->state->owner.load() == nullptr ||
                        payload->state->theme_generation.load() != payload->generation) {
                        return G_SOURCE_REMOVE;
                    }
                    if (payload->palette) {
                        payload->theme_service->update_palette(
                            std::move(*payload->palette)
                        );
                    } else {
                        std::cerr << "[Theme] Keeping the current palette because generation failed\n";
                    }
                    return G_SOURCE_REMOVE;
                },
                new Payload{state, theme_service, generation, std::move(palette)},
                +[](gpointer raw) { delete static_cast<Payload*>(raw); }
            );
        },
        "theme-generation",
        [state, generation] {
            return !state->alive.load() ||
                   state->theme_generation.load() != generation;
        });
        if (!posted) {
            std::cerr << "[Theme] Worker queue unavailable; keeping the current palette\n";
        }
    }

    [[nodiscard]] int invocation_monitor_index() const {
        return focused_monitor_index(gdk_display_get_default());
    }

    [[nodiscard]] bar::VerticalBar* bar_for_monitor(int monitor_index) const {
        if (monitor_index <= 0) return bar_.get();
        const std::size_t offset = static_cast<std::size_t>(monitor_index - 1);
        return offset < secondary_bars_.size()
            ? secondary_bars_[offset].get()
            : bar_.get();
    }

    [[nodiscard]] bar::VerticalBar* active_bar() const {
        return bar_for_monitor(active_monitor_index_);
    }

    void hide_all_bars() {
        if (bar_ != nullptr) gtk_widget_set_visible(bar_->get_window(), FALSE);
        for (const auto& bar : secondary_bars_) {
            if (bar != nullptr) gtk_widget_set_visible(bar->get_window(), FALSE);
        }
    }

    void present_all_bars() {
        if (bar_ != nullptr) {
            bar_->refresh();
            gtk_window_present(GTK_WINDOW(bar_->get_window()));
        }
        for (const auto& bar : secondary_bars_) {
            if (bar == nullptr) continue;
            bar->refresh();
            gtk_window_present(GTK_WINDOW(bar->get_window()));
        }
    }

    void ensure_toast_overlay(int monitor_index) {
        if (toast_ != nullptr && toast_monitor_index_ != monitor_index) {
            toast_.reset();
        }
        if (!toast_) {
            toast_monitor_index_ = monitor_index;
            toast_ = std::make_unique<NotificationToast>(application_, monitor_index);
            toast_->set_close_handler([this](std::uint32_t id, std::uint32_t reason) {
                return notification_server_.close(id, reason);
            });
        }
    }

    void ensure_now_playing_overlay(int monitor_index) {
        if (now_playing_ != nullptr && now_playing_monitor_index_ != monitor_index) {
            now_playing_.reset();
        }
        if (now_playing_) return;
        now_playing_monitor_index_ = monitor_index;
        now_playing_ = std::make_unique<NowPlayingOverlay>(application_, monitor_index);
        now_playing_->set_system_osd_visible(system_osd_visible_);
    }

    void ensure_osd_overlay(int monitor_index) {
        if (osd_ != nullptr && osd_monitor_index_ != monitor_index) {
            osd_.reset();
            system_osd_visible_ = false;
        }
        if (osd_) return;
        osd_monitor_index_ = monitor_index;
        osd_ = std::make_unique<OSDOverlay>(
            application_,
            [this](bool visible) {
                system_osd_visible_ = visible;
                if (now_playing_) {
                    now_playing_->set_system_osd_visible(visible);
                }
            },
            monitor_index
        );
    }

    void ensure_notes_overlay(int monitor_index) {
        ensure_core_initialized();
        if (!notes_service_) {
            notes_service_ = std::make_unique<services::NotesService>();
        }
        if (notes_overlay_ != nullptr && notes_monitor_index_ != monitor_index) {
            notes_overlay_.reset();
        }
        if (!notes_overlay_) {
            notes_monitor_index_ = monitor_index;
            notes_overlay_ = std::make_unique<NotesOverlay>(
                application_,
                notes_service_.get(),
                monitor_index
            );
        }
    }

    void ensure_sidebar_initialized(int monitor_index) {
        ensure_core_initialized();
        if (sidebar_ != nullptr && sidebar_monitor_index_ != monitor_index) {
            cancel_right_sidebar_frame();
            sidebar_.reset();
            if (sidebar_backdrop_ != nullptr) {
                gtk_window_destroy(sidebar_backdrop_);
                sidebar_backdrop_ = nullptr;
            }
        }
        if (!sidebar_) {
            sidebar_monitor_index_ = monitor_index;
            sidebar_ = std::make_unique<sidebar::RightSidebar>(
                application_,
                notification_history_,
                [this, monitor_index](double value) {
                    show_osd_volume_value(value, monitor_index);
                },
                [this, monitor_index](double value) {
                    show_osd_brightness_value(value, monitor_index);
                },
                [this](const services::NotificationEntry& entry, const std::string& key) {
                    activate_notification(entry, key);
                },
                monitor_index
            );
            gtk_widget_set_visible(sidebar_->get_window(), FALSE);
        }
        if (sidebar_backdrop_ == nullptr) {
            sidebar_backdrop_ = GTK_WINDOW(
                gtk_application_window_new(application_)
            );
            gtk_window_set_decorated(sidebar_backdrop_, FALSE);
            // Opposite layer-shell anchors only stretch the window when GTK
            // permits it to resize. A non-resizable window stays at GTK's
            // fallback natural size (observed as 200x200), so its input region
            // can never cover the monitor.
            gtk_window_set_resizable(sidebar_backdrop_, TRUE);
            gtk_widget_add_css_class(
                GTK_WIDGET(sidebar_backdrop_),
                "realmheart-sidebar-backdrop-window"
            );

            LayerSurfaceSpec backdrop_spec;
            backdrop_spec.surface_namespace = "realmheart-sidebar-backdrop";
            backdrop_spec.layer = LayerSurfaceLevel::Overlay;
            backdrop_spec.keyboard_mode = LayerKeyboardMode::None;
            backdrop_spec.anchor_left = true;
            backdrop_spec.anchor_right = true;
            backdrop_spec.anchor_top = true;
            backdrop_spec.anchor_bottom = true;
            backdrop_spec.monitor_index = monitor_index;
            apply_layer_surface(sidebar_backdrop_, backdrop_spec);

            GtkWidget* dismiss_button = gtk_button_new();
            gtk_button_set_has_frame(GTK_BUTTON(dismiss_button), FALSE);
            gtk_widget_set_focusable(dismiss_button, FALSE);
            gtk_widget_set_hexpand(dismiss_button, TRUE);
            gtk_widget_set_vexpand(dismiss_button, TRUE);
            gtk_widget_add_css_class(
                dismiss_button,
                "realmheart-sidebar-backdrop-button"
            );
            g_signal_connect(
                dismiss_button,
                "clicked",
                G_CALLBACK(+[](GtkButton*, gpointer data) {
                    sidebar_input_debug("backdrop button: clicked");
                    auto* runtime = static_cast<ShellRuntime*>(data);
                    const int owner = runtime->sidebar_monitor_index_;
                    runtime->toggle_right_sidebar_on_monitor(
                        owner >= 0 ? owner : runtime->invocation_monitor_index()
                    );
                }),
                this
            );

            GtkGesture* backdrop_probe = gtk_gesture_click_new();
            gtk_event_controller_set_propagation_phase(
                GTK_EVENT_CONTROLLER(backdrop_probe),
                GTK_PHASE_CAPTURE
            );
            g_signal_connect(
                backdrop_probe,
                "pressed",
                G_CALLBACK(+[](
                    GtkGestureClick*,
                    int,
                    double x,
                    double y,
                    gpointer
                ) {
                    sidebar_input_debug(
                        "backdrop surface: pointer pressed at ", x, ",", y
                    );
                }),
                nullptr
            );
            gtk_widget_add_controller(
                GTK_WIDGET(sidebar_backdrop_),
                GTK_EVENT_CONTROLLER(backdrop_probe)
            );

            GtkWidget* backdrop_overlay = gtk_overlay_new();
            gtk_widget_set_hexpand(backdrop_overlay, TRUE);
            gtk_widget_set_vexpand(backdrop_overlay, TRUE);
            gtk_overlay_set_child(
                GTK_OVERLAY(backdrop_overlay),
                dismiss_button
            );

            GtkWidget* commit_fill = gtk_drawing_area_new();
            gtk_widget_set_hexpand(commit_fill, TRUE);
            gtk_widget_set_vexpand(commit_fill, TRUE);
            gtk_drawing_area_set_draw_func(
                GTK_DRAWING_AREA(commit_fill),
                draw_backdrop_commit_fill,
                nullptr,
                nullptr
            );
            gtk_widget_set_halign(commit_fill, GTK_ALIGN_FILL);
            gtk_widget_set_valign(commit_fill, GTK_ALIGN_FILL);
            gtk_widget_set_can_target(commit_fill, FALSE);
            gtk_widget_set_focusable(commit_fill, FALSE);
            gtk_overlay_add_overlay(
                GTK_OVERLAY(backdrop_overlay),
                commit_fill
            );
            gtk_overlay_set_measure_overlay(
                GTK_OVERLAY(backdrop_overlay),
                commit_fill,
                FALSE
            );

            gtk_window_set_child(sidebar_backdrop_, backdrop_overlay);
            gtk_widget_set_visible(GTK_WIDGET(sidebar_backdrop_), FALSE);
        }
    }

    void ensure_launcher_initialized(int monitor_index) {
        ensure_core_initialized();
        if (!launcher_service_) {
            launcher_service_ = std::make_unique<services::LauncherService>();
        }
        if (!command_receipts_) {
            command_receipts_ = std::make_unique<CommandReceiptOverlay>();
        }
        if (launcher_overlay_ != nullptr && launcher_monitor_index_ != monitor_index) {
            launcher_overlay_->hide();
            launcher_overlay_.reset();
        }
        if (!launcher_overlay_) {
            launcher_monitor_index_ = monitor_index;
            launcher_overlay_ = std::make_unique<LauncherOverlay>(
                application_,
                *launcher_service_,
                *utilities_->get_wallpaper_service(),
                *command_receipts_,
                monitor_index
            );
        }
    }

    void apply_hotspot_geometry(GtkWindow* window) {
        if (window == nullptr) return;
        auto it = std::find_if(
            hotspots_.begin(),
            hotspots_.end(),
            [window](const MonitorHotspot& hotspot) {
                return hotspot.window == window;
            }
        );
        if (it == hotspots_.end()) return;

        const auto placement = sidebar::sidebar_placement_for(
            GTK_WIDGET(window),
            it->monitor_index
        );
        if (placement.monitor_height <= 0) return;

        gtk_window_set_default_size(
            window,
            placement.frame_layout.hotspot_hit_width,
            placement.height
        );
        gtk_layer_set_margin(
            window,
            GTK_LAYER_SHELL_EDGE_TOP,
            placement.top_margin
        );
        if (it->button != nullptr) {
            gtk_widget_set_size_request(
                it->button,
                placement.frame_layout.hotspot_hit_width,
                placement.height
            );
        }
        if (it->commit_pixel != nullptr) {
            gtk_drawing_area_set_content_height(
                GTK_DRAWING_AREA(it->commit_pixel),
                placement.height
            );
        }
    }

    void destroy_monitor_hotspots() {
        for (auto& hotspot : hotspots_) {
            if (hotspot.window != nullptr) {
                gtk_window_destroy(hotspot.window);
                hotspot.window = nullptr;
            }
        }
        hotspots_.clear();
    }

    void create_monitor_hotspot(int monitor_index) {
        MonitorHotspot hotspot;
        hotspot.monitor_index = monitor_index;
        hotspot.window = GTK_WINDOW(gtk_application_window_new(application_));
        gtk_window_set_decorated(hotspot.window, FALSE);
        gtk_window_set_resizable(hotspot.window, FALSE);
        gtk_widget_add_css_class(
            GTK_WIDGET(hotspot.window),
            "realmheart-right-hotspot-window"
        );

        const auto placement = sidebar::sidebar_placement_for(
            GTK_WIDGET(hotspot.window),
            monitor_index
        );
        gtk_window_set_default_size(
            hotspot.window,
            placement.frame_layout.hotspot_hit_width,
            placement.height
        );

        LayerSurfaceSpec spec;
        spec.surface_namespace = "realmheart-right-hotspot";
        spec.layer = LayerSurfaceLevel::Overlay;
        spec.anchor_right = true;
        spec.anchor_top = true;
        spec.anchor_bottom = false;
        spec.margin_top = placement.top_margin;
        spec.monitor_index = monitor_index;
        apply_layer_surface(hotspot.window, spec);
        g_signal_connect(
            hotspot.window,
            "realize",
            G_CALLBACK(+[](GtkWidget* widget, gpointer data) {
                static_cast<ShellRuntime*>(data)->apply_hotspot_geometry(
                    GTK_WINDOW(widget)
                );
            }),
            this
        );

        GtkWidget* button = gtk_button_new();
        gtk_button_set_has_frame(GTK_BUTTON(button), FALSE);
        gtk_widget_set_focusable(button, FALSE);
        gtk_widget_set_hexpand(button, TRUE);
        gtk_widget_set_vexpand(button, TRUE);
        gtk_widget_set_size_request(
            button,
            placement.frame_layout.hotspot_hit_width,
            placement.height
        );
        hotspot.button = button;
        gtk_widget_add_css_class(button, "realmheart-right-hotspot-button");
        g_object_set_data(
            G_OBJECT(button),
            "realmheart-monitor-index",
            GINT_TO_POINTER(monitor_index)
        );
        g_signal_connect(
            button,
            "clicked",
            G_CALLBACK(+[](GtkButton* clicked, gpointer data) {
                const int target = GPOINTER_TO_INT(g_object_get_data(
                    G_OBJECT(clicked),
                    "realmheart-monitor-index"
                ));
                sidebar_input_debug(
                    "hotspot button: clicked monitor=", target
                );
                static_cast<ShellRuntime*>(data)->toggle_right_sidebar_on_monitor(
                    target
                );
            }),
            this
        );

        GtkEventController* motion = gtk_event_controller_motion_new();
        gtk_widget_add_controller(button, GTK_EVENT_CONTROLLER(motion));
        g_signal_connect(
            motion,
            "enter",
            G_CALLBACK(+[](GtkEventController* controller, gpointer data) {
                auto* runtime = static_cast<ShellRuntime*>(data);
                GtkWidget* target = gtk_event_controller_get_widget(controller);
                const int monitor = GPOINTER_TO_INT(g_object_get_data(
                    G_OBJECT(target), "realmheart-monitor-index"));
                runtime->warm_right_sidebar_on_monitor(monitor);
            }),
            this
        );

        GtkWidget* overlay = gtk_overlay_new();
        gtk_widget_set_hexpand(overlay, TRUE);
        gtk_widget_set_vexpand(overlay, TRUE);
        gtk_overlay_set_child(GTK_OVERLAY(overlay), button);

        GtkWidget* commit_pixel = gtk_drawing_area_new();
        gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(commit_pixel), 1);
        gtk_drawing_area_set_content_height(
            GTK_DRAWING_AREA(commit_pixel),
            placement.height
        );
        hotspot.commit_pixel = commit_pixel;
        gtk_drawing_area_set_draw_func(
            GTK_DRAWING_AREA(commit_pixel),
            draw_hotspot_commit_pixel,
            nullptr,
            nullptr
        );
        gtk_widget_set_halign(commit_pixel, GTK_ALIGN_END);
        gtk_widget_set_valign(commit_pixel, GTK_ALIGN_FILL);
        gtk_widget_set_can_target(commit_pixel, FALSE);
        gtk_widget_set_focusable(commit_pixel, FALSE);
        gtk_overlay_add_overlay(GTK_OVERLAY(overlay), commit_pixel);
        gtk_overlay_set_measure_overlay(
            GTK_OVERLAY(overlay),
            commit_pixel,
            FALSE
        );

        gtk_window_set_child(hotspot.window, overlay);
        hotspots_.push_back(hotspot);
        gtk_window_present(hotspot.window);
        enforce_hotspot_input_region(hotspot.window);
    }

    void rebuild_monitor_surfaces() {
        clear_monitor_property_watchers();
        GdkDisplay* display = gdk_display_get_default();
        const int count = std::max(monitor_count(display), 1);
        const bool notes_was_visible = notes_overlay_ != nullptr && notes_overlay_->visible();
        const bool terminal_lock_active = lock_failure_terminal_;
        const bool fallback_lock_active =
            lock_hyprlock_fallback_active_ && !terminal_lock_active;

        // A wl_output appearing/disappearing while a lock is up invalidates
        // the exact set of fullscreen security surfaces. Rebuild the
        // Realmheart-owned coverage for an active fallback; terminal failure
        // remains terminal and is rebuilt as a fullscreen fail-closed jail.
        const bool native_lock_visible =
            lock_surface_ != nullptr && lock_surface_->visible();
        if (terminal_lock_active) {
            // Terminal failure is a live security state, not a reason to
            // restore ordinary shell surfaces. Rebuild the lock surfaces
            // after the monitor-owned shell chrome below.
            hide_native_lock_surfaces_immediately();
            lock_mirror_surfaces_.clear();
            lock_surface_.reset();
            lock_monitor_index_ = -1;
        } else if (fallback_lock_active) {
            // The tracked hyprlock child remains owned by ShellRuntime, but
            // its Realmheart coverage must be rebound to the new outputs.
            hide_native_lock_surfaces_immediately();
            lock_mirror_surfaces_.clear();
            lock_surface_.reset();
            lock_monitor_index_ = -1;
            lock_topology_dirty_ = false;
        } else if (lock_choreography_pending_) {
            // Let the in-flight workspace worker return its restore points
            // first; finish_lock_choreography() will then fail closed to
            // hyprlock without losing the workspaces we must restore.
            lock_topology_dirty_ = true;
        } else if (native_lock_visible) {
            // Keep the compositor-owned session-lock windows alive until the
            // replacement topology is ready. Releasing them here would expose
            // the desktop between the old and new output snapshots.
            lock_topology_dirty_ = true;
        } else if (lock_surface_ != nullptr || !lock_mirror_surfaces_.empty()) {
            hide_native_lock_surfaces_immediately();
            lock_mirror_surfaces_.clear();
            lock_surface_.reset();
            lock_monitor_index_ = -1;
            lock_topology_dirty_ = false;
        }

        cancel_right_sidebar_frame();

        // Short-lived fullscreen/transient surfaces cannot retain a removed
        // wl_output. Close them before recreating monitor-owned shell chrome.
        power_menu_process_.close();
        if (mana_cores_selector_ != nullptr && mana_cores_selector_->is_visible()) {
            mana_cores_selector_->request_dismiss();
        }

        if (state_.right_sidebar_visible()) {
            if (sidebar_ != nullptr) {
                gtk_widget_set_visible(sidebar_->get_window(), FALSE);
            }
            if (sidebar_backdrop_ != nullptr) {
                gtk_widget_set_visible(GTK_WIDGET(sidebar_backdrop_), FALSE);
            }
            state_.set_right_sidebar_visible(false);
            sidebar_transition_.snap_hidden();
        }
        sidebar_.reset();
        if (sidebar_backdrop_ != nullptr) {
            gtk_window_destroy(sidebar_backdrop_);
            sidebar_backdrop_ = nullptr;
        }

        workspace_overview_.reset();
        launcher_overlay_.reset();
        notes_overlay_.reset();
        companion_.reset();
        toast_.reset();
        osd_.reset();
        now_playing_.reset();
        overview_monitor_index_ = -1;
        launcher_monitor_index_ = -1;
        notes_monitor_index_ = -1;
        companion_monitor_index_ = -1;
        sidebar_monitor_index_ = -1;
        toast_monitor_index_ = -1;
        osd_monitor_index_ = -1;
        now_playing_monitor_index_ = -1;
        system_osd_visible_ = false;
        active_monitor_index_ = std::clamp(active_monitor_index_, 0, count - 1);
        monitor_workspace_snapshots_.assign(
            static_cast<std::size_t>(count),
            MonitorWorkspaceSnapshot{}
        );

        destroy_monitor_hotspots();
        secondary_bars_.clear();
        bar_.reset();

        auto make_bar = [this](int monitor_index) {
            return std::make_unique<bar::VerticalBar>(
                application_,
                notification_history_,
                *battery_,
                *media_,
                [this, monitor_index] {
                    toggle_right_sidebar_on_monitor(monitor_index);
                },
                [this, monitor_index] {
                    launch_launcher_on_monitor(monitor_index);
                },
                [this, monitor_index] {
                    toggle_workspace_overview_on_monitor(monitor_index);
                },
                [this, monitor_index](double origin_x, double origin_y) {
                    open_logout_menu_on_monitor(monitor_index, origin_x, origin_y);
                },
                [this, monitor_index](services::WorkspaceSnapshot snapshot) {
                    apply_workspace_snapshot(monitor_index, std::move(snapshot));
                },
                monitor_index
            );
        };

        bar_ = make_bar(0);
        secondary_bars_.reserve(static_cast<std::size_t>(std::max(count - 1, 0)));
        for (int index = 1; index < count; ++index) {
            secondary_bars_.push_back(make_bar(index));
        }

        hotspots_.reserve(static_cast<std::size_t>(count));
        for (int index = 0; index < count; ++index) {
            create_monitor_hotspot(index);
        }
        // Companion hotspot must exist from boot/rebuild, not only after the
        // first toggle command (lazy creation would leave the top edge dead).
        ensure_companion();
        const bool lock_surfaces_must_hide =
            terminal_lock_active || fallback_lock_active ||
            lock_choreography_pending_ || native_lock_visible;
        if (lock_surfaces_must_hide) {
            hide_all_bars();
        } else {
            apply_bar_visibility();
        }
        bind_monitor_property_watchers();
        if (terminal_lock_active) {
            show_terminal_lock_surfaces();
        } else if (fallback_lock_active) {
            ensure_lock_surfaces(invocation_monitor_index(), false);
            for (const auto& mirror : lock_mirror_surfaces_) {
                if (mirror != nullptr) mirror->show();
            }
            if (lock_surface_ != nullptr) lock_surface_->show();
            watch_lock_surface_coverage(
                false,
                "hyprlock fallback lock surfaces failed to map after monitor hotplug"
            );
        } else if (native_lock_visible) {
            // The old session-lock assignment is tied to the previous output
            // set. Drop it only after the new shell chrome has been created,
            // then rebuild a terminal fullscreen jail from the fresh model.
            enter_terminal_lock_failure(
                "monitor topology changed while Broken Seal was active"
            );
        }
        if (notes_was_visible) {
            ensure_notes_overlay(active_monitor_index_);
            notes_overlay_->show();
        }
        if (wallpaper_controller_ != nullptr &&
            monitor_wallpaper_restore_uses_output_plan_) {
            restore_monitor_wallpapers(utilities_->load_wallpaper_source(), false);
        }
    }

    void schedule_monitor_surface_rebuild() {
        if (monitor_rebuild_idle_id_ != 0) return;
        monitor_rebuild_idle_id_ = g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE,
            +[](gpointer data) -> gboolean {
                auto* self = static_cast<ShellRuntime*>(data);
                self->monitor_rebuild_idle_id_ = 0;
                self->rebuild_monitor_surfaces();
                return G_SOURCE_REMOVE;
            },
            this,
            nullptr
        );
    }

    void clear_monitor_property_watchers() {
        for (const auto& watch : monitor_property_watches_) {
            if (watch.monitor != nullptr && watch.signal_id != 0) {
                g_signal_handler_disconnect(watch.monitor, watch.signal_id);
            }
            if (watch.monitor != nullptr) g_object_unref(watch.monitor);
        }
        monitor_property_watches_.clear();
    }

    void refresh_monitor_geometry() {
        bar::refresh_monitor_bars(bar_.get(), secondary_bars_);
        if (sidebar_ != nullptr && sidebar_monitor_index_ >= 0) {
            sidebar_->apply_geometry();
            if (sidebar_backdrop_ != nullptr) {
                const auto placement = sidebar::sidebar_placement_for(
                    GTK_WIDGET(sidebar_backdrop_),
                    sidebar_monitor_index_
                );
                BackdropInputSetup setup;
                setup.sidebar_top_margin = placement.top_margin;
                setup.sidebar_height = placement.height;
                setup.sidebar_width = placement.frame_layout.surface_width();
                setup.sidebar_right_margin = placement.frame_layout.right_margin;
                setup.hotspot_hit_width = placement.frame_layout.hotspot_hit_width;
                apply_sidebar_backdrop_input_region(
                    GTK_WIDGET(sidebar_backdrop_),
                    setup
                );
            }
        }
        for (const auto& hotspot : hotspots_) {
            apply_hotspot_geometry(hotspot.window);
        }
    }

    void schedule_monitor_geometry_refresh() {
        if (monitor_geometry_refresh_idle_id_ != 0) return;
        monitor_geometry_refresh_idle_id_ = g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE,
            +[](gpointer data) -> gboolean {
                auto* runtime = static_cast<ShellRuntime*>(data);
                runtime->monitor_geometry_refresh_idle_id_ = 0;
                runtime->refresh_monitor_geometry();
                return G_SOURCE_REMOVE;
            },
            this,
            nullptr
        );
    }

    void bind_monitor_property_watchers() {
        if (monitor_model_ == nullptr) return;
        const guint count = g_list_model_get_n_items(monitor_model_);
        for (guint index = 0; index < count; ++index) {
            auto* monitor = GDK_MONITOR(
                g_list_model_get_item(monitor_model_, index)
            );
            if (monitor == nullptr) continue;
            const gulong signal_id = g_signal_connect(
                monitor,
                "notify",
                G_CALLBACK(+[](GObject*, GParamSpec*, gpointer data) {
                    static_cast<ShellRuntime*>(data)->schedule_monitor_geometry_refresh();
                }),
                this
            );
            monitor_property_watches_.push_back({monitor, signal_id});
        }
    }

    void ensure_monitor_watch() {
        if (monitor_model_ != nullptr) return;
        GdkDisplay* display = gdk_display_get_default();
        if (display == nullptr) return;
        monitor_model_ = gdk_display_get_monitors(display);
        if (monitor_model_ == nullptr) return;
        monitor_model_signal_id_ = g_signal_connect(
            monitor_model_,
            "items-changed",
            G_CALLBACK(+[](
                GListModel*, guint, guint, guint, gpointer data
            ) {
                auto* runtime = static_cast<ShellRuntime*>(data);
                runtime->clear_monitor_property_watchers();
                ++runtime->monitor_topology_generation_;
                runtime->schedule_monitor_surface_rebuild();
            }),
            this
        );
    }

    void ensure_monitor_surfaces() {
        ensure_monitor_watch();
        const int expected = std::max(monitor_count(gdk_display_get_default()), 1);
        const int current = bar_ == nullptr
            ? 0
            : 1 + static_cast<int>(secondary_bars_.size());
        if (current == expected && static_cast<int>(hotspots_.size()) == expected) {
            return;
        }
        rebuild_monitor_surfaces();
    }

    // The wallpaper engine: library, settings, and the timer that commits
    // through the controller. Nothing here runs until rotation is enabled in
    // its settings, so an untouched shell behaves exactly as it did before.
    void ensure_wallpaper_engine_initialized() {
        if (wallpaper_rotator_ != nullptr) return;

        wallpaper_rotation_store_ =
            std::make_shared<services::WallpaperRotationStore>();
        wallpaper_rotator_ = std::make_unique<services::WallpaperRotator>(
            wallpaper_library_index_, wallpaper_rotation_store_
        );

        // The apply seam is the controller, and only the controller: the rotator
        // never touches a backend itself.
        auto* controller = wallpaper_controller_.get();
        wallpaper_rotator_->set_apply_seam(
            [controller](
                std::string_view output_name,
                const std::filesystem::path& path,
                std::function<void(bool, std::string)> completion
            ) {
                if (controller == nullptr) {
                    if (completion) {
                        completion(false, "wallpaper controller is unavailable");
                    }
                    return;
                }
                const auto source = wallpaper::WallpaperSource(path);
                if (output_name.empty()) {
                    controller->set_wallpaper_async(source, std::move(completion));
                    return;
                }
                // A per-output override is its own transaction, exactly as a
                // selector apply is.
                controller->prepare_wallpaper_for_output_async(
                    source,
                    wallpaper::WallpaperOutputTarget{-1, std::string(output_name)},
                    [completion = std::move(completion)](
                        bool success, std::string error
                    ) mutable {
                        if (!success) {
                            if (completion) completion(false, std::move(error));
                            return;
                        }
                        if (completion) completion(true, {});
                    }
                );
            }
        );

        std::string error;
        static_cast<void>(wallpaper_rotator_->refresh(&error));
        if (!error.empty()) {
            std::cerr << "[WallpaperEngine] " << error << '\n';
        }

        const auto settings = wallpaper_rotator_->settings();
        if (settings.enabled && !wallpaper_rotator_->start(&error)) {
            std::cerr << "[WallpaperEngine] rotation could not start: " << error
                      << '\n';
        }

        // One main-loop timer for rotation. It is installed unconditionally and
        // each tick early-outs while rotation is paused or disabled, so a shell
        // that never turns rotation on does no wallpaper work at all.
        wallpaper_rotation_timer_ = g_timeout_add_seconds(
            60,
            [](gpointer user_data) -> gboolean {
                auto* runtime = static_cast<ShellRuntime*>(user_data);
                runtime->advance_wallpaper_rotation();
                return G_SOURCE_CONTINUE;
            },
            this
        );

        // The index is warm from the first sweep, because the timer's first
        // tick is one interval away and a cold index on that tick would be
        // the slowest possible moment to build one.
        const auto snapshot = wallpaper_library_index_.rescan();
        if (!snapshot.entries.empty()) {
            std::cerr << "[WallpaperEngine] indexed " << snapshot.entries.size()
                      << " wallpapers in " << snapshot.scan_millis << "ms\n";
        }
        for (const auto& diagnostic : snapshot.diagnostics) {
            std::cerr << "[WallpaperEngine] " << diagnostic << '\n';
        }
    }

    // One rotation tick. The rotator decides whether anything is due, and the
    // seam commits through the controller when it is.
    void advance_wallpaper_rotation() {
        if (wallpaper_rotator_ == nullptr) return;
        if (mana_cores_launch_pending_ || mana_cores_restore_pending_) {
            // The selector is open: browsing must not have a wallpaper change
            // underneath it.
            wallpaper_rotator_->set_paused(
                services::RotationPauseReason::SelectorOpen
            );
        } else {
            wallpaper_rotator_->set_paused(
                services::RotationPauseReason::SelectorOpen, false
            );
        }

        if (!wallpaper_rotator_->settings().enabled) {
            // Rotation is off: no library sweep, no selection, nothing.
            return;
        }
        static_cast<void>(wallpaper_library_index_.rescan());
        wallpaper_rotator_->tick();
    }

    void ensure_core_initialized() {
        if (!theme_styles_) {
            theme_styles_ = std::make_unique<ThemeStyles>(theme_service_);
        }
        if (!event_surface_) {
            event_surface_ = std::make_unique<events::EventSurface>(application_);
        }
        if (!audio_monitor_) {
            audio_monitor_ = std::make_unique<services::AudioMonitor>(
                [this](const services::AudioState& audio) {
                    // Muting does not change PipeWire's stored volume. Showing
                    // mute as 0% makes a late monitor refresh overwrite the
                    // real level that was just displayed by the volume action.
                    // Keep the OSD percentage tied to the actual volume level;
                    // mute presentation can be handled independently by icon
                    // state when the OSD gains that capability.
                    ++runtime_async_state_->volume_generation;
                    const double percent = std::clamp(
                        audio.volume * 100.0,
                        0.0,
                        100.0
                    );
                    show_osd_volume_value(percent);
                }
            );
            audio_monitor_->start();
        }
        start_now_playing_monitor();
        ensure_monitor_surfaces();
        if (!wallpaper_controller_) {
            wallpaper_controller_ = std::make_unique<wallpaper::WallpaperController>(
                application_,
                requested_wallpaper_backend_
            );
            // BUG-2: a fallback used to leave only a log line behind. The user
            // only notices when a live wallpaper stops moving, long after the
            // line scrolled past.
            wallpaper_controller_->set_backend_status_callback(
                [this](const wallpaper::WallpaperController::BackendStatus& status) {
                    report_wallpaper_backend_status(status);
                }
            );
            std::string error_message;
            if (!wallpaper_controller_->initialize(&error_message)) {
                std::cerr << "Unable to initialize wallpaper backend: "
                          << error_message << '\n';
            }
            ensure_wallpaper_engine_initialized();
        }
    }

    void apply_right_sidebar_surface_effect() {
        if (sidebar_ == nullptr) return;
        sidebar_->set_surface_effect(
            kSidebarSurfaceEffect,
            sidebar_transition_.progress()
        );
    }

    [[nodiscard]] bool advance_right_sidebar_frame(GdkFrameClock* frame_clock) {
        const gint64 frame_time = gdk_frame_clock_get_frame_time(frame_clock);
        double elapsed = 1.0 / 60.0;
        if (sidebar_last_frame_time_ != 0) {
            elapsed = static_cast<double>(frame_time - sidebar_last_frame_time_) /
                1'000'000.0;
        }
        sidebar_last_frame_time_ = frame_time;
        elapsed = std::clamp(elapsed, 1.0 / 240.0, 0.05);

        const bool still_running = sidebar_transition_.advance(elapsed);
        apply_right_sidebar_surface_effect();
        if (!still_running &&
            sidebar_transition_.state() == effects::TransitionState::Hidden) {
            finish_right_sidebar_hide_if_ready();
        }
        if (!still_running &&
            sidebar_transition_.state() == effects::TransitionState::Visible &&
            sidebar_backdrop_pending_) {
            present_sidebar_backdrop();
        }
        return still_running;
    }

    void cancel_right_sidebar_frame() {
        ++sidebar_frame_generation_;
        if (sidebar_tick_id_ != 0 && sidebar_ != nullptr) {
            gtk_widget_remove_tick_callback(
                sidebar_->get_window(),
                sidebar_tick_id_
            );
        }
        sidebar_tick_id_ = 0;
        sidebar_last_frame_time_ = 0;
    }

    void schedule_right_sidebar_frame() {
        if (sidebar_ == nullptr || sidebar_tick_id_ != 0 ||
            !sidebar_transition_.active()) {
            return;
        }

        // Seed the frame clock with the current frame time instead of leaving
        // it at 0. Previously the first tick fell back to a hardcoded 1/60 s
        // delta because sidebar_last_frame_time_ started at 0, so any time the
        // window took to actually map (cold open, slow frame) was silently
        // dropped from the animation and the slide finished late relative to
        // the wall clock. Seeding here means the first tick measures the real
        // elapsed time from this arming point.
        gint64 now_us = 0;
        if (GtkWidget* window = sidebar_->get_window(); window != nullptr) {
            if (GdkFrameClock* clock = gtk_widget_get_frame_clock(window);
                clock != nullptr) {
                now_us = gdk_frame_clock_get_frame_time(clock);
            }
        }
        if (now_us == 0) now_us = g_get_monotonic_time();
        sidebar_last_frame_time_ = now_us;

        auto* tick = new SidebarFrameTick{
            .runtime = this,
            .generation = sidebar_frame_generation_,
        };
        sidebar_tick_id_ = gtk_widget_add_tick_callback(
            sidebar_->get_window(),
            +[](GtkWidget*, GdkFrameClock* frame_clock, gpointer data) -> gboolean {
                auto* tick = static_cast<SidebarFrameTick*>(data);
                auto* runtime = tick != nullptr ? tick->runtime : nullptr;
                if (runtime == nullptr || runtime->sidebar_ == nullptr ||
                    runtime->sidebar_tick_id_ == 0 ||
                    runtime->sidebar_frame_generation_ != tick->generation) {
                    return G_SOURCE_REMOVE;
                }
                if (runtime->advance_right_sidebar_frame(frame_clock)) {
                    return G_SOURCE_CONTINUE;
                }
                runtime->sidebar_tick_id_ = 0;
                runtime->sidebar_last_frame_time_ = 0;
                return G_SOURCE_REMOVE;
            },
            tick,
            +[](gpointer data) { delete static_cast<SidebarFrameTick*>(data); }
        );
    }

    void finish_right_sidebar_hide_if_ready() {
        if (sidebar_ == nullptr || state_.right_sidebar_visible() ||
            sidebar_transition_.state() != effects::TransitionState::Hidden ||
            !sidebar_character_exit_complete_) {
            return;
        }

        // Keep the layer surface mapped but invisible + click-through instead
        // of unmapping it. Unmapping forced every subsequent open to pay a
        // full map round-trip (~100ms of dead time before the slide starts).
        sidebar_->set_surface_mapped(false);
    }

    // The backdrop is a fullscreen 1864x1080 layer surface. Repainting it
    // during the slide cost ~28ms of every frame (measured), which is the
    // single largest contributor to the 15fps open animation. It only exists to
    // catch clicks outside the panel, so it is presented once the slide has
    // settled instead of while it runs.
    void present_sidebar_backdrop() {
        if (sidebar_backdrop_ == nullptr) return;
        if (gdk_surface_get_mapped(
                gtk_native_get_surface(
                    GTK_NATIVE(gtk_widget_get_native(GTK_WIDGET(sidebar_backdrop_)))))) {
            return;
        }
        gtk_window_present(sidebar_backdrop_);
        const auto placement = sidebar::sidebar_placement_for(
            GTK_WIDGET(sidebar_backdrop_),
            sidebar_monitor_index_
        );
        enforce_sidebar_backdrop_input_region(sidebar_backdrop_, placement);
        sidebar_backdrop_pending_ = false;
    }

    void apply_right_sidebar_visibility() {
        GtkWidget* window = sidebar_->get_window();
        if (sidebar_transition_.target_visible()) {
            sidebar_input_debug("visibility: presenting backdrop then sidebar");
            sidebar_character_exit_complete_ = false;
            gtk_widget_set_sensitive(window, TRUE);

            // Use an Overlay backdrop with a carved input region instead of
            // relying on cross-layer stacking. Only clicks outside the sidebar
            // are accepted by this surface. Deferred until the slide settles -
            // see present_sidebar_backdrop().
            sidebar_backdrop_pending_ = true;

                sidebar_->refresh();
            sidebar_->apply_geometry();
            apply_right_sidebar_surface_effect();

            // Make the (already-mapped) surface visible, interactive, and
            // opaque before the first animation frame. When the surface was
            // kept mapped-but-idle on close this is just an opacity/input
            // swap with no map round-trip, so the slide starts immediately.
            sidebar_->set_surface_mapped(true);

            // Arm the animation tick *before* presenting the window. The tick
            // is gated on sidebar_transition_.active(), which is already true
            // after .open(), so this is safe to do first. Previously the order
            // was: present(window) -> animate_character_in() -> schedule tick.
            // That left the window mapped and painted at translate_x = full
            // extent for the one frame between present and the first tick,
            // which is the visible "dead beat" before the slide starts: the
            // panel sits off its own right edge, then pops into an already-
            // advanced ease. Registering the tick first means the very first
            // frame the window is composited already carries a non-zero
            // progress, so the slide is moving the instant it is visible.
            schedule_right_sidebar_frame();
            gtk_window_present(GTK_WINDOW(window));
            sidebar_->animate_character_in();
            return;
        }

        sidebar_input_debug("visibility: animating character out, then hiding sidebar");
        gtk_widget_set_visible(GTK_WIDGET(sidebar_backdrop_), FALSE);
        gtk_widget_set_sensitive(window, FALSE);
        sidebar_character_exit_complete_ = false;

        // The surface transition and Tessia's exit are independent. The none
        // effect reaches Hidden immediately today, while this completion gate
        // also supports a future animated surface without allowing either side
        // to hide a sidebar that has already been reopened.
        if (!sidebar_->animate_character_out([this] {
                sidebar_character_exit_complete_ = true;
                finish_right_sidebar_hide_if_ready();
            })) {
            sidebar_character_exit_complete_ = true;
        }
        schedule_right_sidebar_frame();
        finish_right_sidebar_hide_if_ready();
    }

    void apply_bar_visibility() {
        if (state_.bar_visible()) {
            present_all_bars();
        } else {
            hide_all_bars();
        }
    }

    GtkApplication* application_ = nullptr;
    wallpaper::WallpaperBackendType requested_wallpaper_backend_ =
        wallpaper::WallpaperBackendType::Gtk;
    int restart_readiness_fd_ = -1;
    int restart_handoff_fd_ = -1;
    pid_t restart_helper_pid_ = -1;
    std::string restart_backend_name_;

    services::NotificationHistory notification_history_;
    services::NotificationServer notification_server_;
    services::NotificationDaemon notification_daemon_;

    std::shared_ptr<services::ThemeService> theme_service_;
    std::shared_ptr<services::UtilityManager> utilities_;
    std::unique_ptr<services::SessionManager> session_;
    std::unique_ptr<services::BatteryService> battery_;
    std::shared_ptr<services::MediaService> media_;
    services::MediaService::Subscription now_playing_subscription_;
    std::shared_ptr<NowPlayingAsyncState> now_playing_async_state_ =
        std::make_shared<NowPlayingAsyncState>();
    std::shared_ptr<RuntimeAsyncState> runtime_async_state_ =
        std::make_shared<RuntimeAsyncState>();
    bool doctor_boot_spawned_ = false;
    bool now_playing_monitor_started_ = false;
    guint now_playing_monitor_retry_id_ = 0;
    unsigned int now_playing_monitor_retry_attempts_ = 0;
    bool now_playing_seeded_ = false;
    bool system_osd_visible_ = false;
    std::string last_now_playing_identity_;
    std::unique_ptr<services::NotesService> notes_service_;
    std::unique_ptr<services::LauncherService> launcher_service_;

    std::unique_ptr<ThemeStyles> theme_styles_;
    std::unique_ptr<events::EventSurface> event_surface_;
    std::unique_ptr<NotesOverlay> notes_overlay_;
    int notes_monitor_index_ = -1;
    std::unique_ptr<NotificationToast> toast_;
    int toast_monitor_index_ = -1;
    std::unique_ptr<NowPlayingOverlay> now_playing_;
    int now_playing_monitor_index_ = -1;
    std::unique_ptr<OSDOverlay> osd_;
    int osd_monitor_index_ = -1;
    std::unique_ptr<services::AudioMonitor> audio_monitor_;
    std::unique_ptr<bar::VerticalBar> bar_;
    std::vector<std::unique_ptr<bar::VerticalBar>> secondary_bars_;
    std::vector<MonitorHotspot> hotspots_;
    std::vector<MonitorPropertyWatch> monitor_property_watches_;
    GListModel* monitor_model_ = nullptr;
    gulong monitor_model_signal_id_ = 0;
    guint monitor_rebuild_idle_id_ = 0;
    guint monitor_geometry_refresh_idle_id_ = 0;
    std::uint64_t monitor_topology_generation_ = 0;
    int active_monitor_index_ = 0;
    GtkWindow* sidebar_backdrop_ = nullptr;
    std::unique_ptr<sidebar::RightSidebar> sidebar_;
    std::unique_ptr<companion::CompanionController> companion_;
    int companion_monitor_index_ = -1;
    int sidebar_monitor_index_ = -1;
    guint right_sidebar_prewarm_id_ = 0;
    effects::TransitionTimeline sidebar_transition_{
        sidebar_transition_durations()
    };
    guint sidebar_tick_id_ = 0;
    gint64 sidebar_last_frame_time_ = 0;
    std::uint64_t sidebar_frame_generation_ = 0;
    bool sidebar_character_exit_complete_ = true;
    // Set while the open slide is running; the backdrop is presented when it
    // settles (see present_sidebar_backdrop).
    bool sidebar_backdrop_pending_ = false;
    std::unique_ptr<CommandReceiptOverlay> command_receipts_;
    std::unique_ptr<LauncherOverlay> launcher_overlay_;
    int launcher_monitor_index_ = -1;
    guint launcher_prewarm_id_ = 0;
    std::unique_ptr<workspace::WorkspaceOverviewOverlay> workspace_overview_;
    int overview_monitor_index_ = -1;
    guint workspace_overview_prewarm_id_ = 0;
    std::unique_ptr<lockscreen::LockSurface> lock_surface_;
    std::vector<std::unique_ptr<lockscreen::LockSurface>> lock_mirror_surfaces_;
    int lock_monitor_index_ = -1;
    // Lock choreography state (mana-core style workspace slide).
    bool lock_choreography_pending_ = false;
    bool lock_choreography_switched_ = false;
    bool lock_choreography_bar_was_visible_ = false;
    std::vector<LockRestorePoint> lock_restore_points_;
    std::uint64_t lock_choreography_generation_ = 0;
    bool lock_topology_dirty_ = false;
    bool lock_hyprlock_fallback_active_ = false;
    bool lock_failure_terminal_ = false;
    bool lock_jail_established_ = false;
    std::string lock_request_token_;
    std::vector<std::string> lock_waiting_tokens_;
    std::unordered_map<std::string, GDBusMethodInvocation*> lock_control_invocations_;
    guint terminal_lock_watch_id_ = 0;
    guint hyprlock_watch_id_ = 0;
    pid_t hyprlock_fallback_pid_ = -1;
    GtkSessionLockInstance* session_lock_ = nullptr;
    bool session_lock_locked_ = false;
    bool session_lock_unlocking_ = false;
    services::WorkspaceSnapshot empty_workspace_snapshot_;
    std::vector<MonitorWorkspaceSnapshot> monitor_workspace_snapshots_;
    powermenu::PowerMenuProcess power_menu_process_;
    std::unique_ptr<realmheart::mana_core::ManaCoresSelector> mana_cores_selector_;
    bool mana_cores_launch_pending_ = false;
    bool mana_cores_restore_pending_ = false;
    bool mana_cores_bar_was_visible_ = false;
    int mana_cores_deferred_toggle_count_ = 0;
    int mana_cores_restore_workspace_id_ = 0;
    std::string mana_cores_restore_monitor_connector_;
    std::uint64_t mana_cores_launch_generation_ = 0;
    std::unique_ptr<wallpaper::WallpaperController> wallpaper_controller_;
    // The wallpaper engine's own state: the library it chooses from, the
    // settings it chooses by, and the timer that chooses. Rotation is off until
    // the user enables it, so nothing here changes wallpaper behaviour.
    services::WallpaperLibraryIndex wallpaper_library_index_;
    std::shared_ptr<services::WallpaperRotationStore> wallpaper_rotation_store_;
    std::unique_ptr<services::WallpaperRotator> wallpaper_rotator_;
    guint wallpaper_rotation_timer_ = 0;
    std::vector<wallpaper::WallpaperStartupJob> monitor_wallpaper_restore_jobs_;
    std::size_t monitor_wallpaper_restore_index_ = 0;
    bool monitor_wallpaper_restore_uses_output_plan_ = false;

    ShellState state_;
};

namespace {

constexpr const char* kLockControlXml =
    "<node>"
    "<interface name='dev.realmheart.ShellControl'>"
    "<method name='LockSession'>"
    "<arg type='s' name='token' direction='in'/>"
    "<arg type='s' name='status' direction='out'/>"
    "</method>"
    "</interface>"
    "</node>";

struct LockControlRegistrationContext {
    ShellRuntime* runtime = nullptr;
    GDBusNodeInfo* node = nullptr;
    guint registration = 0;
};

void lock_control_method_call(
    GDBusConnection*,
    const gchar*,
    const gchar*,
    const gchar* interface_name,
    const gchar* method_name,
    GVariant* parameters,
    GDBusMethodInvocation* invocation,
    gpointer user_data
) {
    if (g_strcmp0(interface_name, "dev.realmheart.ShellControl") != 0 ||
        g_strcmp0(method_name, "LockSession") != 0 ||
        parameters == nullptr) {
        g_dbus_method_invocation_return_error(
            invocation,
            G_IO_ERROR,
            G_IO_ERROR_NOT_SUPPORTED,
            "Unsupported Realmheart shell control method"
        );
        return;
    }
    const char* token = nullptr;
    g_variant_get(parameters, "(&s)", &token);
    auto* context = static_cast<LockControlRegistrationContext*>(user_data);
    if (context == nullptr || context->runtime == nullptr) {
        g_dbus_method_invocation_return_error(
            invocation,
            G_IO_ERROR,
            G_IO_ERROR_NOT_INITIALIZED,
            "Realmheart shell is not ready to handle LockSession"
        );
        return;
    }
    context->runtime->handle_lock_control_call(
        invocation,
        token
    );
}

constexpr GDBusInterfaceVTable kLockControlVtable = {
    lock_control_method_call,
    nullptr,
    nullptr,
    {nullptr},
};

struct RealmheartApplication {
    GtkApplication parent_instance;
};

struct RealmheartApplicationClass {
    GtkApplicationClass parent_class;
};

static gboolean realmheart_application_dbus_register(
    GApplication* application,
    GDBusConnection* connection,
    const gchar* object_path,
    GError** error
);

static void realmheart_application_dbus_unregister(
    GApplication* application,
    GDBusConnection* connection,
    const gchar* object_path
);

G_DEFINE_TYPE(
    RealmheartApplication,
    realmheart_application,
    GTK_TYPE_APPLICATION
)

void realmheart_application_class_init(RealmheartApplicationClass* klass) {
    auto* application_class = G_APPLICATION_CLASS(klass);
    application_class->dbus_register = realmheart_application_dbus_register;
    application_class->dbus_unregister = realmheart_application_dbus_unregister;
}

void realmheart_application_init(RealmheartApplication*) {}

gboolean realmheart_application_dbus_register(
    GApplication* application,
    GDBusConnection* connection,
    const gchar* object_path,
    GError** error
) {
    auto* context = static_cast<LockControlRegistrationContext*>(
        g_object_get_data(G_OBJECT(application), "realmheart-lock-control")
    );
    if (context == nullptr || context->node == nullptr) {
        g_set_error(
            error,
            G_IO_ERROR,
            G_IO_ERROR_FAILED,
            "Realmheart lock control was not initialized before registration"
        );
        return FALSE;
    }

    auto* parent_class = G_APPLICATION_CLASS(realmheart_application_parent_class);
    if (parent_class->dbus_register != nullptr &&
        !parent_class->dbus_register(application, connection, object_path, error)) {
        return FALSE;
    }

    const GDBusInterfaceInfo* interface_info =
        g_dbus_node_info_lookup_interface(
            context->node,
            "dev.realmheart.ShellControl"
        );
    if (interface_info == nullptr) {
        g_set_error(
            error,
            G_IO_ERROR,
            G_IO_ERROR_FAILED,
            "Realmheart lock control interface is missing"
        );
        if (parent_class->dbus_unregister != nullptr) {
            parent_class->dbus_unregister(application, connection, object_path);
        }
        return FALSE;
    }

    context->registration = g_dbus_connection_register_object(
        connection,
        "/dev/realmheart/ShellControl",
        const_cast<GDBusInterfaceInfo*>(interface_info),
        &kLockControlVtable,
        context,
        nullptr,
        error
    );
    if (context->registration == 0) {
        if (parent_class->dbus_unregister != nullptr) {
            parent_class->dbus_unregister(application, connection, object_path);
        }
        return FALSE;
    }
    return TRUE;
}

void realmheart_application_dbus_unregister(
    GApplication* application,
    GDBusConnection* connection,
    const gchar* object_path
) {
    auto* context = static_cast<LockControlRegistrationContext*>(
        g_object_get_data(G_OBJECT(application), "realmheart-lock-control")
    );
    if (context != nullptr && context->registration != 0) {
        g_dbus_connection_unregister_object(connection, context->registration);
        context->registration = 0;
    }
    auto* parent_class = G_APPLICATION_CLASS(realmheart_application_parent_class);
    if (parent_class->dbus_unregister != nullptr) {
        parent_class->dbus_unregister(application, connection, object_path);
    }
}

void activate_shell(GtkApplication*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->activate();
}

void toggle_right_sidebar_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->toggle_right_sidebar();
}

void toggle_companion_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->toggle_companion_widget();
}

void show_companion_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->show_companion_widget();
}

void hide_companion_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->hide_companion_widget();
}

void toggle_companion_panel_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->toggle_companion_panel();
}

void show_osd_volume_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->show_osd_volume();
}

void show_osd_brightness_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->show_osd_brightness();
}

void toggle_bar_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->toggle_bar();
}

void toggle_character_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->toggle_character();
}

void set_character_hair_mode_action(
    GSimpleAction*,
    GVariant* parameter,
    gpointer user_data
) {
    if (parameter == nullptr) return;
    static_cast<ShellRuntime*>(user_data)->set_character_hair_mode(
        g_variant_get_string(parameter, nullptr)
    );
}

void take_screenshot_full_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->take_screenshot_full();
}

void take_screenshot_area_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->take_screenshot_area();
}

void extract_ocr_area_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->extract_ocr_area();
}

void launch_launcher_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->launch_launcher();
}

void launch_launcher_query_action(
    GSimpleAction*,
    GVariant* parameter,
    gpointer user_data
) {
    if (parameter == nullptr) return;
    static_cast<ShellRuntime*>(user_data)->launch_launcher_query(
        g_variant_get_string(parameter, nullptr)
    );
}

void toggle_workspace_overview_action(
    GSimpleAction*,
    GVariant*,
    gpointer user_data
) {
    static_cast<ShellRuntime*>(user_data)->toggle_workspace_overview();
}

void toggle_mana_cores_action(
    GSimpleAction*,
    GVariant*,
    gpointer user_data
) {
    static_cast<ShellRuntime*>(user_data)->toggle_mana_cores();
}

void set_wallpaper_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->set_wallpaper();
}

void set_wallpaper_path_action(GSimpleAction*, GVariant* parameter, gpointer user_data) {
    if (parameter == nullptr) return;
    static_cast<ShellRuntime*>(user_data)->set_wallpaper(
        g_variant_get_string(parameter, nullptr)
    );
}

void set_wallpaper_backend_action(GSimpleAction*, GVariant* parameter, gpointer user_data) {
    if (parameter == nullptr) return;
    static_cast<ShellRuntime*>(user_data)->switch_wallpaper_backend(
        g_variant_get_string(parameter, nullptr)
    );
}

void wallpaper_backend_status_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->show_wallpaper_backend_status();
}

void generate_theme_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->generate_theme();
}

void start_recording_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->start_recording();
}

void stop_recording_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->stop_recording();
}

void toggle_notes_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->toggle_notes();
}

void lock_session_action(GSimpleAction*, GVariant* parameter, gpointer user_data) {
    const char* request_token = parameter != nullptr
        ? g_variant_get_string(parameter, nullptr)
        : "";
    static_cast<ShellRuntime*>(user_data)->lock_session(request_token);
}

void open_logout_menu_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->open_logout_menu();
}

void restart_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->restart();
}

void quit_action(GSimpleAction*, GVariant*, gpointer user_data) {
    static_cast<ShellRuntime*>(user_data)->quit();
}

constexpr GActionEntry kShellActions[] = {
    {"sidebar-right-toggle", toggle_right_sidebar_action, nullptr, nullptr, nullptr, {}},
    {"companion-toggle", toggle_companion_action, nullptr, nullptr, nullptr, {}},
    {"companion-show", show_companion_action, nullptr, nullptr, nullptr, {}},
    {"companion-hide", hide_companion_action, nullptr, nullptr, nullptr, {}},
    {"companion-panel", toggle_companion_panel_action, nullptr, nullptr, nullptr, {}},
    {"bar-toggle", toggle_bar_action, nullptr, nullptr, nullptr, {}},
    {"character-toggle", toggle_character_action, nullptr, nullptr, nullptr, {}},
    {"character-hair-mode", set_character_hair_mode_action, "s", nullptr, nullptr, {}},
    {"osd-volume", show_osd_volume_action, nullptr, nullptr, nullptr, {}},
    {"osd-brightness", show_osd_brightness_action, nullptr, nullptr, nullptr, {}},
    {"lock-session", lock_session_action, "s", nullptr, nullptr, {}},
    {"logout-menu", open_logout_menu_action, nullptr, nullptr, nullptr, {}},
    {"restart", restart_action, nullptr, nullptr, nullptr, {}},
    {"screenshot-full", take_screenshot_full_action, nullptr, nullptr, nullptr, {}},
    {"screenshot-area", take_screenshot_area_action, nullptr, nullptr, nullptr, {}},
    {"extract-ocr", extract_ocr_area_action, nullptr, nullptr, nullptr, {}},
    {"start-recording", start_recording_action, nullptr, nullptr, nullptr, {}},
    {"stop-recording", stop_recording_action, nullptr, nullptr, nullptr, {}},
    {"toggle-notes", toggle_notes_action, nullptr, nullptr, nullptr, {}},
    {"set-wallpaper", set_wallpaper_action, nullptr, nullptr, nullptr, {}},
    {"set-wallpaper-path", set_wallpaper_path_action, "s", nullptr, nullptr, {}},
    {"set-wallpaper-backend", set_wallpaper_backend_action, "s", nullptr, nullptr, {}},
    {"wallpaper-backend-status", wallpaper_backend_status_action, nullptr, nullptr, nullptr, {}},
    {"generate-theme", generate_theme_action, nullptr, nullptr, nullptr, {}},
    {"launch-launcher", launch_launcher_action, nullptr, nullptr, nullptr, {}},
    {"launch-launcher-query", launch_launcher_query_action, "s", nullptr, nullptr, {}},
    {"workspace-overview-toggle", toggle_workspace_overview_action, nullptr, nullptr, nullptr, {}},
    {"mana-cores-toggle", toggle_mana_cores_action, nullptr, nullptr, nullptr, {}},
    {"quit", quit_action, nullptr, nullptr, nullptr, {}},
};

} // namespace

int run_shell(
    wallpaper::WallpaperBackendType wallpaper_backend,
    int restart_readiness_fd
) {
    GtkApplication* application = GTK_APPLICATION(g_object_new(
        realmheart_application_get_type(),
        "application-id", realmheart::core::shell_application_id().data(),
        "flags", G_APPLICATION_DEFAULT_FLAGS,
        nullptr
    ));
    const guint sigterm_source = g_unix_signal_add(
        SIGTERM,
        +[](gpointer data) -> gboolean {
            g_application_quit(G_APPLICATION(data));
            return G_SOURCE_CONTINUE;
        },
        application
    );
    const guint sigint_source = g_unix_signal_add(
        SIGINT,
        +[](gpointer data) -> gboolean {
            g_application_quit(G_APPLICATION(data));
            return G_SOURCE_CONTINUE;
        },
        application
    );

    auto lock_control_context = std::make_unique<LockControlRegistrationContext>();
    lock_control_context->node = g_dbus_node_info_new_for_xml(
        kLockControlXml,
        nullptr
    );
    if (lock_control_context->node == nullptr) {
        std::cerr << "Unable to initialize native lock control interface\n";
        if (restart_readiness_fd >= 0) {
            static_cast<void>(core::restart_handshake::send_message(
                restart_readiness_fd,
                core::restart_handshake::MessageType::Failure,
                EPROTO
            ));
            ::close(restart_readiness_fd);
        }
        if (sigterm_source != 0) g_source_remove(sigterm_source);
        if (sigint_source != 0) g_source_remove(sigint_source);
        g_object_unref(application);
        return 1;
    }
    g_object_set_data(
        G_OBJECT(application),
        "realmheart-lock-control",
        lock_control_context.get()
    );

    GError* application_registration_error = nullptr;
    if (!g_application_register(
            G_APPLICATION(application),
            nullptr,
            &application_registration_error
        )) {
        std::cerr << "Unable to register Realmheart shell application: "
                  << (application_registration_error != nullptr
                          ? application_registration_error->message
                          : "unknown error")
                  << '\n';
        if (restart_readiness_fd >= 0) {
            static_cast<void>(core::restart_handshake::send_message(
                restart_readiness_fd,
                core::restart_handshake::MessageType::Failure,
                EIO
            ));
            ::close(restart_readiness_fd);
        }
        g_clear_error(&application_registration_error);
        if (sigterm_source != 0) g_source_remove(sigterm_source);
        if (sigint_source != 0) g_source_remove(sigint_source);
        g_object_unref(application);
        g_dbus_node_info_unref(lock_control_context->node);
        return 1;
    }

    // Registration establishes whether this process owns the unique shell.
    // Do not touch compositor-global state or construct a runtime for a remote
    // invocation: its destructor must never reset the primary shell's jail.
    if (g_application_get_is_remote(G_APPLICATION(application))) {
        if (sigterm_source != 0) g_source_remove(sigterm_source);
        if (sigint_source != 0) g_source_remove(sigint_source);
        g_object_unref(application);
        g_dbus_node_info_unref(lock_control_context->node);
        return 0;
    }

    auto runtime = std::make_unique<ShellRuntime>(
        application,
        wallpaper_backend,
        restart_readiness_fd
    );
    lock_control_context->runtime = runtime.get();

    // Safety: a previous session that died while the lockscreen bind jail
    // was active would leave every compositor keybind dead. Reset the submap
    // only after primary-instance detection above.
    if (!services::HyprlandWorkspaces::set_submap("reset")) {
        std::cerr << "[Lockscreen] refusing to start while compositor bind-map reset failed\n";
        lock_control_context->runtime = nullptr;
        runtime.reset();
        g_object_unref(application);
        g_dbus_node_info_unref(lock_control_context->node);
        return 1;
    }

    g_action_map_add_action_entries(
        G_ACTION_MAP(application),
        kShellActions,
        static_cast<gint>(sizeof(kShellActions) / sizeof(kShellActions[0])),
        runtime.get()
    );

    g_signal_connect(
        application,
        "activate",
        G_CALLBACK(activate_shell),
        runtime.get()
    );

    int status = g_application_run(G_APPLICATION(application), 0, nullptr);

    // A replacement that registered but never reached activate() must report
    // failure instead of silently letting the old shell assume readiness.
    runtime->report_restart_startup_failure(
        status != 0 ? EIO : EPROTO
    );

    auto restart_handoff = runtime->take_restart_handoff();
    bool restart_recovery_reexec = false;
    if (restart_handoff) {
        // GTK's single-instance registration is released when
        // g_application_run() returns. The runtime and process remain alive
        // while the helper starts the replacement; a failure re-execs this
        // same process so the old shell has an explicit rollback path rather
        // than treating helper exec as readiness.

        const bool release_sent = core::restart_handshake::send_message(
            restart_handoff->fd,
            core::restart_handshake::MessageType::ReleaseOld
        );
        core::restart_handshake::Message replacement_message;
        const int release_error = release_sent ? 0 :
            (errno != 0 ? errno : EIO);
        const bool replacement_ready =
            release_sent && core::restart_handshake::wait_for_message(
                restart_handoff->fd,
                replacement_message,
                core::restart_handshake::kTimeoutMilliseconds
            ) && replacement_message.type ==
                core::restart_handshake::MessageType::ShellReady;
        const int replacement_error =
            replacement_ready
                ? 0
                : (replacement_message.type ==
                        core::restart_handshake::MessageType::Failure
                    ? replacement_message.code
                    : (errno != 0 ? errno :
                        (release_sent ? EPROTO : release_error)));
        ::close(restart_handoff->fd);

        if (!replacement_ready) {
            if (restart_handoff->replacement_pid > 0) {
                static_cast<void>(::kill(
                    restart_handoff->replacement_pid,
                    SIGTERM
                ));
                int child_status = 0;
                for (int attempt = 0; attempt < 20; ++attempt) {
                    const pid_t waited = ::waitpid(
                        restart_handoff->replacement_pid,
                        &child_status,
                        WNOHANG
                    );
                    if (waited == restart_handoff->replacement_pid ||
                        (waited < 0 && errno == ECHILD)) {
                        break;
                    }
                    if (waited < 0 && errno != EINTR) break;
                    static_cast<void>(::poll(nullptr, 0, 25));
                }
                if (::kill(restart_handoff->replacement_pid, 0) == 0) {
                    static_cast<void>(::kill(
                        restart_handoff->replacement_pid,
                        SIGKILL
                    ));
                }
                while (::waitpid(
                           restart_handoff->replacement_pid,
                           &child_status,
                           0
                       ) < 0 && errno == EINTR) {
                }
            }

            const int logged_error = replacement_error > 0
                ? replacement_error
                : EPROTO;
            std::cerr << "Realmheart restart replacement failed: "
                      << std::strerror(logged_error)
                      << "; restoring the current shell process\n";
            restart_recovery_reexec = true;
        }
    }

    if (sigterm_source != 0) g_source_remove(sigterm_source);
    if (sigint_source != 0) g_source_remove(sigint_source);

    // Controllers own GTK windows and callbacks; destroy them while the
    // GtkApplication/display are still valid.
    lock_control_context->runtime = nullptr;
    runtime.reset();
    core::shared_task_executor().shutdown();
    g_object_unref(application);
    g_dbus_node_info_unref(lock_control_context->node);

    if (restart_recovery_reexec && restart_handoff) {
        const std::string executable = current_executable_path();
        ::execl(
            executable.c_str(),
            executable.c_str(),
            "--shell",
            "--wallpaper-backend",
            restart_handoff->backend_name.c_str(),
            static_cast<char*>(nullptr)
        );
        std::cerr << "Unable to restore Realmheart after restart failure: "
                  << std::strerror(errno) << '\n';
        return 1;
    }
    return status;
}

int run_shell_lifetime_stress(
    wallpaper::WallpaperBackendType wallpaper_backend,
    int iterations
) {
    if (iterations <= 0) return 2;

    const auto config_root = std::filesystem::temp_directory_path() /
        ("realmheart-lifetime-stress-" + std::to_string(::getpid()));
    std::error_code filesystem_error;
    std::filesystem::remove_all(config_root, filesystem_error);
    filesystem_error.clear();
    std::filesystem::create_directories(config_root, filesystem_error);
    if (filesystem_error) {
        std::cerr << "Unable to create lifetime-stress config directory: "
                  << filesystem_error.message() << '\n';
        return 1;
    }
    g_setenv("XDG_CONFIG_HOME", config_root.c_str(), TRUE);

    const auto drain_main_context = [](std::chrono::milliseconds duration) {
        const auto deadline = std::chrono::steady_clock::now() + duration;
        do {
            while (g_main_context_pending(nullptr)) {
                g_main_context_iteration(nullptr, FALSE);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        } while (std::chrono::steady_clock::now() < deadline);
    };

    for (int iteration = 0; iteration < iterations; ++iteration) {
        GtkApplication* application = gtk_application_new(
            nullptr,
            G_APPLICATION_NON_UNIQUE
        );
        GError* registration_error = nullptr;
        if (!g_application_register(
                G_APPLICATION(application), nullptr, &registration_error
            )) {
            std::cerr << "Lifetime-stress application registration failed: "
                      << (registration_error != nullptr
                              ? registration_error->message
                              : "unknown error")
                      << '\n';
            g_clear_error(&registration_error);
            g_object_unref(application);
            std::filesystem::remove_all(config_root, filesystem_error);
            return 1;
        }

        auto runtime = std::make_unique<ShellRuntime>(
            application, wallpaper_backend
        );
        runtime->activate();
        runtime->inject_stress_notifications(150);
        runtime->toggle_right_sidebar();
        runtime->show_osd_volume();
        runtime->show_osd_brightness();
        drain_main_context(std::chrono::milliseconds(80));
        runtime->toggle_right_sidebar();
        drain_main_context(std::chrono::milliseconds(30));

        runtime.reset();
        // Drain callbacks that were queued immediately before destruction. Their
        // lifetime tokens must discard them without dereferencing dead owners.
        drain_main_context(std::chrono::milliseconds(30));
        g_object_unref(application);
    }

    std::filesystem::remove_all(config_root, filesystem_error);
    core::shared_task_executor().shutdown();
    std::cout << "Realmheart lifetime stress passed " << iterations
              << " iterations\n";
    return 0;
}

} // namespace realmheart::ui
