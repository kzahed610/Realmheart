#pragma once

#include "services/companion/ReflexMatcher.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace realmheart::services::companion {

// Companion states (Architecture §3.1). Voice mode is an orthogonal flag:
// Listening/Thinking/Speaking while voice_active_ is the §7.1 pipeline.
enum class CompanionState {
    Disabled,     // optional component not installed/enabled
    Dormant,      // enabled, gateway unreachable
    IdleHidden,   // resting; background hooks active, no surface
    IdleVisible,  // home widget open
    Listening,    // voice: STT capturing (interim subtitles live)
    Thinking,     // prompt sent, reply streaming
    Speaking,     // TTS playing buffered reply
    QuietHeld,    // result ready but quiet context active; withheld
    Nudging,      // urgent/approved nudge being surfaced
};

enum class QuietReason {
    None,
    Fullscreen,
    Game,
    Locked,
    UserApp,
};

enum class NoticeSource {
    PluginTool,
    Cron,
    Session,
};

enum class Urgency {
    Low,
    Normal,
    Urgent,
};

enum class TimeoutKind {
    SilenceAfterWake,
    FollowupSilence,
};

struct CompanionConfig {
    // Voice-phase tuning targets (Architecture §7.4 named constants live here).
    // 10s of REAL silence ends a listen window (owner direction): the
    // strip stays up while the user gathers their next words, and
    // interims re-arm the clock so speaking never trips it.
    int silence_after_wake_ms = 10000;
    int followup_silence_ms = 10000;
    int compaction_renewal_threshold = 3;
    std::string wake_phrase = "hey hermes";
    // Spoken-command phrases (Settings → Spoken commands; synced from
    // the widget's VoiceConfig on load and on every change).
    ReflexPhrases reflex_phrases;
    std::string no_reply_token = "NO_REPLY";
};

enum class EffectKind {
    ShowWidget,
    HideWidget,
    SendPrompt,       // text + attachments to the pinned session (token identifies the turn)
    SendHiddenTurn,   // hidden model-facing instruction turn (quiet handshake)
    CancelPrompt,     // token: turn to cancel (prompt.cancel)
    DeleteTurn,       // token: turn whose session data must be removed (rewind, §6.3 step 5)
    SpeakText,        // hand reply text to the TTS chunker
    SpeakCanned,      // text: canned clip key (new-session ack/result)
    StopTts,
    StartListening,
    StopListening,
    ShowSubtitle,     // interim STT text for the subtitle line
    ReplyDelta,       // streaming reply fragment for the transcript area
    ScheduleTimeout,  // timeout_kind + timeout_ms; fired back as TimeoutFired
    CancelTimeout,    // timeout_kind
    PresentInboxCard, // token: notice id, text: summary
    DismissCard,      // token: notice id (durable dismissal record is bridge-side)
    QueueContextTrace, // text: one-line trace for the next LLM call (§7.3)
    StartNewSession,
    StopLiveSession,     // end the Gemini live session (widget live worker)
    RecommendSessionRenewal,
    SetGatewayStatus, // gateway_reachable + text: reason
    SendHeldStatus,   // text: status line shown while a send waits on annotation
    PresentNudge,     // text: nudge being surfaced
    ReplyFailed,      // text: user-facing failure detail for a token that never reached the model
};

struct Effect {
    EffectKind kind = EffectKind::ShowWidget;
    std::string text;
    std::string user_text; // ReplyFailed only: stashed prompt to restore into the entry
    std::string token;
    std::vector<std::string> attachments;
    TimeoutKind timeout_kind = TimeoutKind::SilenceAfterWake;
    int timeout_ms = 0;
    std::uint64_t generation = 0; // ScheduleTimeout arming generation (stale fires are dropped)
    bool gateway_reachable = false;
    // ShowWidget only: this reveal surfaces the reply to a turn the user
    // themselves initiated (typed or spoken), so it must not be suppressed
    // by the proactivity pause sentinel — that gate is for proactive
    // surfacing, never for answers to the user's own messages.
    bool user_initiated = false;
    // SpeakText / PresentNudge only: the surfaced text answers a SPOKEN
    // turn (true) or a TYPED turn (false). Typed turns are HOME-lane
    // work: they surface via Standard TTS/text even when Live mode is
    // selected — never injected into the live model (owner 2026-12-28).
    bool from_voice = false;

    bool operator==(const Effect&) const = default;
};

struct CompanionEvent {
    enum class Kind {
        ComponentEnabled,
        ComponentDisabled,
        GatewayReachability,
        UserOpenedWidget,
        UserClosedWidget,
        PromptSubmitRequested, // typed text path
        ReplyDelta,
        ReplyCompleted,
        ProactiveNotice,       // plugin tool / cron / session notice — the single
                               // production intake contract (L-24: the separate
                               // TelemetryNotice seam had no emitter and was removed;
                               // alert/inbox_card plugin tools fire ProactiveNotice
                               // from CompanionWidget dispatch)
        QuietContextChanged,
        WakeWordDetected,
        SpeechInterim,
        SpeechFinal,
        TtsPlaybackFinished,
        AnnotationMarkStarted,
        AnnotationCompleted,       // token: attachment id
        AnnotationBatchCompleted,  // attachments: all cleared paths, flushed once
        AnnotationCancelled,
        AnnotationAttachmentRemoved, // token: attachment id to drop from pending
        TimeoutFired,
        CompactionCountObserved, // count field
        SessionRenewed,          // flag: success
        InboxCardDismissed,      // token: notice id
        VoiceSetupFinished,      // token: engine kind; flag: ok; text: detail
        VoiceCaptureFailed,      // L-12: widget mic capture died mid-exchange
        UserRequestedNewSession, // UI button: cancel current turn state, start fresh
        ProactivityPaused,       // global pause sentinel appeared (widget-side detection)
        PanelPresented,          // a detached panel was shown: it takes focus, the widget slides back
        LiveSessionStarted,      // widget started a Gemini live epoch (wake/manual)
        LiveSessionEnded,        // live session ended (spontaneous: quota/drop/close echo)
        VoiceDisabled,           // NM-10: user/config turned voice off mid-exchange
    };

    Kind kind = Kind::ComponentEnabled;
    std::string text;
    std::string token;
    // Generic flag: gateway reachable / quiet active / telemetry should-surface / renewal success.
    bool flag = false;
    QuietReason quiet_reason = QuietReason::None;
    NoticeSource notice_source = NoticeSource::PluginTool;
    Urgency urgency = Urgency::Normal;
    TimeoutKind timeout_kind = TimeoutKind::SilenceAfterWake;
    int count = 0;
    bool failed = false; // ReplyCompleted: turn failed before reaching the model
    bool not_admitted = false; // ReplyCompleted: submit never admitted (worker-side)
    std::uint64_t generation = 0; // TimeoutFired: arming generation the fire answers
    std::vector<std::string> attachments; // AnnotationBatchCompleted: cleared capture paths

    bool operator==(const CompanionEvent&) const = default;

    static CompanionEvent component_enabled();
    static CompanionEvent component_disabled();
    static CompanionEvent gateway_reachability(bool reachable);
    static CompanionEvent user_opened_widget();
    static CompanionEvent user_closed_widget();
    static CompanionEvent proactivity_paused();
    static CompanionEvent panel_presented();
    static CompanionEvent prompt_submit_requested(std::string text);
    static CompanionEvent reply_delta(std::string text, std::string token);
    static CompanionEvent reply_completed(std::string text, std::string token, bool failed = false,
                                          bool not_admitted = false);
    static CompanionEvent proactive_notice(std::string notice_id, std::string summary,
                                           NoticeSource source, Urgency urgency);
    static CompanionEvent voice_setup_finished(std::string engine, bool ok, std::string detail);
    static CompanionEvent voice_capture_failed();
    static CompanionEvent live_session_started();
    static CompanionEvent live_session_ended();
    static CompanionEvent voice_disabled();
    static CompanionEvent quiet_context_changed(bool active, QuietReason reason);
    static CompanionEvent wake_word_detected();
    static CompanionEvent speech_interim(std::string text);
    static CompanionEvent speech_final(std::string text);
    static CompanionEvent tts_playback_finished();
    static CompanionEvent annotation_mark_started();
    static CompanionEvent annotation_completed(std::string attachment_id);
    static CompanionEvent annotation_completed_batch(std::vector<std::string> attachment_ids);
    static CompanionEvent annotation_cancelled();
    static CompanionEvent annotation_attachment_removed(std::string attachment_id);
    static CompanionEvent timeout_fired(TimeoutKind kind, std::uint64_t generation);
    static CompanionEvent compaction_count_observed(int count);
    static CompanionEvent session_renewed(bool success);
    static CompanionEvent inbox_card_dismissed(std::string notice_id);
    static CompanionEvent user_requested_new_session();
};

// Pure companion behaviour state machine (Architecture §3): typed events in,
// typed effects out. No GTK, no IO, no clock reads — timeouts are effects the
// caller schedules and fires back as TimeoutFired events, which keeps the
// machine deterministic under a fake clock in tests.
//
// Interpretation decisions where the architecture leaves a seam (each is
// locked by a test and flagged for review):
//  - Quiet precedence: a reply completing while a quiet context is active is
//    held even in voice mode (never spoken over a game/lock). Voice mode is
//    retained across the hold; surfacing speaks the nudge (Speaking) when
//    voice is active, otherwise presents it (Nudging).
//  - Quiet also gates the wake word in idle states and all canned speech;
//    quiet beginning mid-Speaking stops TTS (voice retained in Listening,
//    unspoken remainder stays transcript-only).
//  - A hidden-round urgent nudge is held until quiet exit; a NO_REPLY round
//    asks again with a second hidden turn on quiet exit (§6.3 steps 2-4).
//  - Wake word only enters voice mode from IdleHidden/IdleVisible; it is
//    ignored mid-turn and while QuietHeld.
//  - Closing the widget during a voice turn exits voice mode.
//  - Reply routing is token-checked: completions/deltas whose token does
//    not match the outstanding normal or quiet turn are dropped as
//    stale/duplicates, never consumed by the wrong phase.
//  - NO_REPLY matching is normalized (trim, strip one trailing .!?, case-
//    insensitive); an empty hidden reply also counts as NO_REPLY.
class BehaviourCore {
public:
    explicit BehaviourCore(CompanionConfig config = {});

    // Effects are the return value; callers that only drive transitions may discard them.
    std::vector<Effect> handle(const CompanionEvent& event);

    // Single source of truth for the wake phrase (H-05): the widget syncs
    // this from VoiceConfig at load and on every voice_configure, so the
    // reflex matcher's wake-prefix strip can never drift from the phrase
    // the spotter actually listens for.
    void set_wake_phrase(std::string phrase);

    // Spoken-command phrases (mute/wait/new-session), synced from
    // VoiceConfig alongside the wake phrase.
    void set_reflex_phrases(ReflexPhrases phrases);

    [[nodiscard]] CompanionState state() const { return state_; }
    [[nodiscard]] bool voice_active() const { return voice_active_; }
    [[nodiscard]] bool live_active() const { return live_active_; }
    [[nodiscard]] bool quiet_active() const { return quiet_active_; }
    [[nodiscard]] QuietReason quiet_reason() const { return quiet_reason_; }

private:
    enum class QuietPhase {
        None,
        AwaitingHiddenReply,   // round 1: NO_REPLY-or-urgent instruction in flight
        AwaitingQuietExit,     // NO_REPLY received, or urgent nudge stored; hold
        AwaitingNudgeReply,    // round 2: "user is done, send the nudge" in flight
    };

    struct QueuedCard {
        std::string notice_id;
        std::string summary;
        bool operator==(const QueuedCard&) const = default;
    };

    [[nodiscard]] std::string next_turn_token();
    [[nodiscard]] bool is_no_reply(const std::string& text) const;
    [[nodiscard]] std::string quiet_reason_name(QuietReason reason) const;
    [[nodiscard]] std::string hidden_round1_text() const;
    [[nodiscard]] std::string hidden_round2_text() const;

    // Shared helpers; all append to effects and may change state_.
    void flush_queued_cards(std::vector<Effect>& effects);
    void queue_or_present_card(std::vector<Effect>& effects, const std::string& notice_id,
                               const std::string& summary, Urgency urgency);
    void exit_voice(std::vector<Effect>& effects, bool stop_speech);
    void clear_quiet_hold();
    void clear_annotation_state();
    void arm_listen_timeout(std::vector<Effect>& effects, TimeoutKind kind);
    void disarm_listen_timeout(std::vector<Effect>& effects);
    void surface_nudge(std::vector<Effect>& effects, const std::string& text, bool from_voice);
    // Cancel (+delete for quiet) any in-flight turn generations before teardown.
    void emit_outstanding_cancels(std::vector<Effect>& effects, bool include_normal);
    void enter_listening(std::vector<Effect>& effects, bool show_widget);
    void send_now(std::vector<Effect>& effects, const std::string& text, bool from_voice);
    void handle_speech_final(std::vector<Effect>& effects, const std::string& text);
    void handle_reply_completed(std::vector<Effect>& effects, const std::string& text,
                                const std::string& token, bool failed);
    void handle_quiet_context(std::vector<Effect>& effects, bool active, QuietReason reason);

    CompanionConfig config_;
    ReflexMatcher reflex_matcher_;

    CompanionState state_ = CompanionState::Disabled;
    bool voice_active_ = false;
    // Live-mode epoch (Gemini speech-to-speech): orthogonal to voice_active_
    // like the voice overlay itself. While set, the core sits in Listening
    // for the whole epoch; mic audio streams to Gemini, and only reflex
    // utterances (Mute/Wait/New session, fired by the widget from assembled
    // input transcriptions) enter handle_speech_final.
    bool live_active_ = false;
    bool quiet_active_ = false;
    QuietReason quiet_reason_ = QuietReason::None;

    std::string outstanding_normal_token_; // token of the in-flight user prompt, "" if none
    // Origin of the in-flight turn (spoken vs typed), stamped at send_now.
    // Completion surfacing routes by ORIGINAL channel even if the widget
    // was closed mid-thinking (which exits voice): voice turns speak,
    // typed turns slide the full widget down.
    bool outstanding_from_voice_ = false;
    std::string last_sent_text_; // prompt stashed at send_now for ReplyFailed entry-restore
    std::string held_reply_text_;          // withheld reply text while QuietHeld (voice resume)
    std::uint64_t turn_seq_ = 0;

    // Voice listen-cycle timer bookkeeping (silence abort): armed kind +
    // generation; interim activity re-arms (trailing silence), stale fires drop.
    bool listen_timer_armed_ = false;
    TimeoutKind listen_timer_kind_ = TimeoutKind::SilenceAfterWake;
    std::uint64_t listen_generation_ = 0;

    // Annotation send gate (§5.2).
    bool annotation_active_ = false;
    std::uint64_t annotation_generation_ = 0; // completions must match the active mark
    bool has_held_text_ = false;
    std::string held_text_;
    bool held_from_voice_ = false; // origin of held_text_ (annotation gate)
    std::vector<std::string> pending_attachments_;

    // Quiet handshake (§6.3).
    QuietPhase quiet_phase_ = QuietPhase::None;
    std::string quiet_turn_token_;
    bool has_pending_nudge_ = false;
    std::string pending_nudge_text_;
    bool held_reply_from_voice_ = false; // origin of held_reply_text_ (typed-vs-spoken surfacing)

    std::vector<QueuedCard> queued_cards_;

    bool renewal_recommended_ = false;
    bool new_session_reflex_pending_ = false;
};

} // namespace realmheart::services::companion
