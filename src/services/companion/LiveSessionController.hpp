#pragma once

#include "services/companion/GeminiLiveClient.hpp"
#include "services/companion/LiveMemoryStore.hpp"
#include "services/companion/SessionBridge.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace realmheart::services::companion {

// LiveSessionController (Phase 3b): owns one GeminiLiveClient epoch and the
// LIVE-lane SessionBridge on a single worker thread. The widget feeds it
// commands (start/stop/audio/notes) and receives marshaled events; it never
// touches GTK. Delegations (ask/steer/cancel tool calls from Gemini) are
// submitted to the LIVE bridge, results relayed back into the live session
// as [Task result] turns at quiet moments (Hermes Desktop pattern).
// Threading: all public methods are thread-safe commands; the callback
// fires on the worker thread (widget marshals to its main context).

struct LiveControllerConfig {
    GeminiLiveConfig gemini;
    BridgeConfig bridge;      // LIVE lane: title LIVE + session-pin-live.json
    std::string api_key;      // companion GEMINI_API_KEY (never logged)
    // Live store dir (transcript.jsonl + summary.txt): named in the
    // delegation frame so the LIVE agent can read full conversation
    // context on demand. Empty = pointer omitted (tests).
    std::string live_store_dir;
    ByteStreamFactory gemini_transport_factory; // test injection (socketpair)
    HttpPoster gemini_poster;                   // test injection (mint)
};

struct LiveControllerEvent {
    enum class Kind {
        LiveStarted,
        LiveEnded, // text = reason
        LiveRotated,
        InputTranscription,
        OutputTranscription,
        AudioOutput, // audio_pcm = 24kHz s16le chunk
        TurnComplete,
        Interrupted,
        GoAway,
        Usage,
        DelegationStarted,   // text = request
        DelegationProgress,  // tool_name set
        DelegationFinished,  // request_text + result_text + text(=spoken relay)
        DelegationFailed,    // text = failure detail
        DelegationCancelled,
        ProactiveAlertReady, // text = agent reply (spoken-ready), request_text = original alert
        // Latest final reply produced on the bound LIVE session by a turn
        // this controller did not submit (manual Desktop typed turn, cron,
        // …). text = spoken-clean reply, result_text = full agent text,
        // delegation_id = stable reply identity (admission/row/seq/hash).
        // Widget surfaces it when no epoch is live; active epochs consume
        // it via the controller's pending relay instead.
        ForeignLiveReply,
        ApprovalRequested, // Hermes approval prompt on the LIVE session (widget popup)
        ApprovalSettled,
        Error, // text = detail
    };

    Kind kind = Kind::LiveStarted;
    std::string text;
    std::string delegation_id;
    std::string tool_name;
    std::string request_text;
    std::string result_text;
    bool quota = false; // LiveEnded: quota-shaped failure
    // ApprovalRequested/Settled payload (mirrors BridgeEvent fields).
    std::string prompt_id;
    std::string approval_session_id;
    long long execution_generation = 0;
    std::string command;
    std::string description;
    std::string approval_kind;
    std::string why;
    std::vector<std::string> choices;
    std::vector<long long> job_indexes;
    std::vector<std::string> job_summaries;
    double deadline_at = 0.0;
    std::vector<std::uint8_t> audio_pcm;
    GeminiLiveUsage usage;
};

// Rolling 60-second prompt-token window for TPM estimation (Phase 4).
// Worst-case metering assumption (plan §16 Phase 0 pending): each turn's
// top-level promptTokenCount counts in full. Pure/testable; timestamps are
// caller-supplied unix seconds.
struct LiveTokenWindow {
    void add(std::int64_t ts_seconds, long long tokens) {
        if (tokens <= 0) {
            return;
        }
        entries_.push_back({ts_seconds, tokens});
        const std::int64_t cutoff = ts_seconds - 60;
        while (!entries_.empty() && entries_.front().first <= cutoff) {
            entries_.pop_front();
        }
    }
    [[nodiscard]] long long window_tokens(std::int64_t now_seconds) const {
        long long total = 0;
        for (const auto& [ts, tokens] : entries_) {
            if (ts > now_seconds - 60) {
                total += tokens;
            }
        }
        return total;
    }

private:
    std::deque<std::pair<std::int64_t, long long>> entries_;
};

// Spoken-clean a Hermes delegation result for relay to the live model:
// strip light markdown, collapse whitespace. The agent is instructed
// (frame guidance) to stay under 300 words; this cleaner's 2000-word
// bound is only a disaster backstop (opening sentences to ~1800 words
// + short-version tail, preserving a trailing question). Pure/testable.
[[nodiscard]] std::string live_clean_spoken_reply(const std::string& text);

class LiveSessionController {
public:
    using Callback = std::function<void(const LiveControllerEvent&)>;

    LiveSessionController(LiveControllerConfig config, Callback callback);
    ~LiveSessionController();

    LiveSessionController(const LiveSessionController&) = delete;
    LiveSessionController& operator=(const LiveSessionController&) = delete;

    void start_epoch(std::vector<LiveSeedTurn> seed_turns);
    void stop_epoch();
    void send_audio(std::vector<std::uint8_t> pcm16);
    void send_text_turn(std::string text);
    void send_client_note(std::string text);
    void cancel_delegation();
    // Proactive rotation (TPM guard): rotate the Gemini session at the
    // next quiet moment (existing goAway path), ahead of quota failure.
    void request_rotation();
    // Submit a proactive alert as a hidden turn on the LIVE bridge: the
    // LIVE agent phrases it (reply arrives as ProactiveAlertReady for the
    // widget to inject into the live model). Queued behind any active
    // delegation; superseded by a newer alert while queued.
    void submit_hidden_alert(std::string text);
    // True while a hidden-alert phrasing turn is outstanding on the
    // LIVE bridge (worker-maintained, widget-readable). The widget
    // must not requeue the packet to HOME in that state — exactly-once
    // lane ownership (owner-hit 2026-12-31: onboarding packet landed
    // in BOTH LIVE-9 and HOME-12 via epoch-end requeue).
    [[nodiscard]] bool alert_in_flight() const { return alert_in_flight_.load(); }
    // Keep the LIVE bridge attached + pumping even between epochs so a
    // final reply produced directly on the LIVE/LIVE-N session (manual
    // Desktop turn etc.) is noticed while the widget is closed.
    void ensure_bridge_watch();
    // Latest one-line desktop snapshot (focused app/workspace) from
    // the widget: appended to delegation/alert frames so requests
    // like "that window" resolve. Empty clears.
    void set_workspace_context(std::string line);
    // Rotate the LIVE Hermes session (LIVE-1, LIVE-2, ...): lazily bound
    // at the next delegation via bind_new_session, so the delegation agent
    // starts clean instead of accumulating every epoch's context.
    void rotate_bridge_session();
    void shutdown();

private:
    struct Command {
        enum class Kind { Start, Stop, Audio, TextTurn, ClientNote, CancelDelegation, Rotate, RotateBridge, HiddenAlert, WorkspaceContext, EnsureBridgeWatch, Shutdown };
        Kind kind = Kind::Start;
        std::vector<LiveSeedTurn> seed_turns;
        std::vector<std::uint8_t> audio;
        std::string text;
    };

    void worker_loop();
    void enqueue(Command command);
    void emit(LiveControllerEvent event);

    void handle_start(const std::vector<LiveSeedTurn>& seed_turns);
    void handle_stop();
    bool ensure_bridge(std::string& error);
    bool connect_gemini(const std::string& resume_handle, std::string& error);
    void rotate_now();
    void on_gemini_event(const GeminiLiveEvent& event);
    void on_bridge_event(const BridgeEvent& event);
    void submit_delegation(const std::string& gemini_call_id, const std::string& request,
                           const std::string& receipt_name = "ask_hermes",
                           const std::string& receipt_status = "working");
    void steer_delegation(const std::string& gemini_call_id, const std::string& message);
    void cancel_delegation_internal();
    void flush_pending_relay();
    // Model-spoken delegation acknowledgement: if Gemini calls ask_hermes
    // without speaking a handoff line (observed live 2026-12-26: dead air
    // while Hermes worked), nudge it once via a text turn to say a short
    // checking sentence in its own voice. Cleared by any model speech.
    void flush_delegation_ack();
    void submit_alert_now(const std::string& text);
    void flush_pending_alert();
    // Foreign LIVE-final latest-only watermark (per bound session):
    // owned completions advance it silently; foreign completions only
    // surface when strictly newer (row id, then seq within replay
    // epoch, then admission, then text hash). Persisted best-effort in
    // the live store dir so restarts/reconnects cannot replay old text.
    struct ForeignWatermark {
        std::string admission_id;
        std::string replay_epoch;
        long long seq = -1;
        long long final_row_id = 0;
        std::string text_hash;
        bool baseline_pending = false; // seeded-at-bind latest not yet passed
        std::deque<std::string> seen_admissions;
    };
    void ensure_foreign_watermark_loaded();
    void save_foreign_watermarks();
    void prime_foreign_watermark();
    void observe_owned_completion(const BridgeEvent& event);
    [[nodiscard]] bool accept_foreign_completion(const BridgeEvent& event);
    [[nodiscard]] ForeignWatermark& foreign_watermark_for(const std::string& session_id);
    std::string pending_alert_text_;
    std::string workspace_context_; // latest desktop snapshot line (widget-pushed)
    std::string active_alert_token_;
    std::string active_alert_admission_; // for cancel-on-delegation priority
    std::atomic<bool> alert_in_flight_{false}; // worker-maintained mirror
    std::string active_alert_text_;
    long long alert_seq_ = 0;
    // Rotation primer (owner 2026-12-31): a bound-but-never-prompted
    // LIVE session does not surface in Hermes session lists, so every
    // rotation submits one hidden initialization prompt; the marker
    // reply is owned-completion-swallowed (never relayed/spoken).
    std::string active_primer_token_;
    std::string active_primer_admission_;
    long long primer_seq_ = 0;
    void submit_session_primer();
    void cancel_session_primer();
    bool bridge_rotate_pending_ = false;
    bool bridge_watch_enabled_ = false;
    bool foreign_watermark_loaded_ = false;
    std::map<std::string, ForeignWatermark> foreign_watermarks_;
    std::set<std::string> foreign_primed_sessions_;
    // Live-frame primer refresh: full primer on first delegation of each
    // bound LIVE session and every 10th after; short frame line otherwise.
    std::string live_frame_session_id_;
    std::string last_logged_bridge_session_; // bind-log dedupe
    std::chrono::steady_clock::time_point last_bridge_probe_at_{};
    int delegations_since_primer_ = 999;
    bool delegation_ack_pending_ = false;
    std::chrono::steady_clock::time_point delegation_ack_deadline_{};
    void append_context(bool from_user, const std::string& fragment);
    // Transcript/summary pointer sentence for delegation frames:
    // full guidance in the primer, one-liner in short frames/alerts.
    // Empty when no store dir is configured.
    [[nodiscard]] std::string live_transcript_pointer(bool full_guidance) const;
    [[nodiscard]] std::string workspace_segment() const; // " Desktop now: …." or ""
    [[nodiscard]] std::string context_tail(std::size_t max_chars) const;
    [[nodiscard]] std::vector<LiveSeedTurn> reseed_turns() const;

    LiveControllerConfig config_;
    Callback callback_;

    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<Command> commands_;
    bool shutdown_ = false;

    // Worker-thread state (only touched on the worker).
    std::unique_ptr<GeminiLiveClient> gemini_;
    std::unique_ptr<SessionBridge> bridge_;
    bool live_active_ = false;
    bool started_emitted_ = false; // LiveStarted fires once per epoch, not per rotation
    bool gemini_busy_ = false;
    bool relay_open_ = false;
    bool rotation_pending_ = false;
    std::vector<LiveSeedTurn> seed_pending_;
    std::chrono::steady_clock::time_point last_input_at_{};
    bool user_turn_pending_ = false; // user spoke, not yet delegated/handled
    bool resumed_after_rotation_ = false; // continuity prompt owed on next SetupComplete
    std::chrono::steady_clock::time_point last_status_note_at_{};
    std::chrono::steady_clock::time_point next_bridge_retry_{};
    int bridge_backoff_s_ = 5;

    struct Delegation {
        std::string gemini_call_id;
        std::string token;
        std::string admission_id;
        std::string request;
        std::string accumulated;
        bool cancelled = false;
        bool superseded = false;
        // Epoch ended (mute/close) while this delegation was running:
        // the Hermes turn is deliberately NOT cancelled — it detaches.
        // Its completion arrives as DelegationFinished with no live
        // epoch (widget surfaces it by the chosen method), or relays
        // into a later epoch if one started meanwhile.
        bool detached = false;
    };
    std::optional<Delegation> delegation_;
    long long delegation_seq_ = 0;

    // Finish-then-delegate hold (owner-hit 2026-12-31): the live model
    // repeatedly delegates mid-utterance fragments, then narrates
    // intent for turns without calling. Tool calls are therefore held
    // for a 1.2s finish window: new user speech drops the held call
    // (held receipt tells the model to wait and re-call complete);
    // silence lets it fire with the complete thought.
    struct PendingDelegation {
        std::string gemini_call_id;
        std::string request;
        std::string receipt_name;
        std::string receipt_status;
        std::chrono::steady_clock::time_point deadline{};
    };
    std::optional<PendingDelegation> pending_delegation_;
    bool firing_pending_delegation_ = false;
    void submit_delegation_now(const std::string& gemini_call_id,
                               const std::string& request,
                               const std::string& receipt_name,
                               const std::string& receipt_status);
    void drop_pending_delegation(const char* reason);

    struct PendingRelay {
        std::string spoken;
        std::string full_text;
        std::string request;
        std::string delegation_id;
        bool external = false; // foreign LIVE-session final (not a delegation)
    };
    std::optional<PendingRelay> pending_relay_;

    // Recent spoken conversation for voice_context + reseed (worker only).
    struct SpokenTurn {
        bool from_user = true;
        std::string text;
    };
    std::deque<SpokenTurn> recent_;
};

} // namespace realmheart::services::companion
