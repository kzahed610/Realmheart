#pragma once

#include "services/companion/BehaviourCore.hpp"
#include "services/companion/CaptureService.hpp"
#include "services/companion/PanelDocument.hpp"
#include "services/companion/SessionBridge.hpp"
#include "services/companion/VoiceConfig.hpp"
#include "ui/companion/CompanionAnnotation.hpp"
#include "ui/companion/CompanionPanel.hpp"

#include <gtk/gtk.h>

#include <atomic>
#include <deque>
#include <future>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace realmheart::ui::companion {

// Home-widget controller (Architecture §5.1): owns the BehaviourCore, the
// layer-shell widget window, and the top-centre edge hotspot. Core effects
// drive surface state; the optional effect hook receives effects the surface
// does not consume itself (bridge wiring lands with the controller consumer).
class CompanionController {
public:
    using EffectHook = std::function<void(const services::companion::Effect&)>;

    CompanionController(GtkApplication* application, int monitor_index = -1);
    ~CompanionController();

    CompanionController(const CompanionController&) = delete;
    CompanionController& operator=(const CompanionController&) = delete;

    void set_effect_hook(EffectHook hook) { effect_hook_ = std::move(hook); }

    void toggle();
    void show();
    void hide();
    [[nodiscard]] bool visible() const { return revealed_; }
    [[nodiscard]] GtkWidget* window() const { return window_; }

    // Morph parameter for the silhouette: 1.0 = docked at the top edge
    // (outward-curved junctions), 0.0 = free rectangle with border radius.
    void set_docked_fraction(double docked);
    [[nodiscard]] double docked_fraction_for_draw() const { return docked_fraction_; }

    // Detached panel (Architecture §5.3): shown on demand, owned here.
    void show_panel_document(services::companion::PanelDocument document, std::string title);
    void hide_panel();
    void toggle_demo_panel();
    void show_demo_panel();
    void present_demo_inbox_card();

private:
    struct BridgeCommand {
        enum class Kind {
            Submit,
            Cancel,
            NewSession,
        };
        Kind kind = Kind::Submit;
        std::string core_token;
        std::string text;
        bool hidden = false;
        std::vector<std::string> attachments{}; // capture file paths (panel images)
    };

    struct MarshaledCall {
        guint source_id = 0;
        void* data = nullptr;
        std::function<void(void*)> destroy;
    };

    struct MarshaledBridgeEvent {
        CompanionController* self = nullptr;
        services::companion::BridgeEvent event;
    };

    struct MarshaledCoreEvent {
        CompanionController* self = nullptr;
        services::companion::CompanionEvent event;
    };

    struct TimeoutPayload {
        CompanionController* self = nullptr;
        services::companion::TimeoutKind kind = services::companion::TimeoutKind::SilenceAfterWake;
        std::uint64_t generation = 0;
    };

    void build_window();
    void build_hotspot();
    void start_panel_listener();
    void stop_panel_listener();
    std::string dispatch_panel_payload(const std::string& line);
    static gboolean on_panel_incoming(GSocketService* /*service*/, GSocketConnection* connection,
                                      GObject* /*source*/, gpointer data);
    static void on_panel_read_finish(GObject* source, GAsyncResult* result, gpointer data);
    static gboolean on_panel_read_timeout(gpointer data);
    void apply_effects(const std::vector<services::companion::Effect>& effects);
    void set_revealed(bool revealed);
    void start_bridge_worker();
    void stop_bridge_worker();
    void bridge_worker_loop();
    void enqueue_bridge_command(BridgeCommand command);
    void marshal_bridge_event(services::companion::BridgeEvent event);
    void marshal_core_event(services::companion::CompanionEvent event);
    void handle_bridge_event(services::companion::BridgeEvent&& event);
    static gboolean on_marshaled_bridge_event(gpointer data);
    static gboolean on_marshaled_core_event(gpointer data);
    void update_input_region(int width, int height);
    void append_transcript(const std::string& text, bool from_user);
    void present_inbox_card(const std::string& notice_id, const std::string& summary);
    void dismiss_inbox_card(const std::string& notice_id);
    CompanionAnnotation& ensure_annotation();
    void begin_manual_capture();
    void finish_manual_capture(services::companion::CaptureServiceOutcome outcome,
                               std::uint64_t generation);
    void clear_override();
    void pump_hidden_queue();
    void settle_outstanding_token(const std::string& token, bool failed, bool not_admitted = false);
    [[nodiscard]] std::string monitor_connector() const;
    [[nodiscard]] int monitor_scale_factor() const;
    // nullopt = probe failed (caller fails closed to blocked).
    [[nodiscard]] std::optional<bool> active_window_blocked(
        const realmheart::screenshot::PixelRect& logical_crop) const;
    void set_subtitle(const std::string& text);
    void submit_entry_text();
    // Runs one core event, applies its effects, and returns them so callers
    // can tell acceptance (SendPrompt/SendHeldStatus) from a silent drop.
    std::vector<services::companion::Effect> fire_core(const services::companion::CompanionEvent& event);

    static gboolean on_core_timeout(gpointer data);
    static void on_entry_activate(GtkEntry* /*entry*/, gpointer data);
    static void on_send_clicked(GtkButton* /*button*/, gpointer data);
    static void on_hotspot_clicked(GtkButton* /*button*/, gpointer data);
    static void on_new_session_clicked(GtkButton* /*button*/, gpointer data);
    static void on_mark_clicked(GtkButton* /*button*/, gpointer data);
    static void on_override_clicked(GtkButton* /*button*/, gpointer data);
    static void on_inbox_dismiss_clicked(GtkButton* button, gpointer data);
    static void on_backdrop_resize(GtkWidget* widget, int width, int height, gpointer data);
    static gboolean on_hotspot_tick(GtkWidget* widget, GdkFrameClock* /*clock*/, gpointer data);

    GtkApplication* application_ = nullptr;
    int monitor_index_ = -1;
    services::companion::BehaviourCore core_;
    EffectHook effect_hook_;

    GtkWidget* window_ = nullptr;
    GtkWidget* hotspot_window_ = nullptr;
    GtkWidget* reveal_ = nullptr;
    GtkWidget* backdrop_fill_ = nullptr;
    GtkWidget* backdrop_contour_ = nullptr;
    GtkWidget* transcript_label_ = nullptr;
    GtkWidget* scrolled_ = nullptr;
    GtkWidget* subtitle_label_ = nullptr;
    GtkWidget* status_label_ = nullptr;
    GtkWidget* entry_ = nullptr;
    GtkWidget* inbox_box_ = nullptr;
    std::map<std::string, GtkWidget*> inbox_cards_;
    std::unique_ptr<CompanionPanel> panel_;
    std::unique_ptr<CompanionAnnotation> annotation_;
    std::shared_ptr<std::atomic_bool> alive_ = std::make_shared<std::atomic_bool>(true);
    std::uint64_t annotation_gen_ = 0;
    GtkWidget* override_button_ = nullptr;
    std::vector<std::string> pending_override_paths_;
    std::uint64_t pending_override_gen_ = 0;
    struct OutstandingInfo {
        gint64 deadline_us = 0;
        bool external = false; // ext-hidden-* tokens only (TTL applies)
        std::string text;      // external: queued message (for one requeue)
        bool requeued = false;
    };
    std::map<std::string, OutstandingInfo> outstanding_tokens_;
    bool gateway_reachable_ = false;
    services::companion::VoiceConfig voice_config_;
    bool voice_config_loaded_ = false;
    std::thread voice_setup_thread_;
    std::atomic<bool> voice_setup_running_{false};
    std::atomic<bool> voice_setup_cancel_{false};
    std::string last_voice_setup_;
    std::string voice_config_load_error_;
    services::companion::VoiceConfig& voice_config();
    gint64 hidden_hold_until_us_ = 0; // busy/not-admitted hold: pump suppressed until then
    guint hidden_hold_source_id_ = 0;
    std::deque<std::pair<std::string, bool>> pending_hidden_; // (text, already-requeued)

    // Panel socket listener (plugin transport): newline-JSON over UDS.
    struct CaptureFlight {
        std::shared_ptr<std::atomic_bool> alive;
        CompanionController* self = nullptr;
        services::companion::CaptureServiceOutcome* outcome = nullptr;
        std::uint64_t generation = 0;
    };
    static gboolean on_capture_flight_done(gpointer data);
    struct PanelReadState {
        CompanionController* self = nullptr; // nulled on stop; callback then only cleans up
        GSocketConnection* connection = nullptr;
        GInputStream* input = nullptr;
        GOutputStream* output = nullptr;
        std::string buffer;
        char chunk[8192] = {};
        guint timeout_id = 0;
        gint64 deadline_us = 0; // absolute per-connection deadline (monotonic)
    };
    GSocketService* panel_service_ = nullptr;
    guint panel_incoming_handler_ = 0;
    std::string panel_socket_path_;
    std::uint64_t panel_socket_dev_ = 0; // inode recorded at bind; stop unlinks only on match
    std::uint64_t panel_socket_ino_ = 0;
    int panel_lock_fd_ = -1; // flock held for listener lifetime (atomic ownership)
    std::set<PanelReadState*> panel_reads_;
    std::uint64_t panel_notice_seq_ = 0;

    std::string transcript_text_;
    bool revealed_ = false;
    double docked_fraction_ = 1.0;
    std::map<services::companion::TimeoutKind, std::pair<guint, TimeoutPayload*>> timeouts_;
    int hotspot_region_width_ = 0;
    int hotspot_region_height_ = 0;

    // Bridge worker (slice 2): owns the SessionBridge on its own thread;
    // commands flow UI→worker, events marshal back via idle callbacks.
    std::future<void> bridge_future_;
    std::atomic<bool> bridge_stop_{false};
    std::atomic<services::companion::SessionBridge*> worker_bridge_{nullptr};
    std::mutex bridge_mutex_;
    std::condition_variable bridge_cv_;
    std::deque<BridgeCommand> bridge_commands_;
    std::mutex marshaled_mutex_;
    std::vector<MarshaledCall> marshaled_calls_;
};

} // namespace realmheart::ui::companion
