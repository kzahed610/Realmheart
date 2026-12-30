#include "services/companion/BehaviourCore.hpp"

#include <algorithm>
#include <cctype>
#include <utility>

namespace realmheart::services::companion {
namespace {

std::string trim_copy(const std::string& text) {
    std::size_t begin = 0;
    while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    return text.substr(begin, end - begin);
}

// NO_REPLY comparison form: trimmed, one trailing sentence mark stripped,
// ASCII-lowercased. Mirrors ReflexMatcher normalization.
std::string normalize_token(const std::string& text) {
    std::string out = trim_copy(text);
    if (!out.empty() && (out.back() == '.' || out.back() == '!' || out.back() == '?')) {
        out.pop_back();
    }
    for (char& ch : out) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return out;
}

CompanionEvent simple(CompanionEvent::Kind kind) {
    CompanionEvent event;
    event.kind = kind;
    return event;
}

// H4 (system hidden notes): delivery-failure continuity trace —
// queued so the NEXT successful send tells the agent the failed
// message was never answered (shared by normal + Dormant arms).
Effect make_h4_failure_trace() {
    Effect trace;
    trace.kind = EffectKind::QueueContextTrace;
    trace.text =
        "System note: an earlier message failed to reach you "
        "(gateway/bridge failure) and was handed back to the user "
        "to resend or edit. It was never answered — don't treat "
        "the topic as already discussed.";
    return trace;
}

} // namespace

// --- CompanionEvent factories -------------------------------------------------

CompanionEvent CompanionEvent::component_enabled() { return simple(Kind::ComponentEnabled); }
CompanionEvent CompanionEvent::component_disabled() { return simple(Kind::ComponentDisabled); }

CompanionEvent CompanionEvent::gateway_reachability(bool reachable) {
    CompanionEvent event = simple(Kind::GatewayReachability);
    event.flag = reachable;
    return event;
}

CompanionEvent CompanionEvent::user_opened_widget() { return simple(Kind::UserOpenedWidget); }
CompanionEvent CompanionEvent::user_closed_widget() { return simple(Kind::UserClosedWidget); }
CompanionEvent CompanionEvent::proactivity_paused() { return simple(Kind::ProactivityPaused); }
CompanionEvent CompanionEvent::panel_presented() { return simple(Kind::PanelPresented); }

CompanionEvent CompanionEvent::prompt_submit_requested(std::string text) {
    CompanionEvent event = simple(Kind::PromptSubmitRequested);
    event.text = std::move(text);
    return event;
}

CompanionEvent CompanionEvent::reply_delta(std::string text, std::string token) {
    CompanionEvent event = simple(Kind::ReplyDelta);
    event.text = std::move(text);
    event.token = std::move(token);
    return event;
}

CompanionEvent CompanionEvent::reply_completed(std::string text, std::string token, bool failed,
                                                bool not_admitted) {
    CompanionEvent event = simple(Kind::ReplyCompleted);
    event.text = std::move(text);
    event.token = std::move(token);
    event.failed = failed;
    event.not_admitted = not_admitted;
    return event;
}

CompanionEvent CompanionEvent::proactive_notice(std::string notice_id, std::string summary,
                                                NoticeSource source, Urgency urgency) {
    CompanionEvent event = simple(Kind::ProactiveNotice);
    event.token = std::move(notice_id);
    event.text = std::move(summary);
    event.notice_source = source;
    event.urgency = urgency;
    return event;
}

CompanionEvent CompanionEvent::voice_setup_finished(std::string engine, bool ok,
                                                    std::string detail) {
    CompanionEvent event = simple(Kind::VoiceSetupFinished);
    event.token = std::move(engine);
    event.flag = ok;
    event.text = std::move(detail);
    return event;
}

CompanionEvent CompanionEvent::voice_capture_failed() {
    // L-12: no payload — the widget owns the error text (subtitle).
    return simple(Kind::VoiceCaptureFailed);
}

CompanionEvent CompanionEvent::quiet_context_changed(bool active, QuietReason reason) {
    CompanionEvent event = simple(Kind::QuietContextChanged);
    event.flag = active;
    event.quiet_reason = reason;
    return event;
}

CompanionEvent CompanionEvent::wake_word_detected() { return simple(Kind::WakeWordDetected); }

CompanionEvent CompanionEvent::speech_interim(std::string text) {
    CompanionEvent event = simple(Kind::SpeechInterim);
    event.text = std::move(text);
    return event;
}

CompanionEvent CompanionEvent::speech_final(std::string text) {
    CompanionEvent event = simple(Kind::SpeechFinal);
    event.text = std::move(text);
    return event;
}

CompanionEvent CompanionEvent::tts_playback_finished() { return simple(Kind::TtsPlaybackFinished); }
CompanionEvent CompanionEvent::annotation_mark_started() { return simple(Kind::AnnotationMarkStarted); }

CompanionEvent CompanionEvent::annotation_completed(std::string attachment_id) {
    CompanionEvent event = simple(Kind::AnnotationCompleted);
    event.token = std::move(attachment_id);
    return event;
}

CompanionEvent CompanionEvent::annotation_completed_batch(std::vector<std::string> attachment_ids) {
    CompanionEvent event = simple(Kind::AnnotationBatchCompleted);
    event.attachments = std::move(attachment_ids);
    return event;
}

CompanionEvent CompanionEvent::annotation_cancelled() { return simple(Kind::AnnotationCancelled); }

CompanionEvent CompanionEvent::annotation_attachment_removed(std::string attachment_id) {
    CompanionEvent event = simple(Kind::AnnotationAttachmentRemoved);
    event.token = std::move(attachment_id);
    return event;
}

CompanionEvent CompanionEvent::timeout_fired(TimeoutKind kind, std::uint64_t generation) {
    CompanionEvent event = simple(Kind::TimeoutFired);
    event.timeout_kind = kind;
    event.generation = generation;
    return event;
}

CompanionEvent CompanionEvent::compaction_count_observed(int count) {
    CompanionEvent event = simple(Kind::CompactionCountObserved);
    event.count = count;
    return event;
}

CompanionEvent CompanionEvent::session_renewed(bool success) {
    CompanionEvent event = simple(Kind::SessionRenewed);
    event.flag = success;
    return event;
}

CompanionEvent CompanionEvent::inbox_card_dismissed(std::string notice_id) {
    CompanionEvent event = simple(Kind::InboxCardDismissed);
    event.token = std::move(notice_id);
    return event;
}

CompanionEvent CompanionEvent::user_requested_new_session() {
    return simple(Kind::UserRequestedNewSession);
}

CompanionEvent CompanionEvent::live_session_started() {
    return simple(Kind::LiveSessionStarted);
}

CompanionEvent CompanionEvent::live_session_ended() {
    return simple(Kind::LiveSessionEnded);
}

CompanionEvent CompanionEvent::voice_disabled() {
    return simple(Kind::VoiceDisabled);
}

// --- BehaviourCore ------------------------------------------------------------

BehaviourCore::BehaviourCore(CompanionConfig config)
    : config_(std::move(config)),
      reflex_matcher_(config_.wake_phrase, config_.reflex_phrases) {}

void BehaviourCore::set_wake_phrase(std::string phrase) {
    config_.wake_phrase = phrase;
    reflex_matcher_ = ReflexMatcher(config_.wake_phrase, config_.reflex_phrases);
}

void BehaviourCore::set_reflex_phrases(ReflexPhrases phrases) {
    config_.reflex_phrases = phrases;
    reflex_matcher_ = ReflexMatcher(config_.wake_phrase, config_.reflex_phrases);
}

std::string BehaviourCore::next_turn_token() {
    return "turn-" + std::to_string(++turn_seq_);
}

bool BehaviourCore::is_no_reply(const std::string& text) const {
    const std::string normalized = normalize_token(text);
    // An empty hidden reply is a model saying nothing: treat as staying quiet.
    return normalized.empty() || normalized == normalize_token(config_.no_reply_token);
}

std::string BehaviourCore::quiet_reason_name(QuietReason reason) const {
    switch (reason) {
        case QuietReason::Fullscreen: return "fullscreen window";
        case QuietReason::Game: return "game";
        case QuietReason::Locked: return "screen locked";
        case QuietReason::UserApp: return "user-configured app";
        case QuietReason::None: break;
    }
    return "quiet context";
}

std::string BehaviourCore::hidden_round1_text() const {
    return "System note: a reply in this companion session just finished, but it is being "
           "withheld from the user because the user is in a quiet context (" +
           quiet_reason_name(quiet_reason_) + "). Reply with exactly " + config_.no_reply_token +
           " to stay silent, or with a short nudge only if genuinely urgent.";
}

std::string BehaviourCore::hidden_round2_text() const {
    return "System note: the user has left the quiet context (" + quiet_reason_name(quiet_reason_) +
           "). Send the nudge for the withheld result now.";
}

void BehaviourCore::flush_queued_cards(std::vector<Effect>& effects) {
    for (const QueuedCard& card : queued_cards_) {
        Effect effect;
        effect.kind = EffectKind::PresentInboxCard;
        effect.token = card.notice_id;
        effect.text = card.summary;
        effects.push_back(std::move(effect));
    }
    queued_cards_.clear();
}

void BehaviourCore::queue_or_present_card(std::vector<Effect>& effects, const std::string& notice_id,
                                          const std::string& summary, Urgency urgency) {
    const bool must_queue =
        quiet_active_ || state_ == CompanionState::Dormant || state_ == CompanionState::QuietHeld;
    if (must_queue) {
        queued_cards_.push_back(QueuedCard{notice_id, summary});
        return;
    }
    Effect effect;
    effect.kind = EffectKind::PresentInboxCard;
    effect.token = notice_id;
    effect.text = summary;
    effects.push_back(std::move(effect));
    if (urgency == Urgency::Urgent && state_ == CompanionState::IdleHidden) {
        Effect show;
        show.kind = EffectKind::ShowWidget;
        effects.push_back(std::move(show));
        state_ = CompanionState::IdleVisible;
    }
}

void BehaviourCore::clear_annotation_state() {
    annotation_active_ = false;
    // Generation counter stays monotonic across clears: stale flights
    // from before the clear can never collide with the next mark.
    has_held_text_ = false;
    held_text_.clear();
    held_from_voice_ = false;
    pending_attachments_.clear();
}

void BehaviourCore::arm_listen_timeout(std::vector<Effect>& effects, TimeoutKind kind) {
    if (listen_timer_armed_) {
        Effect cancel;
        cancel.kind = EffectKind::CancelTimeout;
        cancel.timeout_kind = listen_timer_kind_;
        effects.push_back(std::move(cancel));
    }
    listen_timer_armed_ = true;
    listen_timer_kind_ = kind;
    ++listen_generation_;
    Effect schedule;
    schedule.kind = EffectKind::ScheduleTimeout;
    schedule.timeout_kind = kind;
    schedule.timeout_ms = kind == TimeoutKind::SilenceAfterWake ? config_.silence_after_wake_ms
                                                                : config_.followup_silence_ms;
    schedule.generation = listen_generation_;
    effects.push_back(std::move(schedule));
}

void BehaviourCore::disarm_listen_timeout(std::vector<Effect>& effects) {
    if (!listen_timer_armed_) {
        return;
    }
    Effect cancel;
    cancel.kind = EffectKind::CancelTimeout;
    cancel.timeout_kind = listen_timer_kind_;
    effects.push_back(std::move(cancel));
    listen_timer_armed_ = false;
    ++listen_generation_; // invalidate any fire already in flight for the old arming
}

void BehaviourCore::exit_voice(std::vector<Effect>& effects, bool stop_speech) {
    // Annotation teardown is unconditional: non-voice close/exit paths route
    // through here too and must not leak pending marks into later prompts.
    clear_annotation_state();
    if (live_active_) {
        // Every voice exit ends the live epoch with it (mute, close,
        // pause, disable, panel-present) — the widget stops its live
        // worker on this effect. In-flight LIVE delegations are the
        // controller's concern, never cancelled by a surface close.
        Effect stop_live;
        stop_live.kind = EffectKind::StopLiveSession;
        effects.push_back(std::move(stop_live));
        live_active_ = false;
    }
    if (!voice_active_) {
        return;
    }
    if (stop_speech) {
        Effect stop;
        stop.kind = EffectKind::StopTts;
        effects.push_back(std::move(stop));
    }
    Effect stop_listening;
    stop_listening.kind = EffectKind::StopListening;
    effects.push_back(std::move(stop_listening));
    disarm_listen_timeout(effects);
    voice_active_ = false;
    new_session_reflex_pending_ = false;
    clear_annotation_state();
}

void BehaviourCore::clear_quiet_hold() {
    quiet_phase_ = QuietPhase::None;
    quiet_turn_token_.clear();
    has_pending_nudge_ = false;
    pending_nudge_text_.clear();
    held_reply_text_.clear();
    held_reply_from_voice_ = false;
}

void BehaviourCore::surface_nudge(std::vector<Effect>& effects, const std::string& text,
                                  bool from_voice) {
    if (voice_active_) {
        state_ = CompanionState::Speaking;
        Effect speak;
        speak.kind = EffectKind::SpeakText;
        speak.text = text;
        speak.from_voice = from_voice;
        effects.push_back(std::move(speak));
        return;
    }
    state_ = CompanionState::Nudging;
    Effect nudge;
    nudge.kind = EffectKind::PresentNudge;
    nudge.text = text;
    nudge.from_voice = from_voice;
    effects.push_back(std::move(nudge));
    Effect show;
    show.kind = EffectKind::ShowWidget;
    effects.push_back(std::move(show));
}

void BehaviourCore::emit_outstanding_cancels(std::vector<Effect>& effects, bool include_normal) {
    if ((quiet_phase_ == QuietPhase::AwaitingHiddenReply ||
         quiet_phase_ == QuietPhase::AwaitingNudgeReply) &&
        !quiet_turn_token_.empty()) {
        Effect cancel;
        cancel.kind = EffectKind::CancelPrompt;
        cancel.token = quiet_turn_token_;
        effects.push_back(std::move(cancel));
        Effect remove;
        remove.kind = EffectKind::DeleteTurn;
        remove.token = quiet_turn_token_;
        effects.push_back(std::move(remove));
    }
    if (include_normal && !outstanding_normal_token_.empty()) {
        Effect cancel;
        cancel.kind = EffectKind::CancelPrompt;
        cancel.token = outstanding_normal_token_;
        effects.push_back(std::move(cancel));
    }
}

void BehaviourCore::enter_listening(std::vector<Effect>& effects, bool show_widget) {
    state_ = CompanionState::Listening;
    voice_active_ = true;
    if (show_widget) {
        Effect show;
        show.kind = EffectKind::ShowWidget;
        effects.push_back(std::move(show));
    }
    Effect start;
    start.kind = EffectKind::StartListening;
    effects.push_back(std::move(start));
    arm_listen_timeout(effects, TimeoutKind::SilenceAfterWake);
}

void BehaviourCore::send_now(std::vector<Effect>& effects, const std::string& text,
                             bool from_voice) {
    if (trim_copy(text).empty()) {
        return; // defense in depth: callers guard ingress, never send empty prompts
    }
    Effect send;
    send.kind = EffectKind::SendPrompt;
    send.text = text;
    send.token = next_turn_token();
    send.attachments = pending_attachments_;
    pending_attachments_.clear();
    has_held_text_ = false;
    held_text_.clear();
    held_from_voice_ = false;
    outstanding_normal_token_ = send.token;
    outstanding_from_voice_ = from_voice;
    last_sent_text_ = text;
    effects.push_back(std::move(send));
}

void BehaviourCore::handle_speech_final(std::vector<Effect>& effects, const std::string& text) {
    if (trim_copy(text).empty()) {
        return; // STT silence/noise artifact: not speech, disarms nothing
    }
    const ReflexAction reflex = reflex_matcher_.match(text);

    if (reflex == ReflexAction::Mute) {
        // Exact-word mute wins over annotation holds and any pending send (§7.3).
        exit_voice(effects, state_ == CompanionState::Speaking);
        Effect trace;
        trace.kind = EffectKind::QueueContextTrace;
        trace.text = ReflexMatcher::trace_line(ReflexAction::Mute);
        effects.push_back(std::move(trace));
        state_ = CompanionState::IdleVisible;
        return;
    }

    if (reflex == ReflexAction::Wait) {
        // Halt-and-listen: stop whatever the agent is doing RIGHT NOW
        // (playback or generation) and hand the mic straight back to
        // the user. The voice session itself continues.
        const auto queue_trace = [&]() {
            Effect trace;
            trace.kind = EffectKind::QueueContextTrace;
            trace.text = ReflexMatcher::trace_line(ReflexAction::Wait);
            effects.push_back(std::move(trace));
        };
        if (state_ == CompanionState::Speaking) {
            Effect stop;
            stop.kind = EffectKind::StopTts;
            effects.push_back(std::move(stop));
            Effect start;
            start.kind = EffectKind::StartListening;
            effects.push_back(std::move(start));
            state_ = CompanionState::Listening;
            queue_trace();
            arm_listen_timeout(effects, TimeoutKind::FollowupSilence);
            return;
        }
        if (state_ == CompanionState::Thinking) {
            // Generation in flight: cancel it outright (prompt +
            // session rewind, like the new-session cancel path) so
            // the reply never lands or speaks.
            if (!outstanding_normal_token_.empty()) {
                Effect cancel;
                cancel.kind = EffectKind::CancelPrompt;
                cancel.token = outstanding_normal_token_;
                effects.push_back(std::move(cancel));
                Effect remove;
                remove.kind = EffectKind::DeleteTurn;
                remove.token = outstanding_normal_token_;
                effects.push_back(std::move(remove));
                outstanding_normal_token_.clear();
                last_sent_text_.clear();
            }
            Effect start;
            start.kind = EffectKind::StartListening;
            effects.push_back(std::move(start));
            state_ = CompanionState::Listening;
            queue_trace();
            arm_listen_timeout(effects, TimeoutKind::FollowupSilence);
            return;
        }
        // Listening (or any other voice-active state): just stay
        // listening with a fresh silence window; nothing to stop.
        if (voice_active_ && !live_active_) {
            arm_listen_timeout(effects, TimeoutKind::FollowupSilence);
            Effect note;
            note.kind = EffectKind::ShowSubtitle;
            note.text = "Waiting \u2014 listening";
            effects.push_back(std::move(note));
        }
        return;
    }

    if (reflex == ReflexAction::NewSession) {
        clear_annotation_state();
        new_session_reflex_pending_ = true;
        disarm_listen_timeout(effects);
        // A turn still generating on the OLD session must not land
        // (or speak) after the switch: cancel + rewind it first.
        if (!outstanding_normal_token_.empty()) {
            Effect cancel;
            cancel.kind = EffectKind::CancelPrompt;
            cancel.token = outstanding_normal_token_;
            effects.push_back(std::move(cancel));
            Effect remove;
            remove.kind = EffectKind::DeleteTurn;
            remove.token = outstanding_normal_token_;
            effects.push_back(std::move(remove));
            outstanding_normal_token_.clear();
            last_sent_text_.clear();
        }
        if (state_ == CompanionState::Speaking) {
            Effect stop;
            stop.kind = EffectKind::StopTts;
            effects.push_back(std::move(stop));
            Effect start;
            start.kind = EffectKind::StartListening;
            effects.push_back(std::move(start));
            state_ = CompanionState::Listening;
        }
        Effect start_new;
        start_new.kind = EffectKind::StartNewSession;
        effects.push_back(std::move(start_new));
        if (!quiet_active_) {
            Effect ack;
            ack.kind = EffectKind::SpeakCanned;
            ack.text = "new-session-ack";
            effects.push_back(std::move(ack));
        }
        Effect trace;
        trace.kind = EffectKind::QueueContextTrace;
        trace.text = ReflexMatcher::trace_line(ReflexAction::NewSession);
        effects.push_back(std::move(trace));
        arm_listen_timeout(effects, TimeoutKind::FollowupSilence);
        return;
    }

    if (live_active_) {
        // Live utterances never become core prompts: Gemini owns the
        // conversation turn, delegations route through the live
        // controller. Only reflexes (handled above) enter here.
        return;
    }

    if (annotation_active_) {
        held_text_ = text;
        has_held_text_ = true;
        held_from_voice_ = true;
        disarm_listen_timeout(effects);
        Effect status;
        status.kind = EffectKind::SendHeldStatus;
        status.text = "Waiting for you to mark before thinking";
        effects.push_back(std::move(status));
        return;
    }

    disarm_listen_timeout(effects);
    send_now(effects, text, true);
    state_ = CompanionState::Thinking;
}

void BehaviourCore::handle_reply_completed(std::vector<Effect>& effects, const std::string& text,
                                           const std::string& token, bool failed) {
    const bool empty = trim_copy(text).empty();

    // Normal user turn: route strictly by outstanding token.
    if (!token.empty() && token == outstanding_normal_token_) {
        // Origin decides surfacing: a voice turn speaks its reply and a
        // typed turn slides the full widget down — even when the widget
        // was closed mid-thinking (which exits voice but never cancels
        // the turn). Typed turns only ever exist on the HOME/Standard
        // lane; there is no typed-Live path.
        const bool from_voice = outstanding_from_voice_;
        outstanding_normal_token_.clear();
        outstanding_from_voice_ = false;
        const std::string sent_text = last_sent_text_;
        last_sent_text_.clear();
        if (failed) {
            // Never reached the model (bridge-side failure): surface a
            // failure notice instead of a fabricated reply, and unstick.
            Effect failure;
            failure.kind = EffectKind::ReplyFailed;
            failure.text = text;
            failure.user_text = sent_text;
            effects.push_back(std::move(failure));
            // H4 (system hidden notes): delivery-failure continuity —
            // queue a trace so the NEXT successful send tells the
            // agent this message was never answered (it was restored
            // to the user's editor instead).
            effects.push_back(make_h4_failure_trace());
            if (voice_active_ && !quiet_active_) {
                // Mirror the empty-completion voice path: re-arm listening.
                state_ = CompanionState::Listening;
                Effect start;
                start.kind = EffectKind::StartListening;
                effects.push_back(std::move(start));
                arm_listen_timeout(effects, TimeoutKind::FollowupSilence);
            } else {
                state_ = CompanionState::IdleVisible;
                Effect show;
                show.kind = EffectKind::ShowWidget;
                show.user_initiated = true;
                effects.push_back(std::move(show));
            }
            return;
        }
        if (empty) {
            // Degenerate completion: clear the turn, surface nothing new.
            if (quiet_active_) {
                state_ = CompanionState::IdleVisible;
            } else if (voice_active_) {
                state_ = CompanionState::Listening;
                Effect start;
                start.kind = EffectKind::StartListening;
                effects.push_back(std::move(start));
                arm_listen_timeout(effects, TimeoutKind::FollowupSilence);
            } else if (from_voice) {
                // Voice turn whose widget was closed mid-flight: an empty
                // completion surfaces nothing and must not reopen the mic.
                state_ = CompanionState::IdleHidden;
            } else {
                state_ = CompanionState::IdleVisible;
                Effect show;
                show.kind = EffectKind::ShowWidget;
                show.user_initiated = true;
                effects.push_back(std::move(show));
            }
            return;
        }

        if (quiet_active_) {
            // Quiet precedence over voice: never speak a held reply aloud.
            held_reply_text_ = text;
            held_reply_from_voice_ = from_voice;
            state_ = CompanionState::QuietHeld;
            quiet_phase_ = QuietPhase::AwaitingHiddenReply;
            has_pending_nudge_ = false;
            pending_nudge_text_.clear();
            Effect hidden;
            hidden.kind = EffectKind::SendHiddenTurn;
            hidden.text = hidden_round1_text();
            hidden.token = next_turn_token();
            quiet_turn_token_ = hidden.token;
            effects.push_back(std::move(hidden));
            return;
        }

        if (voice_active_ || from_voice) {
            state_ = CompanionState::Speaking;
            if (!voice_active_) {
                // Widget was closed mid-thinking (voice exited, turn kept):
                // surface first, then speak — the reply is heard, not
                // silently buffered behind a hidden surface.
                Effect show;
                show.kind = EffectKind::ShowWidget;
                show.user_initiated = true;
                effects.push_back(std::move(show));
            }
            Effect speak;
            speak.kind = EffectKind::SpeakText;
            speak.text = text;
            speak.from_voice = from_voice;
            effects.push_back(std::move(speak));
            return;
        }

        state_ = CompanionState::IdleVisible;
        Effect show;
        show.kind = EffectKind::ShowWidget;
        show.user_initiated = true;
        effects.push_back(std::move(show));
        return;
    }

    // Hidden quiet-handshake turn: route strictly by quiet token.
    if (state_ == CompanionState::QuietHeld && !token.empty() && token == quiet_turn_token_) {
        const bool no_reply = failed || is_no_reply(text);
        const std::string held = held_reply_text_;
        // Captured before any clear_quiet_hold() below wipes the origin.
        const bool held_from_voice = held_reply_from_voice_;

        if (quiet_phase_ == QuietPhase::AwaitingHiddenReply) {
            quiet_turn_token_.clear();
            if (no_reply) {
                if (quiet_active_) {
                    quiet_phase_ = QuietPhase::AwaitingQuietExit;
                } else {
                    // Quiet ended while awaiting: surface the held result now.
                    clear_quiet_hold();
                    if (voice_active_ && !held.empty()) {
                        state_ = CompanionState::Speaking;
                        Effect speak;
                        speak.kind = EffectKind::SpeakText;
                        speak.text = held;
                        speak.from_voice = held_from_voice;
                        effects.push_back(std::move(speak));
                    } else {
                        state_ = CompanionState::IdleVisible;
                        Effect show;
                        show.kind = EffectKind::ShowWidget;
                        show.user_initiated = true;
                        effects.push_back(std::move(show));
                    }
                    flush_queued_cards(effects);
                }
            } else if (quiet_active_) {
                pending_nudge_text_ = text;
                has_pending_nudge_ = true;
                quiet_phase_ = QuietPhase::AwaitingQuietExit;
            } else {
                clear_quiet_hold();
                surface_nudge(effects, text, held_from_voice);
                flush_queued_cards(effects);
            }
            return;
        }

        if (quiet_phase_ == QuietPhase::AwaitingNudgeReply) {
            quiet_turn_token_.clear();
            if (quiet_active_) {
                if (!no_reply) {
                    pending_nudge_text_ = text;
                    has_pending_nudge_ = true;
                }
                quiet_phase_ = QuietPhase::AwaitingQuietExit;
            } else if (no_reply) {
                clear_quiet_hold();
                if (voice_active_ && !held.empty()) {
                    state_ = CompanionState::Speaking;
                    Effect speak;
                    speak.kind = EffectKind::SpeakText;
                    speak.text = held;
                    speak.from_voice = held_from_voice;
                    effects.push_back(std::move(speak));
                } else {
                    state_ = CompanionState::IdleVisible;
                    Effect show;
                    show.kind = EffectKind::ShowWidget;
                    show.user_initiated = true;
                    effects.push_back(std::move(show));
                }
                flush_queued_cards(effects);
            } else {
                clear_quiet_hold();
                surface_nudge(effects, text, held_from_voice);
                flush_queued_cards(effects);
            }
            return;
        }
    }

    // Stale or duplicate completion: dropped, never consumed by another phase.
}

void BehaviourCore::handle_quiet_context(std::vector<Effect>& effects, bool active, QuietReason reason) {
    quiet_active_ = active;
    if (active) {
        quiet_reason_ = reason;
    }

    if (active && state_ == CompanionState::Speaking && voice_active_) {
        // Quiet began mid-playback: stop speaking now. Voice is retained in
        // Listening; the unspoken remainder stays transcript-only (the voice
        // service owns chunk positions, the core does not track them).
        Effect stop;
        stop.kind = EffectKind::StopTts;
        effects.push_back(std::move(stop));
        state_ = CompanionState::Listening;
        Effect start;
        start.kind = EffectKind::StartListening;
        effects.push_back(std::move(start));
        arm_listen_timeout(effects, TimeoutKind::FollowupSilence);
    }

    if (active || state_ != CompanionState::QuietHeld) {
        if (!active) {
            flush_queued_cards(effects);
        }
        return;
    }

    // Quiet exit while a result is held (§6.3 step 4).
    if (quiet_phase_ == QuietPhase::AwaitingQuietExit) {
        if (has_pending_nudge_) {
            const std::string nudge_text = pending_nudge_text_;
            const bool nudge_from_voice = held_reply_from_voice_;
            clear_quiet_hold();
            surface_nudge(effects, nudge_text, nudge_from_voice);
        } else {
            quiet_phase_ = QuietPhase::AwaitingNudgeReply;
            Effect hidden;
            hidden.kind = EffectKind::SendHiddenTurn;
            hidden.text = hidden_round2_text();
            hidden.token = next_turn_token();
            quiet_turn_token_ = hidden.token;
            effects.push_back(std::move(hidden));
        }
    }
    // AwaitingHiddenReply/AwaitingNudgeReply: the in-flight reply routes on arrival.
    flush_queued_cards(effects);
}

std::vector<Effect> BehaviourCore::handle(const CompanionEvent& event) {
    std::vector<Effect> effects;

    if (event.kind == CompanionEvent::Kind::ComponentDisabled) {
        if (state_ == CompanionState::Disabled) {
            return effects;
        }
        emit_outstanding_cancels(effects, true);
        Effect hide;
        hide.kind = EffectKind::HideWidget;
        effects.push_back(std::move(hide));
        exit_voice(effects, state_ == CompanionState::Speaking);
        clear_annotation_state();
        outstanding_normal_token_.clear();
        clear_quiet_hold();
        quiet_active_ = false;
        quiet_reason_ = QuietReason::None;
        queued_cards_.clear();
        renewal_recommended_ = false;
        new_session_reflex_pending_ = false;
        state_ = CompanionState::Disabled;
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::ComponentEnabled) {
        if (state_ == CompanionState::Disabled) {
            state_ = CompanionState::Dormant;
        }
        return effects;
    }

    if (state_ == CompanionState::Disabled) {
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::PanelPresented) {
        // A detached panel takes focus: the widget slides back to
        // IdleHidden. Unlike the pause sentinel below, this must
        // NEVER cancel the outstanding turn — the agent keeps
        // working in the background and its completion lands in
        // IdleHidden, reopening per the normal reply path. The
        // quiet handshake is likewise left untouched (a held reply
        // routes by its quiet token regardless of surface state);
        // in QuietHeld the widget is already off-screen, so this is
        // a no-op there. Dormant is a no-op here too: the
        // paused-recovery reveal is surface-only and the widget-side
        // fallback in show_panel_document covers it.
        if (state_ == CompanionState::IdleHidden || state_ == CompanionState::Dormant ||
            state_ == CompanionState::QuietHeld) {
            return effects;
        }
        if (state_ == CompanionState::Listening || state_ == CompanionState::Thinking ||
            state_ == CompanionState::Speaking) {
            exit_voice(effects, state_ == CompanionState::Speaking);
        } else {
            clear_annotation_state();
        }
        Effect hide;
        hide.kind = EffectKind::HideWidget;
        effects.push_back(std::move(hide));
        state_ = CompanionState::IdleHidden;
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::ProactivityPaused) {
        // Global pause sentinel appeared. Return to IdleHidden from
        // ANY visible state so core and widget can never desync
        // (a suppressed reveal with core still "shown" bricks
        // gesture-opens). Queued cards stay queued; quiet context
        // is independent and preserved.
        if (state_ == CompanionState::IdleHidden || state_ == CompanionState::Dormant) {
            return effects;
        }
        emit_outstanding_cancels(effects, true);
        Effect hide;
        hide.kind = EffectKind::HideWidget;
        effects.push_back(std::move(hide));
        exit_voice(effects, state_ == CompanionState::Speaking);
        clear_annotation_state();
        outstanding_normal_token_.clear();
        clear_quiet_hold();
        state_ = CompanionState::IdleHidden;
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::GatewayReachability) {
        Effect status;
        status.kind = EffectKind::SetGatewayStatus;
        status.gateway_reachable = event.flag;
        status.text = event.flag ? "gateway reachable" : "gateway unreachable";
        if (event.flag) {
            if (state_ == CompanionState::Dormant) {
                state_ = CompanionState::IdleHidden;
                effects.push_back(std::move(status));
                // N-14: fail-route a retained token NOW. If the
                // bridge's synthetic failure lands after this
                // transition it would be dropped in IdleHidden and
                // the prompt silently lost (fast-flap ordering).
                if (!outstanding_normal_token_.empty()) {
                    outstanding_normal_token_.clear();
                    outstanding_from_voice_ = false;
                    Effect failure;
                    failure.kind = EffectKind::ReplyFailed;
                    failure.text = "gateway recovered before the turn settled";
                    failure.user_text = last_sent_text_;
                    last_sent_text_.clear();
                    effects.push_back(std::move(failure));
                    effects.push_back(make_h4_failure_trace());
                }
                flush_queued_cards(effects);
            }
            return effects;
        }
        effects.push_back(std::move(status));
        if (state_ != CompanionState::Dormant) {
            // H-02: keep core and surface in sync across an outage. A
            // revealed widget must hide on Dormant entry (mirrors the
            // pause handler above) — otherwise revealed_ stays true
            // while Dormant/IdleHidden ignore UserClosedWidget and the
            // toggle can never close it again. The outstanding normal
            // token is deliberately RETAINED: the bridge synthesizes a
            // failed completion for it on disconnect, and the Dormant
            // arm routes that to ReplyFailed (entry restore) instead of
            // silently dropping the user's prompt.
            const bool was_hidden = state_ == CompanionState::IdleHidden;
            emit_outstanding_cancels(effects, false); // quiet generation only; normal turn outcome is bridge-owned
            exit_voice(effects, state_ == CompanionState::Speaking);
            clear_annotation_state();
            clear_quiet_hold();
            quiet_active_ = false;
            quiet_reason_ = QuietReason::None;
            state_ = CompanionState::Dormant;
            if (!was_hidden) {
                Effect hide;
                hide.kind = EffectKind::HideWidget;
                effects.push_back(std::move(hide));
            }
        }
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::QuietContextChanged) {
        handle_quiet_context(effects, event.flag, event.quiet_reason);
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::CompactionCountObserved) {
        const int clamped = std::max(0, event.count);
        if (clamped >= config_.compaction_renewal_threshold) {
            if (!renewal_recommended_) {
                renewal_recommended_ = true;
                Effect recommend;
                recommend.kind = EffectKind::RecommendSessionRenewal;
                recommend.text = std::to_string(clamped);
                effects.push_back(std::move(recommend));
                // H3 (system hidden notes): renewal-loss prevention —
                // one hidden turn so the agent records open loops as
                // agenda items before any fresh start loses them.
                Effect hidden;
                hidden.kind = EffectKind::SendHiddenTurn;
                hidden.token = next_turn_token();
                hidden.text =
                    "System note: this session is long, and a fresh start has just been "
                    "recommended to the user. Before they act on it, take a moment to "
                    "record anything from this conversation that still matters after a "
                    "restart — open loops, decisions, unfinished threads — as agenda "
                    "items using the agenda tool. Then reply NO_REPLY and say nothing "
                    "to the user.";
                effects.push_back(std::move(hidden));
            }
        } else {
            renewal_recommended_ = false;
        }
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::InboxCardDismissed) {
        std::vector<QueuedCard> remaining;
        for (const QueuedCard& card : queued_cards_) {
            if (card.notice_id != event.token) {
                remaining.push_back(card);
            }
        }
        queued_cards_ = std::move(remaining);
        Effect dismiss;
        dismiss.kind = EffectKind::DismissCard;
        dismiss.token = event.token;
        effects.push_back(std::move(dismiss));
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::SessionRenewed) {
        if (event.flag) {
            renewal_recommended_ = false;
        }
        if (new_session_reflex_pending_) {
            new_session_reflex_pending_ = false;
            if (voice_active_ && !quiet_active_) {
                Effect canned;
                canned.kind = EffectKind::SpeakCanned;
                canned.text = event.flag ? "new-session-done" : "new-session-failed";
                effects.push_back(std::move(canned));
            }
        }
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::TimeoutFired) {
        if (live_active_) {
            // Live epochs have no trailing-silence abort: the server's
            // inactivity timeout and explicit Mute/close own ending it.
            // A stray Standard-mode clock must never kill a live session.
            listen_timer_armed_ = false;
            return effects;
        }
        if (state_ == CompanionState::Listening && listen_timer_armed_ &&
            event.timeout_kind == listen_timer_kind_ && event.generation == listen_generation_) {
            // Trailing-silence abort: no LLM call, no surface noise (§7.1).
            listen_timer_armed_ = false;
            exit_voice(effects, false);
            state_ = CompanionState::IdleVisible;
        }
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::ProactiveNotice) {
        queue_or_present_card(effects, event.token, event.text, event.urgency);
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::VoiceSetupFinished) {
        // Setup outcomes are surfaced as a plain subtitle — but never over
        // a live voice/reply surface (the outcome is always in voice_status).
        const bool busy_surface = state_ == CompanionState::Listening ||
                                  state_ == CompanionState::Thinking ||
                                  state_ == CompanionState::Speaking ||
                                  state_ == CompanionState::QuietHeld ||
                                  state_ == CompanionState::Nudging;
        if (!busy_surface) {
            Effect note;
            note.kind = EffectKind::ShowSubtitle;
            note.text = event.text;
            effects.push_back(std::move(note));
        }
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::UserRequestedNewSession) {
        if (live_active_) {
            // Live new-session rotates the LIVE lane, never HOME: stop the
            // live epoch only. The widget intercepts its button in live
            // mode and starts the fresh epoch itself; this is the backstop
            // for any other producer of the event.
            Effect stop_live;
            stop_live.kind = EffectKind::StopLiveSession;
            effects.push_back(std::move(stop_live));
            live_active_ = false;
            voice_active_ = false;
            clear_annotation_state();
            state_ = CompanionState::IdleVisible;
            return effects;
        }
        // UI button: abandon the current turn/session state entirely and
        // start fresh through the bridge renewal path.
        if (!outstanding_normal_token_.empty()) {
            Effect cancel;
            cancel.kind = EffectKind::CancelPrompt;
            cancel.token = outstanding_normal_token_;
            effects.push_back(std::move(cancel));
            outstanding_normal_token_.clear();
        }
        if ((quiet_phase_ == QuietPhase::AwaitingHiddenReply ||
             quiet_phase_ == QuietPhase::AwaitingNudgeReply) &&
            !quiet_turn_token_.empty()) {
            Effect cancel;
            cancel.kind = EffectKind::CancelPrompt;
            cancel.token = quiet_turn_token_;
            effects.push_back(std::move(cancel));
            Effect remove;
            remove.kind = EffectKind::DeleteTurn;
            remove.token = quiet_turn_token_;
            effects.push_back(std::move(remove));
        }
        clear_annotation_state();
        if (voice_active_) {
            if (state_ == CompanionState::Speaking) {
                Effect stop;
                stop.kind = EffectKind::StopTts;
                effects.push_back(std::move(stop));
            }
            Effect stop_listening;
            stop_listening.kind = EffectKind::StopListening;
            effects.push_back(std::move(stop_listening));
            for (const TimeoutKind kind : {TimeoutKind::SilenceAfterWake, TimeoutKind::FollowupSilence}) {
                Effect cancel_timeout;
                cancel_timeout.kind = EffectKind::CancelTimeout;
                cancel_timeout.timeout_kind = kind;
                effects.push_back(std::move(cancel_timeout));
            }
            voice_active_ = false;
        }
        clear_quiet_hold();
        new_session_reflex_pending_ = true;
        Effect start_new;
        start_new.kind = EffectKind::StartNewSession;
        effects.push_back(std::move(start_new));
        if (state_ == CompanionState::Listening || state_ == CompanionState::Thinking ||
            state_ == CompanionState::Speaking || state_ == CompanionState::QuietHeld ||
            state_ == CompanionState::Nudging) {
            state_ = CompanionState::IdleVisible;
        }
        return effects;
    }

    // Annotation send gate (§5.2): accepted wherever a surface can be marking.
    if (event.kind == CompanionEvent::Kind::AnnotationMarkStarted ||
        event.kind == CompanionEvent::Kind::AnnotationCompleted ||
        event.kind == CompanionEvent::Kind::AnnotationBatchCompleted ||
        event.kind == CompanionEvent::Kind::AnnotationCancelled ||
        event.kind == CompanionEvent::Kind::AnnotationAttachmentRemoved) {
        const bool marking_state = state_ == CompanionState::IdleHidden ||
                                   state_ == CompanionState::IdleVisible ||
                                   state_ == CompanionState::Listening ||
                                   state_ == CompanionState::Thinking ||
                                   state_ == CompanionState::Speaking;
        if (!marking_state) {
            return effects;
        }
        if (event.kind == CompanionEvent::Kind::AnnotationAttachmentRemoved) {
            // Explicit user removal from the pending strip: drop the id if
            // held. Untagged by generation on purpose — the strip is the
            // user's live view, and only ids actually pending can match.
            std::erase(pending_attachments_, event.token);
            return effects;
        }
        if (event.kind == CompanionEvent::Kind::AnnotationMarkStarted) {
            annotation_active_ = true;
            annotation_generation_ =
                event.generation != 0 ? event.generation : annotation_generation_ + 1;
            return effects;
        }
        // Generation-tagged completions only land for the mark that is
        // actually active (stale capture flights after close/cancel/new
        // mark are dropped). Generation 0 is rejected outright: every
        // production caller tags its events.
        if (event.generation == 0 || event.generation != annotation_generation_) {
            return effects;
        }
        if (event.kind != CompanionEvent::Kind::AnnotationCancelled && !annotation_active_) {
            return effects;
        }
        annotation_active_ = false;
        constexpr std::size_t kMaxPendingAttachments = 8;
        const std::size_t pre_size = pending_attachments_.size();
        std::size_t dropped = 0;
        if (event.kind == CompanionEvent::Kind::AnnotationCompleted && !event.token.empty()) {
            if (pending_attachments_.size() < kMaxPendingAttachments) {
                pending_attachments_.push_back(event.token);
            } else {
                ++dropped;
            }
        }
        if (event.kind == CompanionEvent::Kind::AnnotationBatchCompleted) {
            for (const std::string& id : event.attachments) {
                if (pending_attachments_.size() >= kMaxPendingAttachments) {
                    ++dropped;
                    continue;
                }
                pending_attachments_.push_back(id);
            }
        }
        bool ack_flush = false;
        if (dropped > 0) {
            Effect overflow;
            overflow.kind = EffectKind::SendHeldStatus;
            if (pre_size < kMaxPendingAttachments) {
                overflow.text = "Some attachments were dropped (limit 8) — send again or Esc "
                                "while marking to send with " +
                                std::to_string(pending_attachments_.size());
                effects.push_back(std::move(overflow));
                // Hold the flush: the user sees the notice and can cancel
                // (flushes with the kept subset) or re-mark. Held text and
                // the kept subset stay pending — no silent partial send.
                return effects;
            }
            // Pending was already full before this batch: this completion
            // is the user's acknowledgment — flush with the kept subset
            // and say so, but only on the actual flush path below.
            ack_flush = true;
        }
        // Empty completion = completion without attachment: still flushes a held send.
        if (has_held_text_ &&
            (state_ == CompanionState::Listening || state_ == CompanionState::IdleVisible)) {
            if (ack_flush) {
                Effect sent_status;
                sent_status.kind = EffectKind::SendHeldStatus;
                sent_status.text = "Sent with " + std::to_string(pending_attachments_.size()) +
                                   " attachment(s); extras dropped (limit 8)";
                effects.push_back(std::move(sent_status));
            }
            const std::string text = held_text_;
            if (state_ == CompanionState::Listening) {
                disarm_listen_timeout(effects);
            }
            send_now(effects, text, held_from_voice_);
            state_ = CompanionState::Thinking;
        } else if (ack_flush) {
            Effect dropped_status;
            dropped_status.kind = EffectKind::SendHeldStatus;
            dropped_status.text = "Extras dropped (limit 8); " +
                                  std::to_string(pending_attachments_.size()) +
                                  " held — send when ready";
            effects.push_back(std::move(dropped_status));
        }
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::LiveSessionStarted) {
        // Enter the live epoch from hidden/visible: Listening for the whole
        // epoch (no silence-abort clock — the server's inactivity timeout
        // and the user's Mute/close own ending it). Already-live or busy
        // states ignore re-starts (idempotent).
        if ((state_ == CompanionState::IdleHidden || state_ == CompanionState::IdleVisible) &&
            !live_active_) {
            const bool from_hidden = state_ == CompanionState::IdleHidden;
            state_ = CompanionState::Listening;
            voice_active_ = true;
            live_active_ = true;
            if (from_hidden) {
                Effect show;
                show.kind = EffectKind::ShowWidget;
                show.user_initiated = true;
                effects.push_back(std::move(show));
            }
            Effect start;
            start.kind = EffectKind::StartListening;
            effects.push_back(std::move(start));
        }
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::VoiceDisabled) {
        // NM-10: voice switched off mid-exchange (settings/configure).
        // Exit voice coherently (TTS + listening + live stops via
        // exit_voice) and land IdleVisible when an exchange was
        // active — the surface stays open (e.g. Settings), unlike
        // ProactivityPaused which hides. Outstanding turn cancels.
        if (!voice_active_ && !live_active_) {
            return effects;
        }
        emit_outstanding_cancels(effects, true);
        const bool was_exchanging = state_ == CompanionState::Listening ||
                                    state_ == CompanionState::Thinking ||
                                    state_ == CompanionState::Speaking;
        exit_voice(effects, true);
        if (was_exchanging) {
            state_ = CompanionState::IdleVisible;
        }
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::LiveSessionEnded) {
        // Spontaneous end (quota/drop/rotation failure) resync: the widget
        // already tore its surface down; just clear flags so core and
        // surface agree. Explicit ends arrive here after exit_voice has
        // already cleared live_active_ — then this is a no-op.
        if (live_active_) {
            live_active_ = false;
            voice_active_ = false;
            clear_annotation_state();
            if (state_ == CompanionState::Listening) {
                state_ = CompanionState::IdleHidden;
            }
        }
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::VoiceCaptureFailed) {
        // L-12: widget mic capture died mid-exchange (parec gone).
        // Exit voice cleanly instead of stranding the user speaking
        // into silence until timeouts expire unexplained. Thinking
        // keeps its state — the pending reply still completes and
        // lands IdleVisible now that voice_active_ is false.
        const bool was_speaking = state_ == CompanionState::Speaking;
        exit_voice(effects, was_speaking);
        // Capture death (unlike a widget close) demotes the in-flight turn
        // to text surfacing: the mic is gone, so the completion must not
        // route to Speaking by origin. ReplyFailed entry-restore and the
        // visible landing below still apply.
        outstanding_from_voice_ = false;
        if (state_ == CompanionState::Listening || state_ == CompanionState::Speaking) {
            state_ = CompanionState::IdleVisible;
        }
        return effects;
    }

    switch (state_) {
        case CompanionState::Disabled:
            break;

        case CompanionState::Dormant:
            if (event.kind == CompanionEvent::Kind::UserOpenedWidget) {
                Effect show;
                show.kind = EffectKind::ShowWidget;
                effects.push_back(std::move(show));
                Effect status;
                status.kind = EffectKind::SetGatewayStatus;
                status.gateway_reachable = false;
                status.text = "gateway unreachable";
                effects.push_back(std::move(status));
            } else if (event.kind == CompanionEvent::Kind::UserClosedWidget) {
                // H-02: a dormant-opened widget must be closable.
                Effect hide;
                hide.kind = EffectKind::HideWidget;
                effects.push_back(std::move(hide));
            } else if (event.kind == CompanionEvent::Kind::WakeWordDetected && !quiet_active_) {
                // Wake word during a gateway outage/startup window:
                // enter listening anyway (the strip must appear and
                // capture must start — the widget-side spotter already
                // switched to Listening and would otherwise talk to a
                // core that silently drops every final). Sends while
                // unreachable fail through the bridge's ReplyFailed
                // path; GatewayReachability(true) later leaves the
                // Listening state untouched.
                enter_listening(effects, true);
            } else if (event.kind == CompanionEvent::Kind::ReplyCompleted &&
                       !event.token.empty() && event.token == outstanding_normal_token_) {
                // H-02: terminal completion for the turn retained across
                // gateway loss. Failed -> ReplyFailed so the prompt is
                // restored, never silently dropped. A success that beat
                // the disconnect is dropped here; transcript seeding on
                // reconnect recovers it.
                outstanding_normal_token_.clear();
                outstanding_from_voice_ = false;
                const std::string sent_text = last_sent_text_;
                last_sent_text_.clear();
                if (event.failed) {
                    Effect failure;
                    failure.kind = EffectKind::ReplyFailed;
                    failure.text = event.text;
                    failure.user_text = sent_text;
                    effects.push_back(std::move(failure));
                    // N-07: H4 continuity trace on this arm too (the
                    // mid-turn gateway-loss path it was written for).
                    effects.push_back(make_h4_failure_trace());
                }
            }
            break;

        case CompanionState::IdleHidden:
            if (event.kind == CompanionEvent::Kind::UserClosedWidget) {
                // H-02 resync backstop: core believes the widget is
                // hidden, but the surface fired a close (toggle) — it
                // must actually be revealed. Emit HideWidget so the two
                // can never stay desynced (post-flap landed here).
                Effect hide;
                hide.kind = EffectKind::HideWidget;
                effects.push_back(std::move(hide));
            } else if (event.kind == CompanionEvent::Kind::UserOpenedWidget) {
                state_ = CompanionState::IdleVisible;
                Effect show;
                show.kind = EffectKind::ShowWidget;
                effects.push_back(std::move(show));
            } else if (event.kind == CompanionEvent::Kind::PromptSubmitRequested) {
                // The entry is only typable while the surface is shown, so
                // a submit here means surface/core state desynced (e.g.
                // standalone launch, annotation focus churn). Treat it as
                // an implicit open instead of silently dropping the user's
                // text (verified live 2026-12-09: marked captures lost).
                if (trim_copy(event.text).empty()) {
                    break;
                }
                state_ = CompanionState::IdleVisible;
                Effect show;
                show.kind = EffectKind::ShowWidget;
                effects.push_back(std::move(show));
                if (annotation_active_) {
                    held_text_ = event.text;
                    has_held_text_ = true;
                    held_from_voice_ = false;
                    Effect status;
                    status.kind = EffectKind::SendHeldStatus;
                    status.text = "Waiting for you to mark before thinking";
                    effects.push_back(std::move(status));
                } else {
                    send_now(effects, event.text, false);
                    state_ = CompanionState::Thinking;
                }
            } else if (event.kind == CompanionEvent::Kind::WakeWordDetected && !quiet_active_) {
                enter_listening(effects, true);
            } else if (event.kind == CompanionEvent::Kind::ReplyCompleted) {
                handle_reply_completed(effects, event.text, event.token, event.failed);
            }
            break;

        case CompanionState::IdleVisible:
            if (event.kind == CompanionEvent::Kind::UserClosedWidget) {
                clear_annotation_state();
                state_ = CompanionState::IdleHidden;
                Effect hide;
                hide.kind = EffectKind::HideWidget;
                effects.push_back(std::move(hide));
            } else if (event.kind == CompanionEvent::Kind::WakeWordDetected && !quiet_active_) {
                enter_listening(effects, false);
            } else if (event.kind == CompanionEvent::Kind::PromptSubmitRequested) {
                if (trim_copy(event.text).empty()) {
                    break;
                }
                if (annotation_active_) {
                    held_text_ = event.text;
                    has_held_text_ = true;
                    held_from_voice_ = false;
                    Effect status;
                    status.kind = EffectKind::SendHeldStatus;
                    status.text = "Waiting for you to mark before thinking";
                    effects.push_back(std::move(status));
                } else {
                    send_now(effects, event.text, false);
                    state_ = CompanionState::Thinking;
                }
            } else if (event.kind == CompanionEvent::Kind::ReplyCompleted) {
                // Turn finished while the widget was reopened mid-flight.
                handle_reply_completed(effects, event.text, event.token, event.failed);
            }
            break;

        case CompanionState::Listening:
            if (event.kind == CompanionEvent::Kind::SpeechInterim) {
                if (!trim_copy(event.text).empty()) {
                    Effect subtitle;
                    subtitle.kind = EffectKind::ShowSubtitle;
                    subtitle.text = event.text;
                    effects.push_back(std::move(subtitle));
                    // Trailing-silence re-arm only when a clock is live: an
                    // annotation hold deliberately disarmed it (§5.2 gate).
                    if (listen_timer_armed_) {
                        arm_listen_timeout(effects, listen_timer_kind_);
                    }
                }
            } else if (event.kind == CompanionEvent::Kind::SpeechFinal) {
                handle_speech_final(effects, event.text);
            } else if (event.kind == CompanionEvent::Kind::PromptSubmitRequested) {
                if (trim_copy(event.text).empty()) {
                    break;
                }
                if (annotation_active_) {
                    held_text_ = event.text;
                    has_held_text_ = true;
                    held_from_voice_ = false;
                    disarm_listen_timeout(effects);
                    Effect status;
                    status.kind = EffectKind::SendHeldStatus;
                    status.text = "Waiting for you to mark before thinking";
                    effects.push_back(std::move(status));
                } else {
                    disarm_listen_timeout(effects);
                    send_now(effects, event.text, false);
                    state_ = CompanionState::Thinking;
                }
            } else if (event.kind == CompanionEvent::Kind::UserClosedWidget) {
                exit_voice(effects, false);
                Effect hide;
                hide.kind = EffectKind::HideWidget;
                effects.push_back(std::move(hide));
                state_ = CompanionState::IdleHidden;
            }
            break;

        case CompanionState::Thinking:
            if (event.kind == CompanionEvent::Kind::ReplyDelta) {
                if (!event.token.empty() && event.token == outstanding_normal_token_) {
                    Effect delta;
                    delta.kind = EffectKind::ReplyDelta;
                    delta.text = event.text;
                    effects.push_back(std::move(delta));
                }
            } else if (event.kind == CompanionEvent::Kind::ReplyCompleted) {
                handle_reply_completed(effects, event.text, event.token, event.failed);
            } else if (event.kind == CompanionEvent::Kind::SpeechFinal) {
                // Barge-in reflexes mid-generation ("wait" halts the
                // generation, "mute" exits voice, "new session"
                // switches). Non-reflex speech is ignored: the turn
                // in flight owns the conversation until it lands.
                if (reflex_matcher_.match(event.text) != ReflexAction::None) {
                    handle_speech_final(effects, event.text);
                }
            } else if (event.kind == CompanionEvent::Kind::UserClosedWidget) {
                exit_voice(effects, false);
                Effect hide;
                hide.kind = EffectKind::HideWidget;
                effects.push_back(std::move(hide));
                state_ = CompanionState::IdleHidden;
            }
            // WakeWord mid-think: ignored; the voice pipeline is
            // sequential (listen resumes after speaking, §7.1).
            break;

        case CompanionState::Speaking:
            if (event.kind == CompanionEvent::Kind::SpeechFinal) {
                const ReflexAction reflex = reflex_matcher_.match(event.text);
                if (reflex == ReflexAction::Mute || reflex == ReflexAction::Wait ||
                    reflex == ReflexAction::NewSession) {
                    handle_speech_final(effects, event.text);
                }
                // Non-reflex finals during playback are ignored: the mic is
                // gated by the voice service while TTS plays (§7.3 own-speech rule).
            } else if (event.kind == CompanionEvent::Kind::TtsPlaybackFinished) {
                if (voice_active_) {
                    state_ = CompanionState::Listening;
                    Effect start;
                    start.kind = EffectKind::StartListening;
                    effects.push_back(std::move(start));
                    arm_listen_timeout(effects, TimeoutKind::FollowupSilence);
                } else {
                    state_ = CompanionState::IdleVisible;
                }
            } else if (event.kind == CompanionEvent::Kind::UserClosedWidget) {
                exit_voice(effects, true);
                Effect hide;
                hide.kind = EffectKind::HideWidget;
                effects.push_back(std::move(hide));
                state_ = CompanionState::IdleHidden;
            }
            break;

        case CompanionState::QuietHeld:
            if (event.kind == CompanionEvent::Kind::ReplyCompleted) {
                handle_reply_completed(effects, event.text, event.token, event.failed);
            } else if (event.kind == CompanionEvent::Kind::UserOpenedWidget) {
                if (quiet_phase_ == QuietPhase::AwaitingHiddenReply ||
                    quiet_phase_ == QuietPhase::AwaitingNudgeReply) {
                    // Cancellation race (§6.3 step 5): cancel the generation and
                    // delete its session data so it never appears sent.
                    Effect cancel;
                    cancel.kind = EffectKind::CancelPrompt;
                    cancel.token = quiet_turn_token_;
                    effects.push_back(std::move(cancel));
                    Effect remove;
                    remove.kind = EffectKind::DeleteTurn;
                    remove.token = quiet_turn_token_;
                    effects.push_back(std::move(remove));
                }
                exit_voice(effects, false);
                clear_quiet_hold();
                state_ = CompanionState::IdleVisible;
                flush_queued_cards(effects);
            }
            // WakeWordDetected while quiet-held: ignored (quiet suppresses).
            break;

        case CompanionState::Nudging:
            if (event.kind == CompanionEvent::Kind::UserOpenedWidget) {
                // Acknowledging a nudge is also an annotation exit: pending
                // marks/held text from before the hold must not leak forward.
                clear_annotation_state();
                clear_quiet_hold();
                state_ = CompanionState::IdleVisible;
            } else if (event.kind == CompanionEvent::Kind::UserClosedWidget) {
                clear_annotation_state();
                clear_quiet_hold();
                state_ = CompanionState::IdleHidden;
                Effect hide;
                hide.kind = EffectKind::HideWidget;
                effects.push_back(std::move(hide));
            }
            break;
    }

    return effects;
}

} // namespace realmheart::services::companion
