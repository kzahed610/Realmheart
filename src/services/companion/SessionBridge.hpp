#pragma once

#include "services/companion/GatewayProtocol.hpp"

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace realmheart::services::companion {

// Byte transport under the WebSocket layer. Production uses a GSocket TCP
// connection; tests inject a socketpair end owned by a fake gateway.
class ByteStream {
public:
    virtual ~ByteStream() = default;
    virtual bool write_all(const std::uint8_t* data, std::size_t len, std::string& error) = 0;
    // nullopt = timeout (no data); empty vector = EOF; otherwise the bytes read.
    virtual std::optional<std::vector<std::uint8_t>> read_some(int timeout_ms) = 0;
    // Bound for write_all; transports that can block indefinitely must honor it.
    virtual void set_write_timeout_ms(int /*timeout_ms*/) {}
    virtual void close() = 0;
};

using ByteStreamFactory =
    std::function<std::unique_ptr<ByteStream>(const std::string& host, int port, std::string& error)>;

// Companion session lanes (Live Duplex plan Phase 1b): each lane is an
// independent SessionBridge instance with its own pin file, reusing the
// hardened single-lane pin machinery untouched. HOME = text/Standard
// session (historic session-pin.json); LIVE = voice delegations only.
// Unknown lanes yield empty results (pinning disabled) rather than ever
// aliasing another lane's pin file.
[[nodiscard]] std::string companion_pin_path_for_lane(const std::string& state_dir,
                                                      const std::string& lane);
[[nodiscard]] std::string companion_lane_base_title(const std::string& lane);

struct BridgeConfig {
    std::string hermes_binary; // empty = resolve "hermes" from PATH at connect time
    std::string session_title = "HOME"; // pinned session name (visible in Desktop)
    std::string profile;                // Hermes profile pin ("" = gateway default)
    std::string pin_path;               // session-pin.json path; empty = pinning disabled
    int rpc_timeout_ms = 30000;
    // Measured `hermes gateway attach` wall time on the target laptop is
    // ~7-8s (Python CLI startup + discovery); keep generous headroom.
    int attach_timeout_ms = 20000;
    // Test/explicit endpoint: when set, the attach subprocess is skipped and
    // the bridge dials this URL with these subprotocols directly.
    std::string ws_url_override;
    std::vector<std::string> subprotocols_override;
    ByteStreamFactory transport_factory; // null = production GSocket transport
};

struct BridgeEvent {
    enum class Kind {
        ReplyDelta,
        ReplyCompleted,
        UsageTick,
        ToolStarted,
        ToolCompleted,
        ApprovalRequested, // Hermes gateway control event (any session)
        ApprovalSettled,
    };

    Kind kind = Kind::ReplyDelta;
    std::string core_token; // BehaviourCore turn token this event belongs to ("" if none outstanding)
    std::string text;       // delta/completed reply text
    bool hidden = false;    // HCW-028: turn was submitted hidden-display
    std::string status;     // completed: turn status (complete/error/interrupted)
    long long compressions = -1; // usage tick / completed usage when present
    std::string tool_name;      // tool.started/completed
    // Gateway identity stamps for latest-only foreign-final filtering
    // (LIVE lane): admission + event seq/replay epoch + persisted final
    // row id. Empty/zero when the gateway frame omits them (older shapes).
    std::string admission_id;
    std::string session_id;
    std::string replay_epoch;
    long long seq = -1;
    long long final_row_id = 0;
    long long user_row_id = 0; // persisted_turn.user_row_id (exact rewind target)
    // Approval control events (approval.request / approval.settled):
    // prompt payload from PendingControls.register — generation-bound,
    // answered via approval.respond. session_id above is the owning
    // Hermes session (may differ from this bridge's bound session).
    std::string prompt_id;
    long long execution_generation = 0;
    std::string command;
    std::string description;
    std::string approval_kind;
    std::string why;
    std::vector<std::string> choices; // once/session/always/deny subset
    std::vector<long long> job_indexes;
    std::vector<std::string> job_summaries; // "name — summary" per job
    double timeout_s = 0.0;
    double deadline_at = 0.0; // unix seconds when present
};

// SessionBridge: persistent canonical-gateway WS client for the one pinned
// companion session (Architecture §4). Endpoint + single-use ticket come
// from one `hermes gateway attach --json` invocation per (re)connect —
// never per message. All calls are synchronous-with-timeout over pump();
// the Phase 3 controller drives pump() from its IO source/watch.
class SessionBridge {
public:
    using EventCallback = std::function<void(const BridgeEvent&)>;

    SessionBridge(BridgeConfig config, EventCallback callback);
    ~SessionBridge();

    SessionBridge(const SessionBridge&) = delete;
    SessionBridge& operator=(const SessionBridge&) = delete;

    bool connect(std::string& error);
    void disconnect();
    [[nodiscard]] bool connected() const { return transport_ != nullptr && handshake_done_; }

    // Drive IO once: read available frames with the given budget and dispatch
    // responses/events. Returns false when the transport closed or faulted.
    bool pump(int timeout_ms);

    bool bind_session(std::string& error); // resume pinned HOME or create it; stores session_id
    bool bind_new_session(std::string& error); // numbered successor (HOME-1, HOME-2, ...)
    bool is_pinned_session(const std::string& id) const; // pin-file membership check
    // History rows seeded at bind (text, from_user), last 50 max.
    // Drained once by the widget worker after a successful bind.
    std::vector<std::pair<std::string, bool>> take_seeded_transcript();
    // Latest seeded assistant row at bind: baseline for LIVE foreign-final
    // watermarking so resume history never replays as a fresh reply.
    [[nodiscard]] long long seeded_last_assistant_row_id() const {
        return seeded_last_assistant_row_id_;
    }
    [[nodiscard]] const std::string& seeded_last_assistant_text() const {
        return seeded_last_assistant_text_;
    }
    bool delete_session(std::string& error); // session.mutate delete with bind-time fences
    // Delete an arbitrary (e.g. orphaned by a rebind) session by id: refreshes
    // its fences via resume, then mutates. Does not touch bound-session state.
    bool delete_session_id(const std::string& id, long long revision, long long generation,
                           std::string& error);
    // Quiet cancellation race (§6.3 step 5, M-01): rewind the bound
    // session to just before the hidden user row carrying `user_text`.
    // Resolves the row by exact text in a fresh resume history and only
    // mutates on a match with a row_id — otherwise refuses and leaves
    // the transcript untouched (honest failure, never a guessed target).
    bool rewind_turn(const std::string& user_text, std::string& error);
    // Exact-target rewind (M-01 deep integration, 2026-12-30): rewind to
    // just before the committed user row `user_row_id` (captured from
    // the turn's persisted_turn receipt at completion — no history
    // text search, no guessing). Fences refresh via resume first.
    bool rewind_turn_row(long long user_row_id, std::string& error);
    // Close the transport from another thread (bounded join on shutdown):
    // blocked reads/writes wake with errors instead of parking forever.
    void interrupt();
    [[nodiscard]] long long session_revision() const { return session_revision_; }
    [[nodiscard]] long long session_generation() const { return session_generation_; }
    [[nodiscard]] const std::string& session_id() const { return session_id_; }

    struct SubmitOutcome {
        bool ok = false;
        bool settled_during_submit = false; // completion landed during the submit RPC itself
        std::string admission_id;
        std::string error;
    };

    // submission_id sent to the gateway is the BehaviourCore turn token
    // plus a per-instance suffix: core counters restart per widget
    // instance, and the gateway dedupes on submission_id — a bare
    // "turn-1" from a later instance collides with the earlier
    // instance's admission (4001 admission_conflict, verified live).
    // Gateway events map back via admission_id, never submission_id.
    // surface/voice_context: gateway-native live-voice delegation framing
    // (gateway/session_surface.py). surface must be "" (ordinary turn) or
    // "voice-live"; voice_context (recent spoken tail, truncated here to
    // the last 6000 bytes like the gateway) is only accepted with it.
    SubmitOutcome submit_prompt(const std::string& core_token, const std::string& text,
                                const std::string& api_text, bool hidden_display,
                                const std::vector<std::pair<std::string, std::string>>& attachments,
                                const std::string& surface = "",
                                const std::string& voice_context = "");
    bool cancel_prompt(const std::string& admission_id, std::string& error);
    // Answer a Hermes approval prompt (approval.respond RPC). `choice`
    // must be one of the prompt's choices; `include` (batched schedule
    // cards) lists the 1-based job indexes kept on an allow.
    bool respond_approval(const std::string& session_id, const std::string& prompt_id,
                          long long execution_generation, const std::string& choice,
                          const std::vector<long long>& include, std::string& error);
    std::pair<std::string, std::string> attach_image_bytes(const std::string& base64_data,
                                                           const std::string& ext, std::string& error);
    std::optional<long long> session_compression_count(std::string& error);

    [[nodiscard]] const std::string& last_error() const { return last_error_; }

private:
    bool create_and_bind(const std::string& title, long long counter, std::string& error);
    bool resolve_endpoint(std::string& url, std::vector<std::string>& subprotocols, std::string& error);
    bool run_attach(std::string& url, std::vector<std::string>& subprotocols, std::string& error);
    bool dial_and_handshake(const WsUrl& url, const std::vector<std::string>& subprotocols,
                            std::string& error);
    bool send_text_frame(const std::string& text, std::string& error);
    // Read one complete text message, pumping control frames internally.
    // Returns false on timeout/EOF/error (error_out distinguishes EOF/error from timeout via last_error_).
    bool read_message(int timeout_ms, std::string& out);
    void dispatch_message(const std::string& text);
    void handle_event_frame(const RpcMessage& message);
    std::optional<JsonValue> rpc_call(const std::string& method, JsonValue params, std::string& error);

    // Reentrancy control: BridgeEvents are queued by dispatch and delivered
    // to the callback only when the outermost bridge call returns, so a
    // callback may safely call back into the bridge (submit next prompt etc).
    void enter_call();
    void leave_call();
    void queue_event(BridgeEvent event);
    void flush_events();

    struct CallGuard {
        SessionBridge* self;
        explicit CallGuard(SessionBridge* bridge) : self(bridge) { self->enter_call(); }
        ~CallGuard() { self->leave_call(); }
    };

    BridgeConfig config_;
    EventCallback callback_;

    std::unique_ptr<ByteStream> transport_;
    std::mutex transport_mutex_; // guards transport_ assignment/reset vs interrupt()
    WsDecoder decoder_;
    WsMessageAssembler assembler_;
    bool handshake_done_ = false;
    bool saw_ready_ = false;
    std::atomic<bool> interrupt_requested_{false}; // set by interrupt(); attach loop polls it

    long long next_rpc_id_ = 1;
    bool transport_dead_ = false;
    int call_depth_ = 0;
    bool flushing_events_ = false;
    std::deque<BridgeEvent> pending_events_;
    std::string session_id_;
    std::string submission_suffix_;
    long long session_revision_ = 0;
    long long session_generation_ = 0;
    std::string outstanding_token_;
    std::string outstanding_admission_;
    bool outstanding_hidden_ = false; // HCW-028: reply frames stamp this
    std::vector<std::pair<std::string, bool>> seeded_transcript_; // bind-time history seed
    long long seeded_last_assistant_row_id_ = 0;
    std::string seeded_last_assistant_text_;
    // Last settled admission (completed or cancel-synthesized): late events
    // carrying it are dropped even while the next turn's admission is not
    // yet assigned. Cleared when a new admission is assigned at submit.
    std::string settled_admission_;
    std::string last_error_;
    long long memory_counter_ = 0; // M-03: successor counter fallback when pin_path empty
};

} // namespace realmheart::services::companion
