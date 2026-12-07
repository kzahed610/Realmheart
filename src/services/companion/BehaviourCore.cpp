#include "services/companion/BehaviourCore.hpp"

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

CompanionEvent simple(CompanionEvent::Kind kind) {
    CompanionEvent event;
    event.kind = kind;
    return event;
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

CompanionEvent CompanionEvent::prompt_submit_requested(std::string text) {
    CompanionEvent event = simple(Kind::PromptSubmitRequested);
    event.text = std::move(text);
    return event;
}

CompanionEvent CompanionEvent::reply_delta(std::string text) {
    CompanionEvent event = simple(Kind::ReplyDelta);
    event.text = std::move(text);
    return event;
}

CompanionEvent CompanionEvent::reply_completed(std::string text) {
    CompanionEvent event = simple(Kind::ReplyCompleted);
    event.text = std::move(text);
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

CompanionEvent CompanionEvent::telemetry_notice(std::string notice_id, std::string summary,
                                                bool should_surface) {
    CompanionEvent event = simple(Kind::TelemetryNotice);
    event.token = std::move(notice_id);
    event.text = std::move(summary);
    event.notice_source = NoticeSource::Telemetry;
    event.flag = should_surface; // surface-or-ignore verdict decided outside the widget
    return event;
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

CompanionEvent CompanionEvent::annotation_cancelled() { return simple(Kind::AnnotationCancelled); }

CompanionEvent CompanionEvent::timeout_fired(TimeoutKind kind) {
    CompanionEvent event = simple(Kind::TimeoutFired);
    event.timeout_kind = kind;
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

// --- BehaviourCore ------------------------------------------------------------

BehaviourCore::BehaviourCore(CompanionConfig config)
    : config_(std::move(config)), reflex_matcher_(config_.wake_phrase) {}

std::string BehaviourCore::next_turn_token() {
    return "turn-" + std::to_string(++turn_seq_);
}

bool BehaviourCore::is_no_reply(const std::string& text) const {
    return trim_copy(text) == config_.no_reply_token;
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

void BehaviourCore::exit_voice(std::vector<Effect>& effects, bool stop_speech) {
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
    for (const TimeoutKind kind : {TimeoutKind::SilenceAfterWake, TimeoutKind::FollowupSilence}) {
        Effect cancel;
        cancel.kind = EffectKind::CancelTimeout;
        cancel.timeout_kind = kind;
        effects.push_back(std::move(cancel));
    }
    voice_active_ = false;
    listen_had_speech_ = false;
}

void BehaviourCore::clear_quiet_hold() {
    quiet_phase_ = QuietPhase::None;
    quiet_turn_token_.clear();
    has_pending_nudge_ = false;
    pending_nudge_text_.clear();
}

void BehaviourCore::enter_listening(std::vector<Effect>& effects, bool show_widget) {
    state_ = CompanionState::Listening;
    voice_active_ = true;
    listen_had_speech_ = false;
    if (show_widget) {
        Effect show;
        show.kind = EffectKind::ShowWidget;
        effects.push_back(std::move(show));
    }
    Effect start;
    start.kind = EffectKind::StartListening;
    effects.push_back(std::move(start));
    Effect schedule;
    schedule.kind = EffectKind::ScheduleTimeout;
    schedule.timeout_kind = TimeoutKind::SilenceAfterWake;
    schedule.timeout_ms = config_.silence_after_wake_ms;
    effects.push_back(std::move(schedule));
}

void BehaviourCore::send_now(std::vector<Effect>& effects, const std::string& text) {
    Effect send;
    send.kind = EffectKind::SendPrompt;
    send.text = text;
    send.token = next_turn_token();
    send.attachments = pending_attachments_;
    pending_attachments_.clear();
    has_held_text_ = false;
    held_text_.clear();
    turn_outstanding_ = true;
    effects.push_back(std::move(send));
}

void BehaviourCore::handle_speech_final(std::vector<Effect>& effects, const std::string& text) {
    listen_had_speech_ = true;
    const ReflexAction reflex = reflex_matcher_.match(text);

    const auto cancel_silence_clocks = [this, &effects]() {
        for (const TimeoutKind kind : {TimeoutKind::SilenceAfterWake, TimeoutKind::FollowupSilence}) {
            Effect cancel;
            cancel.kind = EffectKind::CancelTimeout;
            cancel.timeout_kind = kind;
            effects.push_back(std::move(cancel));
        }
    };

    if (reflex == ReflexAction::Mute) {
        // Exact-word mute wins over annotation holds and any pending send (§7.3).
        annotation_active_ = false;
        has_held_text_ = false;
        held_text_.clear();
        exit_voice(effects, state_ == CompanionState::Speaking);
        Effect trace;
        trace.kind = EffectKind::QueueContextTrace;
        trace.text = ReflexMatcher::trace_line(ReflexAction::Mute);
        effects.push_back(std::move(trace));
        state_ = CompanionState::IdleVisible;
        return;
    }

    if (reflex == ReflexAction::NewSession) {
        annotation_active_ = false;
        has_held_text_ = false;
        held_text_.clear();
        new_session_reflex_pending_ = true;
        cancel_silence_clocks();
        if (state_ == CompanionState::Speaking) {
            Effect stop;
            stop.kind = EffectKind::StopTts;
            effects.push_back(std::move(stop));
            state_ = CompanionState::Listening;
            listen_had_speech_ = true;
        }
        Effect start_new;
        start_new.kind = EffectKind::StartNewSession;
        effects.push_back(std::move(start_new));
        Effect ack;
        ack.kind = EffectKind::SpeakCanned;
        ack.text = "new-session-ack";
        effects.push_back(std::move(ack));
        Effect trace;
        trace.kind = EffectKind::QueueContextTrace;
        trace.text = ReflexMatcher::trace_line(ReflexAction::NewSession);
        effects.push_back(std::move(trace));
        Effect schedule;
        schedule.kind = EffectKind::ScheduleTimeout;
        schedule.timeout_kind = TimeoutKind::FollowupSilence;
        schedule.timeout_ms = config_.followup_silence_ms;
        effects.push_back(std::move(schedule));
        return;
    }

    if (annotation_active_) {
        held_text_ = text;
        has_held_text_ = true;
        cancel_silence_clocks();
        Effect status;
        status.kind = EffectKind::SendHeldStatus;
        status.text = "Waiting for you to mark before thinking";
        effects.push_back(std::move(status));
        return;
    }

    cancel_silence_clocks();
    send_now(effects, text);
    state_ = CompanionState::Thinking;
}

void BehaviourCore::handle_reply_completed(std::vector<Effect>& effects, const std::string& text) {
    if (!turn_outstanding_) {
        return;
    }
    turn_outstanding_ = false;

    if (voice_active_) {
        state_ = CompanionState::Speaking;
        Effect speak;
        speak.kind = EffectKind::SpeakText;
        speak.text = text;
        effects.push_back(std::move(speak));
        return;
    }

    if (quiet_active_) {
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

    state_ = CompanionState::IdleVisible;
    Effect show;
    show.kind = EffectKind::ShowWidget;
    effects.push_back(std::move(show));
}

void BehaviourCore::handle_quiet_context(std::vector<Effect>& effects, bool active, QuietReason reason) {
    quiet_active_ = active;
    if (active) {
        quiet_reason_ = reason;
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
            Effect nudge;
            nudge.kind = EffectKind::PresentNudge;
            nudge.text = pending_nudge_text_;
            effects.push_back(std::move(nudge));
            Effect show;
            show.kind = EffectKind::ShowWidget;
            effects.push_back(std::move(show));
            clear_quiet_hold();
            state_ = CompanionState::Nudging;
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
        Effect hide;
        hide.kind = EffectKind::HideWidget;
        effects.push_back(std::move(hide));
        exit_voice(effects, state_ == CompanionState::Speaking);
        annotation_active_ = false;
        has_held_text_ = false;
        held_text_.clear();
        pending_attachments_.clear();
        turn_outstanding_ = false;
        clear_quiet_hold();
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

    if (event.kind == CompanionEvent::Kind::GatewayReachability) {
        Effect status;
        status.kind = EffectKind::SetGatewayStatus;
        status.gateway_reachable = event.flag;
        status.text = event.flag ? "gateway reachable" : "gateway unreachable";
        if (event.flag) {
            if (state_ == CompanionState::Dormant) {
                state_ = CompanionState::IdleHidden;
                effects.push_back(std::move(status));
                flush_queued_cards(effects);
            }
            return effects;
        }
        effects.push_back(std::move(status));
        if (state_ != CompanionState::Dormant) {
            exit_voice(effects, state_ == CompanionState::Speaking);
            annotation_active_ = false;
            has_held_text_ = false;
            held_text_.clear();
            pending_attachments_.clear();
            turn_outstanding_ = false;
            clear_quiet_hold();
            state_ = CompanionState::Dormant;
        }
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::QuietContextChanged) {
        handle_quiet_context(effects, event.flag, event.quiet_reason);
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::CompactionCountObserved) {
        if (event.count >= config_.compaction_renewal_threshold) {
            if (!renewal_recommended_) {
                renewal_recommended_ = true;
                Effect recommend;
                recommend.kind = EffectKind::RecommendSessionRenewal;
                recommend.text = std::to_string(event.count);
                effects.push_back(std::move(recommend));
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
        if (new_session_reflex_pending_) {
            new_session_reflex_pending_ = false;
            Effect canned;
            canned.kind = EffectKind::SpeakCanned;
            canned.text = event.flag ? "new-session-done" : "new-session-failed";
            effects.push_back(std::move(canned));
        }
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::TimeoutFired) {
        if (state_ == CompanionState::Listening && !listen_had_speech_) {
            // Wake/follow-up silence abort: no LLM call, no surface noise (§7.1).
            exit_voice(effects, false);
            state_ = CompanionState::IdleVisible;
        }
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::ProactiveNotice) {
        queue_or_present_card(effects, event.token, event.text, event.urgency);
        return effects;
    }

    if (event.kind == CompanionEvent::Kind::TelemetryNotice) {
        if (event.flag) {
            queue_or_present_card(effects, event.token, event.text, Urgency::Normal);
        }
        return effects;
    }

    // Annotation send gate (§5.2): accepted wherever a surface can be marking.
    if (event.kind == CompanionEvent::Kind::AnnotationMarkStarted ||
        event.kind == CompanionEvent::Kind::AnnotationCompleted ||
        event.kind == CompanionEvent::Kind::AnnotationCancelled) {
        const bool marking_state = state_ == CompanionState::IdleHidden ||
                                   state_ == CompanionState::IdleVisible ||
                                   state_ == CompanionState::Listening ||
                                   state_ == CompanionState::Thinking ||
                                   state_ == CompanionState::Speaking;
        if (!marking_state) {
            return effects;
        }
        if (event.kind == CompanionEvent::Kind::AnnotationMarkStarted) {
            annotation_active_ = true;
            return effects;
        }
        annotation_active_ = false;
        if (event.kind == CompanionEvent::Kind::AnnotationCompleted) {
            pending_attachments_.push_back(event.token);
        }
        if (has_held_text_ &&
            (state_ == CompanionState::Listening || state_ == CompanionState::IdleVisible)) {
            const std::string text = held_text_;
            if (state_ == CompanionState::Listening) {
                for (const TimeoutKind kind : {TimeoutKind::SilenceAfterWake, TimeoutKind::FollowupSilence}) {
                    Effect cancel;
                    cancel.kind = EffectKind::CancelTimeout;
                    cancel.timeout_kind = kind;
                    effects.push_back(std::move(cancel));
                }
            }
            send_now(effects, text);
            state_ = CompanionState::Thinking;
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
            }
            break;

        case CompanionState::IdleHidden:
            if (event.kind == CompanionEvent::Kind::UserOpenedWidget) {
                state_ = CompanionState::IdleVisible;
                Effect show;
                show.kind = EffectKind::ShowWidget;
                effects.push_back(std::move(show));
            } else if (event.kind == CompanionEvent::Kind::WakeWordDetected) {
                enter_listening(effects, true);
            } else if (event.kind == CompanionEvent::Kind::ReplyCompleted) {
                handle_reply_completed(effects, event.text);
            }
            break;

        case CompanionState::IdleVisible:
            if (event.kind == CompanionEvent::Kind::UserClosedWidget) {
                state_ = CompanionState::IdleHidden;
                Effect hide;
                hide.kind = EffectKind::HideWidget;
                effects.push_back(std::move(hide));
            } else if (event.kind == CompanionEvent::Kind::WakeWordDetected) {
                enter_listening(effects, false);
            } else if (event.kind == CompanionEvent::Kind::PromptSubmitRequested) {
                if (annotation_active_) {
                    held_text_ = event.text;
                    has_held_text_ = true;
                    Effect status;
                    status.kind = EffectKind::SendHeldStatus;
                    status.text = "Waiting for you to mark before thinking";
                    effects.push_back(std::move(status));
                } else {
                    send_now(effects, event.text);
                    state_ = CompanionState::Thinking;
                }
            } else if (event.kind == CompanionEvent::Kind::ReplyCompleted) {
                // Turn finished while the widget was reopened mid-flight.
                handle_reply_completed(effects, event.text);
            }
            break;

        case CompanionState::Listening:
            if (event.kind == CompanionEvent::Kind::SpeechInterim) {
                listen_had_speech_ = true;
                Effect subtitle;
                subtitle.kind = EffectKind::ShowSubtitle;
                subtitle.text = event.text;
                effects.push_back(std::move(subtitle));
            } else if (event.kind == CompanionEvent::Kind::SpeechFinal) {
                handle_speech_final(effects, event.text);
            } else if (event.kind == CompanionEvent::Kind::PromptSubmitRequested) {
                if (annotation_active_) {
                    held_text_ = event.text;
                    has_held_text_ = true;
                    Effect status;
                    status.kind = EffectKind::SendHeldStatus;
                    status.text = "Waiting for you to mark before thinking";
                    effects.push_back(std::move(status));
                } else {
                    for (const TimeoutKind kind : {TimeoutKind::SilenceAfterWake, TimeoutKind::FollowupSilence}) {
                        Effect cancel;
                        cancel.kind = EffectKind::CancelTimeout;
                        cancel.timeout_kind = kind;
                        effects.push_back(std::move(cancel));
                    }
                    send_now(effects, event.text);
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
                Effect delta;
                delta.kind = EffectKind::ReplyDelta;
                delta.text = event.text;
                effects.push_back(std::move(delta));
            } else if (event.kind == CompanionEvent::Kind::ReplyCompleted) {
                handle_reply_completed(effects, event.text);
            } else if (event.kind == CompanionEvent::Kind::UserClosedWidget) {
                voice_active_ = false;
                state_ = CompanionState::IdleHidden;
                Effect hide;
                hide.kind = EffectKind::HideWidget;
                effects.push_back(std::move(hide));
            }
            // SpeechFinal/WakeWord mid-think: ignored; the voice pipeline is
            // sequential (listen resumes after speaking, §7.1).
            break;

        case CompanionState::Speaking:
            if (event.kind == CompanionEvent::Kind::SpeechFinal) {
                const ReflexAction reflex = reflex_matcher_.match(event.text);
                if (reflex == ReflexAction::Mute || reflex == ReflexAction::NewSession) {
                    handle_speech_final(effects, event.text);
                }
                // Non-reflex finals during playback are ignored: the mic is
                // gated by the voice service while TTS plays (§7.3 own-speech rule).
            } else if (event.kind == CompanionEvent::Kind::TtsPlaybackFinished) {
                if (voice_active_) {
                    state_ = CompanionState::Listening;
                    listen_had_speech_ = false;
                    Effect start;
                    start.kind = EffectKind::StartListening;
                    effects.push_back(std::move(start));
                    Effect schedule;
                    schedule.kind = EffectKind::ScheduleTimeout;
                    schedule.timeout_kind = TimeoutKind::FollowupSilence;
                    schedule.timeout_ms = config_.followup_silence_ms;
                    effects.push_back(std::move(schedule));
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
                if (quiet_phase_ == QuietPhase::AwaitingHiddenReply) {
                    if (is_no_reply(event.text)) {
                        quiet_phase_ = QuietPhase::AwaitingQuietExit;
                        quiet_turn_token_.clear();
                    } else if (quiet_active_) {
                        pending_nudge_text_ = event.text;
                        has_pending_nudge_ = true;
                        quiet_phase_ = QuietPhase::AwaitingQuietExit;
                        quiet_turn_token_.clear();
                    } else {
                        Effect show;
                        show.kind = EffectKind::ShowWidget;
                        effects.push_back(std::move(show));
                        clear_quiet_hold();
                        state_ = CompanionState::IdleVisible;
                        flush_queued_cards(effects);
                    }
                } else if (quiet_phase_ == QuietPhase::AwaitingNudgeReply) {
                    if (quiet_active_) {
                        if (!is_no_reply(event.text)) {
                            pending_nudge_text_ = event.text;
                            has_pending_nudge_ = true;
                        }
                        quiet_phase_ = QuietPhase::AwaitingQuietExit;
                        quiet_turn_token_.clear();
                    } else if (is_no_reply(event.text)) {
                        clear_quiet_hold();
                        state_ = CompanionState::IdleVisible;
                        Effect show;
                        show.kind = EffectKind::ShowWidget;
                        effects.push_back(std::move(show));
                        flush_queued_cards(effects);
                    } else {
                        Effect nudge;
                        nudge.kind = EffectKind::PresentNudge;
                        nudge.text = event.text;
                        effects.push_back(std::move(nudge));
                        Effect show;
                        show.kind = EffectKind::ShowWidget;
                        effects.push_back(std::move(show));
                        clear_quiet_hold();
                        state_ = CompanionState::Nudging;
                        flush_queued_cards(effects);
                    }
                }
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
                clear_quiet_hold();
                state_ = CompanionState::IdleVisible;
                flush_queued_cards(effects);
            }
            // WakeWordDetected while quiet-held: ignored (quiet suppresses).
            break;

        case CompanionState::Nudging:
            if (event.kind == CompanionEvent::Kind::UserOpenedWidget) {
                clear_quiet_hold();
                state_ = CompanionState::IdleVisible;
            } else if (event.kind == CompanionEvent::Kind::UserClosedWidget) {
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
