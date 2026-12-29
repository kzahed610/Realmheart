#pragma once

#include "services/companion/GeminiLiveClient.hpp"
#include "services/companion/LiveMemoryStore.hpp"
#include "services/companion/SessionBridge.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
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
        Error, // text = detail
    };

    Kind kind = Kind::LiveStarted;
    std::string text;
    std::string delegation_id;
    std::string tool_name;
    std::string request_text;
    std::string result_text;
    bool quota = false; // LiveEnded: quota-shaped failure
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
        enum class Kind { Start, Stop, Audio, TextTurn, ClientNote, CancelDelegation, Rotate, RotateBridge, HiddenAlert, WorkspaceContext, Shutdown };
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
    std::string pending_alert_text_;
    std::string workspace_context_; // latest desktop snapshot line (widget-pushed)
    std::string active_alert_token_;
    std::string active_alert_text_;
    long long alert_seq_ = 0;
    bool bridge_rotate_pending_ = false;
    // Live-frame primer refresh: full primer on first delegation of each
    // bound LIVE session and every 10th after; short frame line otherwise.
    std::string live_frame_session_id_;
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

    struct PendingRelay {
        std::string spoken;
        std::string full_text;
        std::string request;
        std::string delegation_id;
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
