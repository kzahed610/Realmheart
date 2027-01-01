#pragma once

#include "services/HyprlandEventMonitor.hpp"
#include "services/HyprlandSession.hpp"
#include "services/companion/BehaviourCore.hpp"
#include "services/companion/CaptureService.hpp"
#include "services/companion/LiveMemoryStore.hpp"
#include "services/companion/LiveSessionController.hpp"
#include "services/companion/LiveProfileService.hpp"
#include "services/companion/LiveSummaryService.hpp"
#include "services/companion/CursorEvader.hpp"
#include "services/companion/PanelDocument.hpp"
#include "services/companion/SessionBridge.hpp"
#include "services/companion/VoiceCapture.hpp"
#include "services/companion/VoiceConfig.hpp"
#include "services/companion/VoiceVad.hpp"
#include "services/companion/WakeSpotter.hpp"
#include "ui/companion/CompanionPanel.hpp"

#include <gtk/gtk.h>

#ifdef REALMHEART_HAVE_WEAUDIO_AEC
#include <modules/audio_processing/include/audio_processing.h>
#endif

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
    void note_proactivity_paused();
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
    void show_realworld_panel();
    void show_stress_panel();
    void show_flowtest_panel();
    void present_demo_inbox_card();

private:
    struct BridgeCommand {
        enum class Kind {
            Submit,
            Cancel,
            Rewind,
            NewSession,
            RespondApproval,
        };
        Kind kind = Kind::Submit;
        std::string core_token;
        std::string text;
        std::string api_prefix; // H-traces: model-side only, never display text
        bool hidden = false;
        std::vector<std::string> attachments{}; // capture file paths (panel images)
        // RespondApproval payload (Hermes approval.respond RPC).
        std::string approval_session_id{};
        std::string approval_prompt_id{};
        long long approval_generation = 0;
        std::string approval_choice{};
        std::vector<long long> approval_include{};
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

    struct MarshaledLiveEvent {
        CompanionController* self = nullptr;
        services::companion::LiveControllerEvent event;
    };

    struct MarshaledLiveSummary {
        CompanionController* self = nullptr;
        services::companion::LiveSummaryOutcome outcome;
    };

    struct MarshaledLiveProfile {
        CompanionController* self = nullptr;
        services::companion::LiveProfileOutcome outcome;
    };

    struct MarshaledLiveStdContext {
        CompanionController* self = nullptr;
        services::companion::LiveSummaryOutcome outcome;
    };

    struct DeferredRefresh {
        CompanionController* self = nullptr;
    };

    struct MarshaledSeeded {
        CompanionController* self = nullptr;
        std::vector<std::pair<std::string, bool>>* rows = nullptr;
        long long transcript_generation = 0;
    };

    struct MarshaledText {
        CompanionController* self = nullptr;
        std::string text;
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
    std::string dispatch_panel_payload_inner(const std::string& line);
    static gboolean on_panel_incoming(GSocketService* /*service*/, GSocketConnection* connection,
                                      GObject* /*source*/, gpointer data);
    static void on_panel_read_finish(GObject* source, GAsyncResult* result, gpointer data);
    static gboolean on_panel_read_timeout(gpointer data);
    void apply_effects(const std::vector<services::companion::Effect>& effects);
    // instant=true: jump the clip to its target with no animation
    // (live voice-mute teardown — animated conceal raced the strip-exit
    // width animation and the widget flashed/stuck open, owner-hit).
    void set_revealed(bool revealed, bool grab_focus = true, bool instant = false);
    void start_bridge_worker();
    void stop_bridge_worker();
    void bridge_worker_loop();
    void enqueue_bridge_command(BridgeCommand command);
    void marshal_bridge_event(services::companion::BridgeEvent event);
    void marshal_core_event(services::companion::CompanionEvent event);
    void marshal_live_event(services::companion::LiveControllerEvent event);
    // Settings refresh deferred to idle: dropdown handlers run inside
    // GTK's notify::selected emission (popover activation in flight);
    // replacing dropdown models synchronously there frees list items the
    // popover still references -> SEGV (live-verified 2026-12-26 x3).
    void defer_refresh_settings_view();
    static gboolean on_deferred_refresh(gpointer data);
    void handle_live_event(services::companion::LiveControllerEvent&& event);
    static gboolean on_marshaled_live_event(gpointer data);
    // Hermes approvals popup (owner 2026-12-31): any-session
    // approval.request control events queue here; one centered popup
    // at a time answers via the HOME bridge's approval.respond RPC.
    struct ApprovalPrompt {
        std::string session_id;
        std::string prompt_id;
        long long generation = 0;
        std::string command;
        std::string description;
        std::string kind;
        std::string why;
        std::vector<std::string> choices;
        std::vector<long long> job_indexes;
        std::vector<std::string> job_summaries;
        double deadline_at = 0.0;
    };
    std::map<std::string, ApprovalPrompt> approval_pending_; // key: session\nprompt
    std::string approval_showing_key_;
    GtkWidget* approval_window_ = nullptr;
    void handle_approval_requested(ApprovalPrompt prompt);
    void handle_approval_settled(const std::string& session_id, const std::string& prompt_id);
    void show_next_approval();
    void close_approval_popup();
    void respond_to_approval(const std::string& choice);
    static void on_approval_button_clicked(GtkButton* button, gpointer data);
    static gboolean on_approval_key_pressed(GtkEventControllerKey* controller,
                                            guint keyval, guint keycode, guint state,
                                            gpointer data);
    void on_approval_window_destroy();
    // Epoch-end summary loop (Phase 4): async throwaway-session summary +
    // HOME pointer note (mirror-gated). Pending derives from store state.
    bool live_summary_inflight_ = false;
    // Summary-job generation: incremented on fresh (new-session) starts so
    // a still-running job's write can be discarded instead of resurrecting
    // summary files the fresh epoch just deleted.
    long long live_summary_generation_ = 0;
    long long live_summary_job_generation_ = 0;
    void maybe_start_live_summary();
    // Mode-switch bridges (owner design 2026-12-27): Live->Standard lazy
    // pointer prefix attached to the next Standard submit (never sent if
    // the user flips back first); Standard->Live context seed at epoch
    // start (verbatim tail if small, cached summary if large).
    bool live_pointer_pending_ = false;
    bool live_prep_pending_wake_ = false;
    bool live_prep_from_wake_ = false;
    bool live_prep_blocked_ = false;
    bool live_started_received_ = false;
    bool live_connect_speech_seen_ = false;
    int live_connect_above_ = 0;
    guint live_connect_watch_source_ = 0;
    static gboolean on_live_connect_timeout(gpointer data);
    bool live_prep_forced_ = false;
    guint live_prep_timeout_source_ = 0;
    bool live_std_context_inflight_ = false;
    [[nodiscard]] std::string build_pending_live_pointer_prefix();
    // Proactivity desk (owner design 2026-12-27): spoken proactive items
    // route to the live model when Live is active/selected instead of
    // Standard TTS — one core engine, mode-aware delivery at the widget.
    std::string live_proactive_pending_;
    bool live_initiated_proactive_ = false;
    gint64 live_last_user_ts_us_ = 0;
    guint live_idle_watch_source_ = 0;
    // user_owned: the text answers the user's own request (detached
    // delegation result) — the pause sentinel must not block epoch
    // initiation for it (owner-hit 2026-12-29: reminder result fell
    // back to garbled TTS instead of re-triggering the live model).
    // direct: inject the text into the live model verbatim on epoch
    // start instead of a hidden-alert phrasing turn (user-owned
    // results are already final agent text — no narration round-trip).
    bool live_deliver_proactive_speech(const std::string& text, bool user_owned = false,
                                       bool direct = false);
    // In-flight hidden alert submitted to the LIVE bridge (owner design:
    // session agent phrases it, reply injected). Requeued to HOME queue
    // if the epoch ends before the reply lands.
    bool live_alert_via_live_ = false;
    int live_alert_retry_count_ = 0; // LIVE-lane phrasing retries (no HOME fallback)
    bool live_direct_inject_ = false; // pending proactive text injects verbatim (no phrasing turn)
    std::string live_alert_text_;
    void requeue_live_alert_to_home();
    // Heartbeat activity stamp (throttled 5s): live turns must count as
    // agent activity or the idle heartbeat checker fires mid-conversation
    // (plugin stamps Hermes turns; live small talk never reaches Hermes).
    gint64 live_last_stamp_us_ = 0;
    void touch_activity_stamp();
    static gboolean on_live_idle_watch(gpointer data);
    void maybe_start_live_standard_context();
    void maybe_release_live_prep();
    static gboolean on_live_prep_timeout(gpointer data);
    void handle_live_summary_done(services::companion::LiveSummaryOutcome outcome);
    void marshal_live_summary(services::companion::LiveSummaryOutcome outcome);
    static gboolean on_marshaled_live_summary(gpointer data);
    // Live profile generation/refresh (Phase 4): hash-stale check at epoch
    // start triggers a background throwaway-session regen; Settings shows
    // status + a manual Refresh button. Applied from the NEXT epoch (the
    // running epoch keeps serving the stale profile per plan).
    bool live_profile_inflight_ = false;
    std::string live_applied_profile_text_;
    GtkWidget* live_profile_label_ = nullptr;
    GtkWidget* live_profile_refresh_btn_ = nullptr;
    // Live transcript UI (Phase 4): count label + viewer window +
    // prune/clear (blocked mid-epoch; clear keeps the profile).
    GtkWidget* live_transcript_label_ = nullptr;
    GtkWidget* live_transcript_window_ = nullptr;
    GtkWidget* live_transcript_text_ = nullptr;
    void update_live_transcript_label();
    void refresh_live_transcript_view();
    static void on_live_transcript_view_clicked(GtkButton* /*button*/, gpointer data);
    static void on_live_transcript_prune_clicked(GtkButton* /*button*/, gpointer data);
    static void on_live_transcript_clear_clicked(GtkButton* /*button*/, gpointer data);
    static void on_live_transcript_clear_chosen(GObject* source, GAsyncResult* result,
                                                gpointer data);
    static void on_live_transcript_window_destroy(GtkWidget* /*widget*/, gpointer data);
    // TPM estimator (Phase 4): rolling 60s prompt-token window (worst-case
    // metering) + per-epoch sum; >45k/min requests proactive rotation.
    GtkWidget* live_usage_label_ = nullptr;
    services::companion::LiveTokenWindow live_usage_window_;
    long long live_usage_epoch_prompt_ = 0;
    long long live_usage_turns_ = 0;
    bool live_quota_warned_ = false;
    void update_live_usage_label();
    // Append this epoch's usage totals to live/usage.jsonl (seed tuning data).
    void persist_live_usage();
    void maybe_start_live_profile_refresh();
    void handle_live_profile_done(services::companion::LiveProfileOutcome outcome);
    void marshal_live_profile(services::companion::LiveProfileOutcome outcome);
    static gboolean on_marshaled_live_profile(gpointer data);
    void marshal_live_std_context(services::companion::LiveSummaryOutcome outcome);
    static gboolean on_marshaled_live_std_context(gpointer data);
    static void on_live_profile_refresh_clicked(GtkButton* /*button*/, gpointer data);
    void handle_bridge_event(services::companion::BridgeEvent&& event);
    static gboolean on_marshaled_bridge_event(gpointer data);
    static gboolean on_marshaled_core_event(gpointer data);
    static gboolean on_seeded_transcript_idle(gpointer data);
    void marshal_seeded_transcript(
        std::vector<std::pair<std::string, bool>> rows);
    // L-22: generation-guarded transcript clear for a fresh successor
    // session (rows == nullptr in the seeded-marshal idle).
    void marshal_transcript_clear();
    // N-12: worker-thread status text -> main-thread subtitle.
    void marshal_subtitle(std::string text);
    static gboolean on_marshaled_subtitle(gpointer data);
    void flush_inflight_reply();
    void update_input_region(int width, int height);
    void append_transcript(const std::string& text, bool from_user);
    // bypass_pause: user-created reminders present even while the
    // proactivity sentinel is present (owner 2026-12-29).
    void present_inbox_card(const std::string& notice_id, const std::string& summary,
                            bool bypass_pause = false);
    // Separate reminder mini-widget (owner 2026-12-29): its own
    // top-centre layer surface, queued pills, persists until
    // dismissed; manual main-widget opens are refused while any
    // reminder is pending (voice strip/wake exempt).
    GtkWidget* reminder_window_ = nullptr;
    GtkWidget* reminder_label_ = nullptr;
    GtkWidget* reminder_dismiss_ = nullptr;
    struct ReminderQueueEntry {
        std::string id;           // gate occurrence id (pill identity)
        std::string summary;      // card text shown on the pill
        std::string reminder_id;  // store id for outcome writes ("" if unknown)
    };
    std::deque<ReminderQueueEntry> reminder_queue_;
    [[nodiscard]] bool reminder_blocking() const { return !reminder_queue_.empty(); }
    void ensure_reminder_window();
    void show_reminder_head();
    void enqueue_reminder(std::string id, std::string summary, std::string reminder_id = "");
    // Queue persistence (owner 2026-12-29): pills must survive shell
    // restarts — until explicitly dealt with, never auto-expire.
    void save_reminder_queue();
    void load_reminder_queue();
    // ✓ = done (store entry consumed + archived to the Done archive),
    // ✕ = not done (store entry kept with completion="dismissed" for
    // heartbeat follow-up; panel migrates it to the Dismissed archive,
    // never Done — owner 2026-12-29).
    // Both append to state/reminder-outcomes.jsonl.
    static void on_reminder_confirmed(GtkButton* /*button*/, gpointer data);
    static void on_reminder_dismissed(GtkButton* /*button*/, gpointer data);
    std::string apply_reminder_mark(const std::string& rid, bool done);
    void record_reminder_outcome(const std::string& rid, const std::string& title,
                                  const std::string& outcome, const std::string& detail);
    void dismiss_inbox_card(const std::string& notice_id);
    void begin_fullscreen_capture();
    void launch_capture_flight(services::companion::CaptureServiceRequest request,
                               std::uint64_t generation); // M-08: conceal-aware launch
    void refresh_attachment_strip();
    void clear_attachment_strip(bool unlink_files);
    void finish_capture(services::companion::CaptureServiceOutcome outcome,
                               std::uint64_t generation);
    void pump_hidden_queue();
    void settle_outstanding_token(const std::string& token, bool failed, bool not_admitted = false);
    // Foreign-turn surfacing (owner ask 2026-12-28): replies that did
    // not originate from a widget-owned normal turn — gateway-injected
    // HOME completions, external hidden-turn replies, detached LIVE
    // delegation results — surface here via the CHOSEN method: Voice
    // preference routes through the live desk (Live active/selected)
    // or Standard TTS; otherwise the text widget reveals. Paused /
    // quiet contexts hold (transcript record + pending stash, no
    // reveal or speech) — except user_owned results (detached
    // delegations answering the user's own spoken request), which the
    // pause sentinel never blocks (quiet still holds them).
    // transcript_text empty = caller already recorded it. Returns true
    // when delivered by voice.
    bool surface_incoming_reply(const std::string& spoken_text,
                                const std::string& transcript_text, bool user_owned = false);
    [[nodiscard]] std::string monitor_connector() const;
    [[nodiscard]] int monitor_scale_factor() const;
    [[nodiscard]] std::pair<int, int> monitor_geometry_size() const;
    void apply_evade_rect(const services::companion::EvadeRect& rect);
    void set_subtitle(const std::string& text);
    void submit_entry_text();
    // Runs one core event, applies its effects, and returns them so callers
    // can tell acceptance (SendPrompt/SendHeldStatus) from a silent drop.
    std::vector<services::companion::Effect> fire_core(const services::companion::CompanionEvent& event);

    static gboolean on_core_timeout(gpointer data);
    static void on_entry_activate(GtkEntry* /*entry*/, gpointer data);
    static void on_send_clicked(GtkButton* /*button*/, gpointer data);
    static void on_rail_clicked(GtkButton* button, gpointer data);
    static void on_entry_changed(GtkEditable* /*editable*/, gpointer data);
    static void on_surface_mode_toggled(GtkToggleButton* /*button*/, gpointer data);
    void refresh_transient_status();
    static void on_morph_hover_enter(GtkEventControllerMotion* /*motion*/,
                                     double /*x*/, double /*y*/, gpointer data);
    static void on_morph_hover_leave(GtkEventControllerMotion* /*motion*/,
                                     gpointer data);
    void refresh_morph_icons();
    void start_manual_voice();
    // Manual-voice capture plumbing (owner ask 2026-12-28): the morph
    // mic button must not depend on the wake spotter succeeding.
    // start_voice_capture_only() is the shared parec starter;
    // ensure_voice_capture() is its idempotent manual-path wrapper.
    bool start_voice_capture_only();
    bool ensure_voice_capture();
    // Standard-mode listen entry shared by wake and manual starts.
    void enter_standard_listening();
    void refresh_readouts();
    void set_renewal_visible(bool visible);
    void select_rail_view(const std::string& view);
    static void on_hotspot_clicked(GtkButton* /*button*/, gpointer data);
    static void on_new_session_clicked(GtkButton* /*button*/, gpointer data);
    static void on_mark_clicked(GtkButton* /*button*/, gpointer data);
    static void on_fullscreen_clicked(GtkButton* /*button*/, gpointer data);
    static void on_attachment_remove_clicked(GtkButton* button, gpointer data);
    static void on_inbox_dismiss_clicked(GtkButton* button, gpointer data);
    static void on_inbox_never_again_clicked(GtkButton* button, gpointer data);
    static void on_backdrop_resize(GtkWidget* widget, int width, int height, gpointer data);
    // L-04: input-region maintenance on map/size-allocate signals
    // (was a perpetual per-frame tick on an always-mapped surface).
    void apply_hotspot_input_region();

    GtkApplication* application_ = nullptr;
    int monitor_index_ = -1;
    services::companion::BehaviourCore core_;
    EffectHook effect_hook_;

    GtkWidget* window_ = nullptr;
    GtkWidget* hotspot_window_ = nullptr;
    GtkWidget* reveal_ = nullptr;
    GtkWidget* header_box_ = nullptr; // hidden in voice-strip mode
    GtkWidget* gold_rule_ = nullptr;
    GtkWidget* rail_box_ = nullptr;
    GtkWidget* rail_sep_ = nullptr;
    GtkWidget* backdrop_fill_ = nullptr;
    GtkWidget* backdrop_contour_ = nullptr;
    GtkWidget* transcript_box_ = nullptr; // hybrid rows (was single label)
    GtkWidget* stream_label_ = nullptr;   // live agent row being streamed
    bool stream_row_open_ = false;
    std::size_t stream_reply_start_ = 0;
    GdkTexture* user_avatar_tex_ = nullptr;
    GdkTexture* agent_avatar_tex_ = nullptr;
    std::vector<GtkWidget*> agent_pictures_;
    void clear_transcript_rows();
    void append_transcript_row(const std::string& text, bool from_user,
                               GtkWidget** label_out = nullptr);
    void ensure_stream_row();
    void close_stream_row();
    void scroll_transcript_bottom();
    GtkWidget* make_avatar_widget(bool agent);
    void load_avatars();
    void on_agent_pfp_chosen(const std::string& path);
    static void on_agent_pfp_clicked(GtkButton* /*button*/, gpointer data);
    static void on_agent_pfp_dialog_done(GObject* source,
                                         GAsyncResult* result, gpointer data);
    guint delta_flush_source_id_ = 0; // L-04: coalesced transcript-label flush (idle)
    GtkWidget* scrolled_ = nullptr;
    GtkWidget* subtitle_label_ = nullptr;
    GtkWidget* strip_caption_label_ = nullptr; // in-pill live caption (strip mode)
    GtkWidget* status_label_ = nullptr;
    GtkWidget* entry_ = nullptr;
    GtkWidget* transient_status_label_ = nullptr; // Thinking…/tool line (chat only)
    GtkWidget* surface_text_btn_ = nullptr;
    GtkWidget* surface_voice_btn_ = nullptr;
    bool proactive_surface_voice_ = false;
    bool awaiting_reply_ = false;
    std::string active_tool_;
    std::string pending_proactive_reply_;
    GtkWidget* send_button_ = nullptr; // L-03: sensitivity follows gateway reachability
    GdkPixbuf* morph_speak_pixbuf_ = nullptr; // circular SVG mic (empty entry)
    GdkPixbuf* morph_speak_gold_pixbuf_ = nullptr; // gold hover variant
    GtkWidget* morph_icon_muted_ = nullptr; // speak glyph, idle
    GtkWidget* morph_icon_gold_ = nullptr; // speak glyph, hovered
    GtkWidget* morph_icon_send_ = nullptr; // send glyph, has text
    bool morph_send_state_ = false;
    bool morph_hovered_ = false;
    GdkPixbuf* morph_send_pixbuf_ = nullptr; // circular SVG send plane (has text)
    GtkWidget* renewal_button_ = nullptr; // L-02: compaction-renewal affordance (hidden until recommended)
    GtkWidget* renewal_banner_ = nullptr; // hybrid: banner row wrapping renewal_button_
    GtkWidget* rail_chat_btn_ = nullptr;
    GtkWidget* rail_cards_btn_ = nullptr;
    GtkWidget* rail_reminders_btn_ = nullptr;
    GtkWidget* rail_settings_btn_ = nullptr;
    GtkWidget* cards_badge_ = nullptr;
    GtkWidget* reminders_dot_ = nullptr;
    std::string rail_view_ = "chat";
    GtkWidget* view_stack_ = nullptr;
    GtkWidget* cards_list_box_ = nullptr;
    GtkWidget* reminders_list_box_ = nullptr;
    // Master-detail list pages (redesign 2026-12-28, prototype C):
    // heading box on top, compact list left, reading preview right.
    GtkWidget* cards_heading_box_ = nullptr;
    GtkWidget* reminders_heading_box_ = nullptr;
    GtkWidget* cards_preview_chip_ = nullptr;
    GtkWidget* cards_preview_title_ = nullptr;
    GtkWidget* cards_preview_body_ = nullptr;
    GtkWidget* cards_preview_meta_ = nullptr;
    GtkWidget* reminders_preview_chip_ = nullptr;
    GtkWidget* reminders_preview_title_ = nullptr;
    GtkWidget* reminders_preview_body_ = nullptr;
    GtkWidget* reminders_preview_meta_ = nullptr;
    GtkWidget* cards_selected_row_ = nullptr;
    GtkWidget* reminders_selected_row_ = nullptr;
    GtkWidget* cards_preview_pane_ = nullptr;
    GtkWidget* reminders_preview_pane_ = nullptr;
    int reminders_view_mode_ = 0; // 0 active, 1 done archive, 2 dismissed archive
    void refresh_cards_view();
    void refresh_reminders_view();
    void show_card_preview(GtkWidget* row);
    void show_reminder_preview(GtkWidget* row);
    static void on_card_row_pressed(GtkGestureClick* gesture, gint n_press,
                                    gdouble x, gdouble y, gpointer data);
    static void on_reminder_row_pressed(GtkGestureClick* gesture, gint n_press,
                                        gdouble x, gdouble y, gpointer data);
    static void on_reminders_tab_clicked(GtkButton* button, gpointer data);
    static void on_row_remove_clicked(GtkButton* button, gpointer data);
    void open_remove_dialog(const std::string& kind, const std::string& key,
                            const std::string& title, const std::string& detail);
    void commit_removal(const std::string& kind, const std::string& key,
                        const std::string& title, const std::string& reason);
    void migrate_finished_reminders();
    void update_rail_badges();
    [[nodiscard]] std::string proactivity_root() const;
    GtkWidget* settings_page_ = nullptr;
    GtkWidget* pause_btn_ = nullptr;
    GtkWidget* pause_state_label_ = nullptr;
    GtkWidget* voice_summary_label_ = nullptr;
    GtkWidget* wake_phrase_entry_ = nullptr;
    GtkWidget* wake_phrase_btn_ = nullptr; // shows current phrase; click reveals editor
    GtkWidget* wake_edit_box_ = nullptr;   // entry + Apply/Cancel, hidden by default
    GtkWidget* tts_voice_dropdown_ = nullptr;
    GtkWidget* tts_voice_detail_label_ = nullptr;
    GtkWidget* live_mode_dropdown_ = nullptr;
    GtkWidget* live_voice_dropdown_ = nullptr;
    GtkWidget* live_mirror_switch_ = nullptr;
    bool live_dropdown_syncing_ = false;
    GtkWidget* mute_phrase_entry_ = nullptr;
    GtkWidget* wait_phrase_entry_ = nullptr;
    GtkWidget* new_session_phrase_entry_ = nullptr;
    GtkWidget* voice_commands_list_box_ = nullptr;
    GtkWidget* custom_phrase_entry_ = nullptr;
    GtkWidget* custom_command_entry_ = nullptr;
    void apply_reflex_phrase_from_settings(GtkEntry* entry);
    void refresh_voice_commands_list();
    static void on_reflex_phrase_activate(GtkEntry* entry, gpointer data);
    static gboolean on_reflex_phrase_focus_out(GtkWidget* widget, GdkEvent* event,
                                                gpointer data);
    static void on_custom_command_add_clicked(GtkButton* button, gpointer data);
    static void on_custom_command_delete_clicked(GtkButton* button, gpointer data);
    bool voice_dropdown_syncing_ = false; // refresh-driven model/selection sets
    GtkWidget* heartbeat_summary_label_ = nullptr;
    void build_settings_page();
    void refresh_settings_view();
    // Persist a mutated VoiceConfig copy (save-then-commit, same contract
    // as voice_configure); rewires the running spotter when rewire_wake.
    bool commit_voice_config(services::companion::VoiceConfig candidate,
                             bool rewire_wake);
    void apply_wake_phrase_from_settings();
    static void on_pause_toggle_clicked(GtkButton* /*button*/, gpointer data);
    static void on_wake_phrase_btn_clicked(GtkButton* /*button*/, gpointer data);
    static void on_wake_phrase_cancel_clicked(GtkButton* /*button*/, gpointer data);
    void set_wake_editor_visible(bool visible);
    static void on_wake_phrase_apply_clicked(GtkButton* /*button*/, gpointer data);
    static void on_wake_phrase_entry_activate(GtkEntry* /*entry*/, gpointer data);
    static void on_tts_voice_changed(GtkDropDown* /*dropdown*/,
                                     GParamSpec* /*pspec*/, gpointer data);
    static void on_live_mode_changed(GtkDropDown* /*dropdown*/,
                                     GParamSpec* /*pspec*/, gpointer data);
    static void on_live_voice_changed(GtkDropDown* /*dropdown*/,
                                      GParamSpec* /*pspec*/, gpointer data);
    static void on_live_mirror_toggled(GtkSwitch* /*toggle*/,
                                       GParamSpec* /*pspec*/, gpointer data);
    GtkWidget* strip_box_ = nullptr;
    GtkWidget* strip_clip_overlay_ = nullptr; // pill clip container (strip width anim)
    GtkWidget* strip_clip_spacer_ = nullptr; // overlay main child carrying anim width
    GtkWidget* strip_mute_btn_ = nullptr; // press-exclusion zone for the expand gesture
    GtkWidget* strip_bars_ = nullptr;
    guint strip_eq_source_ = 0;
    GtkWidget* strip_agent_avatar_ = nullptr; // speaker-dependent PFP swap
    GtkWidget* strip_user_avatar_ = nullptr;
    // Strip enter/exit animation state (owner review 12-13l).
    guint strip_anim_source_ = 0;
    guint strip_phase_source_ = 0;
    bool strip_animating_ = false;
    bool strip_anim_to_strip_ = false;
    gint64 strip_anim_start_us_ = 0;
    gint64 strip_anim_dur_us_ = 300000;
    bool strip_settle_applied_ = false; // phase2 apply() done, polling allocation
    gint64 strip_settle_start_us_ = 0;
    int strip_anim_from_w_ = 0;
    int strip_anim_to_w_ = 0;
    int strip_anim_center_x_ = 0;
    std::atomic<double> voice_level_{0.0};
    static void on_strip_mute_clicked(GtkButton* /*button*/, gpointer data);
    static void draw_strip_bars(GtkDrawingArea* area, cairo_t* cr, int width,
                               int height, gpointer data);
    static gboolean on_strip_eq_tick(gpointer data);
    int compactions_seen_ = 0; // readouts CTX segment
    GtkWidget* overlay_ = nullptr;
    GtkWidget* input_row_ = nullptr;
    GtkWidget* footer_row_ = nullptr;
    GtkWidget* attachment_box_ = nullptr;
    bool evade_concealed_ = false;
    bool capture_concealed_ = false; // M-05: fullscreen capture hid us; undo only our own conceal
    // M-06: cards presented while paused are re-queued here and flushed
    // on unpause (previously dropped without trace).
    std::vector<std::pair<std::string, std::string>> paused_cards_;
    void flush_paused_cards();
    void present_inbox_card_now(const std::string& notice_id, const std::string& summary);
    services::companion::CursorEvader evader_;
    int evade_screen_width_ = 0;
    int evade_screen_height_ = 0;
    std::vector<std::string> pending_attachment_paths_;
    bool voice_strip_ = false;
    bool voice_expanded_ = false;
    void set_voice_strip(bool strip);
    void apply_voice_strip_mode(bool strip);
    void refresh_strip_speaker();
    void begin_strip_width_anim(int from_w, int to_w, bool to_strip,
                            gint64 dur_us = 300000);
    static gboolean on_strip_width_tick(gpointer data);
    static gboolean on_strip_enter_phase2(gpointer data);
    static gboolean on_strip_enter_phase3(gpointer data);
    static gboolean on_strip_exit_phase2(gpointer data);
    void expand_voice_strip();
    static void on_strip_button_pressed(GtkGestureClick* gesture, int n_press, double x,
                                        double y, gpointer data);
    GtkWidget* inbox_box_ = nullptr;
    std::map<std::string, GtkWidget*> inbox_cards_;
    std::unique_ptr<CompanionPanel> panel_;
    std::shared_ptr<std::atomic_bool> alive_ = std::make_shared<std::atomic_bool>(true);
    std::uint64_t annotation_gen_ = 0;
    struct OutstandingInfo {
        gint64 deadline_us = 0;
        bool external = false; // ext-hidden-* tokens only (TTL applies)
        std::string text;      // external: queued message (for one requeue)
        bool requeued = false;
        // External hidden turns only: a non-NO_REPLY completion surfaces
        // through surface_incoming_reply (chosen Text/Voice/Live method).
        // System-note turns (mute-cutoff note) leave this false: their
        // replies stay dropped, as before.
        bool surface_reply = false;
    };
    std::map<std::string, OutstandingInfo> outstanding_tokens_;
    bool gateway_reachable_ = false;
    // H-01 quiet-context producer (Architecture §6.3): Hyprland events +
    // logind lock state -> CompanionEvent::quiet_context_changed on
    // transitions. User app/game lists come from quiet.json in the
    // companion state dir ({apps:[...], games:[...]}, both optional).
    void start_quiet_producer();
    void stop_quiet_producer();
    void refresh_quiet_state();
    void apply_quiet_snapshot(std::optional<services::HyprlandSessionSnapshot> snapshot);
    void schedule_quiet_refresh();
    void load_quiet_config();
    struct QuietWatchState {
        std::shared_ptr<std::atomic_bool> alive;
        CompanionController* self = nullptr;
        GCancellable* cancellable = nullptr;
        GDBusConnection* bus = nullptr;
        std::string session_path;
        guint poll_source = 0;
        bool stopped = false;
        int poll_failures = 0;    // NM-2: LockedHint retry backoff
        int session_failures = 0; // NM-2: GetSessionByPID retry backoff
        int bus_failures = 0;     // NM-2: session-bus retry backoff
    };
    struct QuietWatchHolder {
        std::shared_ptr<QuietWatchState> state;
    };
    struct QuietSnapshotHolder {
        std::shared_ptr<QuietWatchState> state;
        std::optional<services::HyprlandSessionSnapshot> snapshot;
    };
    static void quiet_poll_locked(const std::shared_ptr<QuietWatchState>& state);
    static void quiet_fetch_bus(const std::shared_ptr<QuietWatchState>& state);
    static void quiet_fetch_session_path(const std::shared_ptr<QuietWatchState>& state);
    // kind: 0 = LockedHint poll, 1 = session-path fetch, 2 = bus fetch
    static void schedule_quiet_timer(const std::shared_ptr<QuietWatchState>& state,
                                     guint delay_ms, int kind);
    static void on_quiet_bus(GObject* source, GAsyncResult* result, gpointer data);
    static void on_quiet_session_path(GObject* source, GAsyncResult* result, gpointer data);
    static void on_quiet_locked(GObject* source, GAsyncResult* result, gpointer data);
    static gboolean on_quiet_refresh_timeout(gpointer data);
    static gboolean on_quiet_snapshot_idle(gpointer data);
    static gboolean on_quiet_idle(gpointer data);
    std::shared_ptr<QuietWatchState> quiet_watch_;
    std::unique_ptr<services::HyprlandEventMonitor> quiet_monitor_;
    guint quiet_refresh_source_ = 0;
    gint64 quiet_refresh_first_us_ = 0; // NM-3: debounce max-wait anchor
    bool quiet_read_inflight_ = false;  // NM-3: worker snapshot in flight
    bool quiet_read_pending_ = false;   // NM-3: re-kick after apply
    bool was_proactivity_paused_ = false; // N-13: unpause-transition flush
    std::filesystem::file_time_type quiet_config_mtime_{}; // N-20 reload check
    bool quiet_locked_ = false;
    bool quiet_fired_active_ = false;
    services::companion::QuietReason quiet_fired_reason_ =
        services::companion::QuietReason::None;
    bool quiet_config_loaded_ = false;
    std::vector<std::string> quiet_apps_;
    std::vector<std::string> quiet_games_;
    // H12: latest Hyprland snapshot cache (filled by the quiet
    // producer's refresh; consumed per-send for window context).
    std::optional<services::HyprlandSessionSnapshot> hypr_snapshot_cache_;
    gint64 hypr_snapshot_at_ms_ = 0;
    std::string last_h12_summary_; // N-10: H12 rides only on desktop change
    services::companion::VoiceConfig voice_config_;
    bool voice_config_loaded_ = false;
    bool voice_config_present_ = false; // H-04: voice.json existed at first load
    std::thread voice_setup_thread_;
    std::atomic<bool> voice_setup_running_{false};
    std::atomic<bool> voice_setup_cancel_{false};
    std::string last_voice_setup_;
    std::string voice_config_load_error_;
    bool legacy_voice_notice_shown_ = false; // H-03 one-time migration notice
    services::companion::VoiceConfig& voice_config();
    void start_voice_spotting();
    void maybe_rewire_spotter_after_exchange(); // M-20 deferred rewire
    // Custom spoken commands (Settings → Custom voice commands):
    // user phrase → shell command, persisted separately from the
    // internal reflexes (which always take precedence).
    struct VoiceCommandRule {
        std::string phrase;
        std::string command;
    };
    std::vector<VoiceCommandRule> voice_commands_;
    bool voice_commands_loaded_ = false;
    void ensure_voice_commands_loaded();
    bool save_voice_commands();
    [[nodiscard]] const VoiceCommandRule* match_custom_voice_command(
        const std::string& utterance);
    void run_custom_voice_command(const VoiceCommandRule& rule);
    // Spotter/capture death no longer ends wake word for the session:
    // schedule a backed-off restart (reset on READY), healed sooner
    // by any manual open. Guarded to Idle phase at fire time.
    void schedule_spotter_restart();
    static gboolean on_spotter_restart_timeout(gpointer data);
    guint spotter_restart_source_ = 0;
    int spotter_restart_attempts_ = 0;
    // True while the current listen session was initiated by the wake
    // word (or the manual mic button): an EXPLICIT user invocation, so
    // it bypasses the proactivity-pause gate that suppresses proactive
    // surfaces. Cleared when listening stops.
    bool wake_initiated_listen_ = false;
    // Surface truth at wake time: the surface was hidden when the
    // wake word fired, so listen-stop (silence abort / mute) returns
    // to hidden instead of stranding the full chat open.
    bool wake_from_hidden_ = false;
    void stop_voice();
    void on_voice_frame(const std::int16_t* samples, std::size_t count);
    void on_wake_spotted();
    void enqueue_stt_job(std::vector<std::int16_t> pcm, bool final_job, bool barge);
    void pump_stt_queue();
public:
    struct VoiceResult {
        enum class Kind { SttDone, TtsSynthDone, CustomCommandDone } kind = Kind::SttDone;
        bool ok = false;
        std::string text;
        bool final_job = false;
        bool barge = false;
        std::size_t chunk_index = 0;
        std::string wav_path;
        std::uint64_t generation = 0;    // TTS chunk generation
        std::uint64_t stt_generation = 0; // STT session generation
    };
    struct MarshaledVoiceCall {
        guint source_id = 0;
        void* data = nullptr; // VoiceMarshalHolder*
    };
    struct VoiceMarshalContext {
        std::mutex mutex;
        std::atomic<bool> dead{false};
        std::vector<MarshaledVoiceCall> calls;
    };
    std::shared_ptr<VoiceMarshalContext> voice_ctx_ = std::make_shared<VoiceMarshalContext>();

private:
    static void marshal_voice_result(const std::shared_ptr<VoiceMarshalContext>& ctx,
                                     CompanionController* self, VoiceResult result);
    static gboolean on_marshaled_voice_result(gpointer data);
    void handle_voice_result(VoiceResult&& result);
    void start_tts_playback(const std::string& text, const std::string& prebuilt_wav = "");
    void stop_tts_playback();
    void tts_try_play_next();
    // Speaking-caption progress window: as a chunk plays, its caption
    // hard-windows forward (older words hidden) following estimated
    // playback position, so the visible text tracks the audio.
    std::vector<std::string> caption_words_;
    std::size_t caption_word_start_ = 0;
    gint64 caption_chunk_start_us_ = 0;
    gint64 caption_chunk_duration_us_ = 0;
    gint64 caption_last_advance_us_ = 0;
    bool caption_progress_active_ = false;
    void begin_chunk_caption(const std::string& chunk, const std::string& wav_path);
    void tick_chunk_caption();
    // Caption streaming: new words reveal character by character
    // while older words leave one at a time as each word completes
    // (a word-queue ticker — smooth for appends AND window slides);
    // unrelated replacements snap (width-eased).
    std::string caption_displayed_;
    std::string caption_queue_; // words/chars not yet revealed
    std::string caption_pending_; // target to stream after an exit scroll-out
    bool caption_exiting_ = false; // scroll-out in progress (front-erase)
    std::size_t caption_limit_ = 10;
    guint caption_reveal_source_ = 0;
    void apply_caption_text(const std::string& text);
    static gboolean on_caption_reveal_tick(gpointer data);
public:
    struct TtsPlayerContext {
        std::atomic<bool> dead{false};
        GSubprocess* player = nullptr;
    };

private:
    std::shared_ptr<TtsPlayerContext> tts_player_ctx_;
    void maybe_finalize_utterance();
public:
    void tts_chunk_played(std::uint64_t generation);

private:
    void tts_cleanup_files();
    struct TtsSession;
    std::shared_ptr<TtsSession> tts_session_;
    std::size_t tts_play_index_ = 0;
    bool tts_started_ = false; // M-13: startup buffer satisfied for this session
    std::uint64_t tts_underruns_ = 0; // M-13: mid-playback synth stalls (§7.4 defect class)
    bool tts_underrun_active_ = false; // M-13: one count per stall episode
    gint64 tts_session_start_us_ = 0;  // M-13: startup-margin measurement
    long long tts_startup_margin_ms_ = -1; // M-13: synth start -> first audio
    std::string last_spoken_text_; // M-17: content-based echo-tail guard
    gint64 playback_ended_ms_ = 0; // M-17: echo guard window anchor
    bool tts_playing_ = false;
    bool tts_canned_ = false;
    std::uint64_t tts_generation_ = 0;
    enum class VoicePhase { Idle, Spotting, Listening, Thinking, Speaking };
    VoicePhase voice_phase_ = VoicePhase::Idle;
    bool pending_spotter_rewire_ = false; // M-20: deferred until exchange ends
    // Live-mode epoch (Phase 3b): widget mirror of the core's live_active_.
    // While set, capture frames route to the live controller instead of
    // the STT segmentation pipeline, and strip captions come from Gemini
    // transcriptions. Playback is a streamed paplay raw subprocess.
    std::unique_ptr<services::companion::LiveSessionController> live_controller_;
    bool live_active_ = false;
    bool live_speaking_ = false; // model audio/transcription in flight (PFP)
    long long live_epoch_ = 0;
    int live_turn_seq_ = 0;
    std::string live_utterance_;       // assembled user speech this turn
    std::string live_assistant_text_;  // assembled model speech this turn
    bool live_assistant_interrupted_ = false;
    bool live_delegation_active_ = false;
    // Workspace snapshot publishing (owner 2026-12-29): latest compact
    // line pushed into LIVE delegation frames; every line change also
    // reaches the live model as a silent client note while an epoch
    // runs (8s min interval, leading + trailing edge so no change is
    // ever dropped; test #10 continual-context fix 2026-12-29).
    std::string live_workspace_line_;
    // Fresh-rotation one-shots (owner-hit 2026-12-28): suppress the
    // epoch-end summary spawn when a fresh start immediately follows
    // (the barrier would discard its result after a wasted Hermes
    // turn); greet audibly on fresh LiveStarted instead of dead air.
    bool live_skip_summary_once_ = false;
    bool live_fresh_greeting_pending_ = false;
    std::string live_last_notified_line_; // last [Desktop] line the model was told
    gint64 live_last_desktop_note_us_ = 0;
    guint live_desktop_note_source_ = 0; // trailing-edge flush / epoch-start note
    void publish_live_workspace(const services::HyprlandSessionSnapshot& snapshot);
    void send_live_desktop_note(const std::string& line, gint64 now_us);
    void schedule_live_desktop_note_flush(guint delay_ms);
    static gboolean on_live_desktop_note_timeout(gpointer data);
    // UI sound effects (owner 2026-12-29): sfx/<cue>.wav via paplay,
    // REALMHEART_SFX_DIR override, REALMHEART_SFX=off disables.
    std::string sfx_last_path_;
    gint64 sfx_last_us_ = 0;
    void play_sfx(const char* cue);
    GSubprocess* live_player_ = nullptr;
    GOutputStream* live_player_out_ = nullptr; // borrowed from live_player_
    std::string live_applied_model_; // controller config snapshot (Settings change -> recreate)
    std::string live_applied_voice_;
    // Talk-over gate (Hermes Desktop pattern, owner 2026-12-26): while
    // the model speaks, mic frames forward to Gemini only after
    // sustained energy above max(4x room floor, 1600 RMS) — speaker
    // echo and room noise never reach the server VAD, genuine barge-in
    // does (with a 500ms pre-roll flush so first words survive). The
    // floor calibrates from RMS while the model is silent.
    double live_gate_floor_rms_ = 250.0;
    bool live_gate_open_ = true;
    int live_gate_below_ = 0;
    // Majority window (Hermes pattern): trip when >=8 of the last 10
    // frames exceed the trigger — a consecutive counter never trips on
    // short words ("Wait." bursts only ~9 frames above threshold).
    std::array<bool, 10> live_gate_ring_{};
    std::size_t live_gate_ring_pos_ = 0;
    int live_gate_ring_above_ = 0;
    void live_gate_reset_ring();
    std::deque<std::vector<std::int16_t>> live_preroll_;
    // Immediate-reflex debounce: input-transcription fragments that
    // exactly match a reflex arm a 450 ms check; if the utterance has
    // not grown by then ("mute" alone, not "mute the alarm..."), the
    // reflex fires locally at once instead of waiting for Gemini's
    // output turn (first live test: "mute" became a Hermes delegation).
    // Live voice-mute teardown (owner 2026-12-26): full close — strip
    // off, widget hidden, spotter resumes, never the core's IdleVisible
    // widget-open landing and never a "mute" caption flash.
    void live_mute_teardown();
    // Deferred strip-mode swap after mute conceal (see teardown).
    guint live_mode_swap_source_ = 0;
    static gboolean on_live_mode_swap_timeout(gpointer data);
    guint live_reflex_source_ = 0;
    std::string live_reflex_candidate_;
    void live_reflex_arm(const std::string& candidate);
    void live_reflex_clear();
    static gboolean on_live_reflex_timeout(gpointer data);
    [[nodiscard]] bool live_available() const;
    void ensure_live_controller();
    // Attach the LIVE bridge watch between epochs when voice is enabled
    // and Live is selected (foreign LIVE finals surface while closed).
    void maybe_start_live_bridge_watch();
    bool start_live_epoch(bool from_wake, bool fresh);
    void stop_live_epoch();
    void live_new_session();
    void live_finalize_user_utterance();
    void live_finalize_assistant(bool interrupted);
    void live_store_record(services::companion::LiveRole role, const std::string& text,
                           const std::string& delegation_id, bool interrupted);
    void live_player_start();
    void live_player_write(const std::uint8_t* data, std::size_t len);
    void live_player_stop(bool flush);
    // WebRTC AEC/NS/AGC on live capture (optional, build-time): render
    // (playback) PCM resampled 24k->16k feeds the echo canceller so the
    // built-in speaker+mic route doesn't self-interrupt. No-op without
    // the library (REALMHEART_HAVE_WEAUDIO_AEC undefined).
    std::vector<std::int16_t> live_render_buf_;
    bool live_apm_tried_ = false;
    guint live_render_timer_source_ = 0;
    gint64 live_last_rotation_us_ = 0;
    static gboolean on_live_render_tick(gpointer data);
#ifdef REALMHEART_HAVE_WEAUDIO_AEC
    std::unique_ptr<webrtc::AudioProcessing> live_apm_;
    webrtc::StreamConfig live_apm_config_{16000, 1, false};
#endif
    void live_apm_init();
    void live_apm_process_capture(std::int16_t* samples, std::size_t count);
    void live_apm_feed_render(const std::uint8_t* data, std::size_t len);
    services::companion::VoiceCapture voice_capture_;
    services::companion::WakeSpotter wake_spotter_;
    services::companion::VadSegmenter vad_;
    std::string utterance_text_;
    bool utterance_finalizing_ = false;
    int speech_ms_since_flush_ = 0;
    int listening_ms_ = 0;
    int last_loud_ms_ = 0;
    int last_interim_ms_ = 0;
    // Last moment (listening_ms_ clock) of actual speech activity:
    // VAD in-speech, a completed segment, or speech-level RMS. The
    // endpoint fires only after this goes quiet — never mid-speech.
    int last_speech_ms_ = 0;
    struct SttJob {
        std::vector<std::int16_t> pcm;
        bool final_job = false;
        bool barge = false;
        std::uint64_t stt_generation = 0;
    };
    std::deque<SttJob> stt_queue_;
    bool stt_busy_ = false;
    // Incremented at every STT session boundary (wake, start/stop
    // listening): results stamped with an older generation are dropped,
    // so "mute" halts STT completely, in-flight jobs included.
    std::uint64_t stt_generation_ = 0;
    std::vector<std::string> pending_context_traces_; // L-24: queue, cap 8, joined at send
    // System hidden notes (H-series): widget-side trace producers.
    void push_context_trace(std::string trace);
    void queue_temporal_context_trace(gint64 now_ms); // H11 (threshold-gated)
    bool last_send_was_voice_ = false;   // H5/H5.1 modality routing
    bool voice_h5_sent_ = false;         // full voice note already rode a send
    gint64 last_user_send_wall_ms_ = 0;  // H11 gap clock (user sends only)
    gint64 last_reply_wall_ms_ = 0;      // H11 "your last reply was sent …"
    gint64 session_started_wall_ms_ = 0; // H11 session anchor (first reachable)
    gint64 hidden_hold_until_us_ = 0; // busy/not-admitted hold: pump suppressed until then
    guint hidden_hold_source_id_ = 0;
    struct PendingHidden {
        std::string text;
        bool requeued = false;      // already consumed its one retry
        bool surface_reply = false; // completion surfaces (see OutstandingInfo)
    };
    std::deque<PendingHidden> pending_hidden_;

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
    std::atomic<long long> transcript_generation_ = 0; // bumped per append; seed-clear guard (read on worker thread: M-07)
    bool current_turn_hidden_ = false; // HCW-028: suppress hidden-turn transcript
    std::string inflight_reply_buffer_; // deltas seen while hidden (Bug B)
    bool inflight_buffering_ = false;
    std::string inflight_token_; // turn the buffer belongs to (reset on change)
    bool revealed_ = false;
    double docked_fraction_ = 1.0;
    std::map<services::companion::TimeoutKind, std::pair<guint, TimeoutPayload*>> timeouts_;
    int hotspot_region_width_ = 0;
    int hotspot_region_height_ = 0;
    // L-01: drag-down trigger state — per-drag latch (fire once per
    // drag) + timestamp window suppressing the button's own clicked.
    bool hotspot_drag_latched_ = false;
    gint64 hotspot_drag_fired_us_ = 0;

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
