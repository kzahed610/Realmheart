#include "services/companion/BehaviourCore.hpp"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using realmheart::services::companion::BehaviourCore;
using realmheart::services::companion::CompanionEvent;
using realmheart::services::companion::CompanionState;
using realmheart::services::companion::Effect;
using realmheart::services::companion::EffectKind;
using realmheart::services::companion::NoticeSource;
using realmheart::services::companion::QuietReason;
using realmheart::services::companion::ReflexAction;
using realmheart::services::companion::ReflexMatcher;
using realmheart::services::companion::TimeoutKind;
using realmheart::services::companion::Urgency;

int g_checks = 0;

void require(bool condition, const std::string& message) {
    ++g_checks;
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

const Effect* find_kind(const std::vector<Effect>& effects, EffectKind kind) {
    for (const Effect& effect : effects) {
        if (effect.kind == kind) {
            return &effect;
        }
    }
    return nullptr;
}

int count_kind(const std::vector<Effect>& effects, EffectKind kind) {
    int count = 0;
    for (const Effect& effect : effects) {
        if (effect.kind == kind) {
            ++count;
        }
    }
    return count;
}

bool has(const std::vector<Effect>& effects, EffectKind kind) {
    return find_kind(effects, kind) != nullptr;
}

void require_state(const BehaviourCore& core, CompanionState expected, const std::string& where) {
    require(core.state() == expected, where + ": unexpected companion state");
}

std::string token_of(const std::vector<Effect>& effects, EffectKind kind) {
    const Effect* effect = find_kind(effects, kind);
    return effect != nullptr ? effect->token : std::string{};
}

std::uint64_t generation_of(const std::vector<Effect>& effects, TimeoutKind kind) {
    for (const Effect& effect : effects) {
        if (effect.kind == EffectKind::ScheduleTimeout && effect.timeout_kind == kind) {
            return effect.generation;
        }
    }
    return 0;
}

// --- Drivers -------------------------------------------------------------------

BehaviourCore landed() {
    BehaviourCore core;
    core.handle(CompanionEvent::component_enabled());
    core.handle(CompanionEvent::gateway_reachability(true));
    return core;
}

BehaviourCore visible_core() {
    BehaviourCore core = landed();
    core.handle(CompanionEvent::user_opened_widget());
    return core;
}

BehaviourCore listening_core() {
    BehaviourCore core = landed();
    core.handle(CompanionEvent::wake_word_detected());
    return core;
}

BehaviourCore thinking_core(std::string* token_out = nullptr) {
    BehaviourCore core = visible_core();
    const auto effects = core.handle(CompanionEvent::prompt_submit_requested("hello there"));
    if (token_out != nullptr) {
        *token_out = token_of(effects, EffectKind::SendPrompt);
    }
    return core;
}

BehaviourCore speaking_core() {
    BehaviourCore core = listening_core();
    const auto effects = core.handle(CompanionEvent::speech_final("hello there"));
    const std::string token = token_of(effects, EffectKind::SendPrompt);
    core.handle(CompanionEvent::reply_completed("an answer", token));
    return core;
}

// Drives a fresh core into QuietHeld/AwaitingHiddenReply and returns the
// hidden turn token core-side (captured from the SendHiddenTurn effect).
std::string quiet_held_core(BehaviourCore& core, std::string* normal_token_out = nullptr) {
    core = visible_core();
    const auto submitted = core.handle(CompanionEvent::prompt_submit_requested("hello there"));
    const std::string normal_token = token_of(submitted, EffectKind::SendPrompt);
    if (normal_token_out != nullptr) {
        *normal_token_out = normal_token;
    }
    core.handle(CompanionEvent::quiet_context_changed(true, QuietReason::Fullscreen));
    const auto effects = core.handle(CompanionEvent::reply_completed("the withheld reply", normal_token));
    const Effect* hidden = find_kind(effects, EffectKind::SendHiddenTurn);
    require(hidden != nullptr, "quiet setup: hidden turn must be sent");
    return hidden->token;
}

// --- Tests ---------------------------------------------------------------------

void test_enable_gateway_lifecycle() {
    BehaviourCore core;
    require_state(core, CompanionState::Disabled, "initial state");
    core.handle(CompanionEvent::user_opened_widget());
    require_state(core, CompanionState::Disabled, "widget open ignored while disabled");
    core.handle(CompanionEvent::component_enabled());
    require_state(core, CompanionState::Dormant, "enabled starts dormant");
    core.handle(CompanionEvent::gateway_reachability(false));
    require_state(core, CompanionState::Dormant, "gateway down keeps dormant");
    const auto effects = core.handle(CompanionEvent::gateway_reachability(true));
    require_state(core, CompanionState::IdleHidden, "gateway up lands idle-hidden");
    require(has(effects, EffectKind::SetGatewayStatus), "gateway-up status effect");

    // Gateway loss mid-flight drops back to Dormant (§8 degraded mode).
    BehaviourCore busy = thinking_core();
    const auto drop = busy.handle(CompanionEvent::gateway_reachability(false));
    require_state(busy, CompanionState::Dormant, "gateway loss during thinking");
    require(has(drop, EffectKind::SetGatewayStatus), "gateway-down status effect");
    busy.handle(CompanionEvent::gateway_reachability(true));
    require_state(busy, CompanionState::IdleHidden, "gateway return lands idle-hidden");

    // Opening while dormant shows plain status only (§3.1/§8).
    BehaviourCore dormant;
    dormant.handle(CompanionEvent::component_enabled());
    const auto opened = dormant.handle(CompanionEvent::user_opened_widget());
    require_state(dormant, CompanionState::Dormant, "open in dormant stays dormant");
    require(has(opened, EffectKind::ShowWidget), "dormant open shows status widget");
    require(has(opened, EffectKind::SetGatewayStatus), "dormant open states unreachable plainly");

    // H-02 regressions: gateway loss hides a revealed widget, dormant
    // is closable, post-flap close resyncs, and a mid-turn failure after
    // the flap routes to ReplyFailed (prompt restored, not dropped).
    {
        std::string token;
        BehaviourCore flap = thinking_core(&token);
        const auto loss = flap.handle(CompanionEvent::gateway_reachability(false));
        require(has(loss, EffectKind::HideWidget), "gateway loss hides revealed widget");
        const auto settled = flap.handle(CompanionEvent::reply_completed(
            "gateway unreachable", token, /*failed=*/true));
        const Effect* failure = find_kind(settled, EffectKind::ReplyFailed);
        require(failure != nullptr, "mid-turn failure after flap emits ReplyFailed");
        require(failure != nullptr && failure->user_text == "hello there",
                "ReplyFailed carries the sent prompt for entry restore");
        require_state(flap, CompanionState::Dormant, "failure settle stays dormant");
        const auto closed = flap.handle(CompanionEvent::user_closed_widget());
        require(has(closed, EffectKind::HideWidget), "dormant-opened widget is closable");
        flap.handle(CompanionEvent::gateway_reachability(true));
        require_state(flap, CompanionState::IdleHidden, "flap return lands idle-hidden");
        const auto resync = flap.handle(CompanionEvent::user_closed_widget());
        require(has(resync, EffectKind::HideWidget),
                "post-flap close in IdleHidden resyncs surface");
    }

    // N-14 fast flap: gateway returns BEFORE the bridge's synthetic
    // failure lands — the retained token must fail-route at the
    // return transition (prompt restored), and the late synthetic
    // completion must not double-fail.
    {
        std::string token;
        BehaviourCore flap = thinking_core(&token);
        flap.handle(CompanionEvent::gateway_reachability(false));
        const auto back = flap.handle(CompanionEvent::gateway_reachability(true));
        require_state(flap, CompanionState::IdleHidden, "fast flap return lands idle-hidden");
        const Effect* failure = find_kind(back, EffectKind::ReplyFailed);
        require(failure != nullptr, "fast flap fail-routes retained token at return");
        require(failure != nullptr && failure->user_text == "hello there",
                "fast flap ReplyFailed carries the sent prompt");
        require(has(back, EffectKind::QueueContextTrace),
                "fast flap queues the H4 continuity trace");
        const auto late = flap.handle(CompanionEvent::reply_completed(
            "gateway unreachable", token, /*failed=*/true));
        require(find_kind(late, EffectKind::ReplyFailed) == nullptr,
                "late synthetic failure does not double-fail");
    }
}

void test_open_close_and_text_turn() {
    BehaviourCore core = landed();
    auto effects = core.handle(CompanionEvent::user_opened_widget());
    require_state(core, CompanionState::IdleVisible, "open");
    require(has(effects, EffectKind::ShowWidget), "open shows widget");

    effects = core.handle(CompanionEvent::prompt_submit_requested("hello there"));
    require_state(core, CompanionState::Thinking, "submit enters thinking");
    const Effect* send = find_kind(effects, EffectKind::SendPrompt);
    require(send != nullptr && send->text == "hello there", "send prompt effect carries text");
    require(send != nullptr && send->token == "turn-1", "first turn token is turn-1");
    require(send != nullptr && send->attachments.empty(), "no attachments on plain submit");
    const std::string turn_token = send != nullptr ? send->token : std::string{};

    effects = core.handle(CompanionEvent::reply_delta("an ", turn_token));
    require_state(core, CompanionState::Thinking, "delta keeps thinking");
    require(has(effects, EffectKind::ReplyDelta), "delta passthrough effect");

    effects = core.handle(CompanionEvent::reply_completed("an answer", turn_token));
    require_state(core, CompanionState::IdleVisible, "reply completes to visible");
    require(has(effects, EffectKind::ShowWidget), "reply auto-open effect");

    effects = core.handle(CompanionEvent::user_closed_widget());
    require_state(core, CompanionState::IdleHidden, "close hides");
    require(has(effects, EffectKind::HideWidget), "close hide effect");
}

void test_reply_arrives_while_widget_closed() {
    std::string token;
    BehaviourCore core = thinking_core(&token);
    core.handle(CompanionEvent::user_closed_widget());
    require_state(core, CompanionState::IdleHidden, "closed mid-think");
    const auto effects = core.handle(CompanionEvent::reply_completed("late answer", token));
    require_state(core, CompanionState::IdleVisible, "background reply auto-opens (§3.2)");
    const Effect* show = find_kind(effects, EffectKind::ShowWidget);
    require(show != nullptr, "background reply shows widget");
    require(show != nullptr && show->user_initiated,
            "typed reply surfacing is user-initiated (pause-exempt)");
    require(!has(effects, EffectKind::SpeakText), "typed reply is never spoken");
}

// A voice-origin turn whose widget was closed mid-thinking still SPEAKS
// its reply on completion (origin routes surfacing, not the closed
// surface's exited voice flag): ShowWidget first, then SpeakText.
void test_voice_reply_speaks_after_widget_closed() {
    BehaviourCore core = listening_core();
    auto effects = core.handle(CompanionEvent::speech_final("what time is it"));
    const std::string token = token_of(effects, EffectKind::SendPrompt);
    require(!token.empty(), "voice turn sent");
    require_state(core, CompanionState::Thinking, "voice turn thinking");

    core.handle(CompanionEvent::user_closed_widget());
    require_state(core, CompanionState::IdleHidden, "voice turn closed mid-think");
    require(!core.voice_active(), "close exits voice (turn itself is kept)");

    effects = core.handle(CompanionEvent::reply_completed("it is noon", token));
    require_state(core, CompanionState::Speaking, "voice-origin reply speaks after close");
    const Effect* show = find_kind(effects, EffectKind::ShowWidget);
    const Effect* speak = find_kind(effects, EffectKind::SpeakText);
    require(show != nullptr && show->user_initiated,
            "voice reply surfacing is user-initiated (pause-exempt)");
    require(speak != nullptr && speak->text == "it is noon", "voice reply spoken text");
    require(speak != nullptr && speak->from_voice,
            "voice-origin SpeakText is stamped from_voice");
    require(!effects.empty() && effects.front().kind == EffectKind::ShowWidget &&
                effects.size() > 1 && effects[1].kind == EffectKind::SpeakText,
            "show precedes speak so the surface is up before audio starts");
}

// Typed-origin replies surface via Standard even while a live epoch is
// active (owner 2026-12-28): the completion's SpeakText is stamped
// from_voice=false so the widget never injects it into the live model.
void test_typed_reply_during_live_epoch_stamps_standard() {
    BehaviourCore core = landed();
    core.handle(CompanionEvent::live_session_started());
    require(core.live_active() && core.voice_active(), "typed-during-live: epoch flags set");
    auto effects = core.handle(CompanionEvent::prompt_submit_requested("typed question"));
    const std::string token = token_of(effects, EffectKind::SendPrompt);
    require(!token.empty(), "typed turn during live epoch is sent (HOME lane)");
    require(core.live_active(), "typed submit does not end the epoch by itself");

    effects = core.handle(CompanionEvent::reply_completed("a written answer", token));
    const Effect* speak = find_kind(effects, EffectKind::SpeakText);
    require(speak != nullptr && speak->text == "a written answer",
            "typed reply during live still speaks (Standard takeover)");
    require(speak != nullptr && !speak->from_voice,
            "typed-origin SpeakText stamped from_voice=false");
}

// Live epoch lifecycle (Phase 3a): start from hidden enters Listening with
// live+voice flags and no silence clock; mute/close funnel through
// exit_voice's StopLiveSession; spontaneous end resyncs to IdleHidden;
// non-reflex utterances never become core prompts while live.
void test_live_session_lifecycle() {
    BehaviourCore core = landed();
    require_state(core, CompanionState::IdleHidden, "live: precondition hidden");
    auto effects = core.handle(CompanionEvent::live_session_started());
    require_state(core, CompanionState::Listening, "live start enters listening");
    require(core.live_active() && core.voice_active(), "live start sets live+voice flags");
    const Effect* show = find_kind(effects, EffectKind::ShowWidget);
    require(show != nullptr && show->user_initiated, "live start from hidden shows (user-initiated)");
    require(has(effects, EffectKind::StartListening), "live start starts listening");
    require(!has(effects, EffectKind::ScheduleTimeout), "live start arms no silence clock");

    effects = core.handle(CompanionEvent::live_session_started());
    require(effects.empty() && core.live_active(), "double live start is idempotent");

    effects = core.handle(CompanionEvent::speech_final("what is the weather"));
    require_state(core, CompanionState::Listening, "non-reflex live utterance ignored by core");
    require(!has(effects, EffectKind::SendPrompt), "live utterance never becomes a core prompt");

    effects = core.handle(CompanionEvent::speech_final("mute"));
    require_state(core, CompanionState::IdleVisible, "mute during live lands visible");
    require(!core.live_active() && !core.voice_active(), "mute clears live+voice");
    require(has(effects, EffectKind::StopLiveSession), "mute stops the live session");
    require(has(effects, EffectKind::StopListening), "mute stops listening");

    BehaviourCore closer = landed();
    closer.handle(CompanionEvent::live_session_started());
    effects = closer.handle(CompanionEvent::user_closed_widget());
    require_state(closer, CompanionState::IdleHidden, "close during live hides");
    require(!closer.live_active(), "close clears live");
    require(has(effects, EffectKind::StopLiveSession), "close stops the live session");

    BehaviourCore spontaneous = landed();
    spontaneous.handle(CompanionEvent::live_session_started());
    effects = spontaneous.handle(CompanionEvent::live_session_ended());
    require_state(spontaneous, CompanionState::IdleHidden, "spontaneous end resyncs hidden");
    require(!spontaneous.live_active() && !spontaneous.voice_active(),
            "spontaneous end clears flags");
    require(effects.empty(), "spontaneous end emits no effects");

    BehaviourCore disabled;
    effects = disabled.handle(CompanionEvent::live_session_started());
    require(effects.empty() && !disabled.live_active(), "live start while disabled is a no-op");

    // Stray Standard-mode silence clock must never kill a live epoch.
    BehaviourCore timed = landed();
    timed.handle(CompanionEvent::live_session_started());
    effects = timed.handle(CompanionEvent::timeout_fired(TimeoutKind::FollowupSilence, 1));
    require_state(timed, CompanionState::Listening, "timeout during live is ignored");
    require(timed.live_active(), "timeout during live keeps epoch");

    // UI new-session during live stops live only — never rotates HOME.
    effects = timed.handle(CompanionEvent::user_requested_new_session());
    require(has(effects, EffectKind::StopLiveSession), "new-session during live stops live");
    require(!has(effects, EffectKind::StartNewSession), "new-session during live never touches HOME");
    require(!timed.live_active() && !timed.voice_active(), "new-session during live clears flags");
}

// A text submit while IdleHidden must never be silently dropped: the
// entry is only typable while shown, so a submit implies the surface
// is (or should become) visible. Regression test for the live
// marked-capture loss (2026-12-09).
void test_hidden_submit_is_implicit_open() {
    {
        BehaviourCore core = visible_core();
        core.handle(CompanionEvent::user_closed_widget());
        require_state(core, CompanionState::IdleHidden, "hidden submit: precondition hidden");
        const auto effects = core.handle(CompanionEvent::prompt_submit_requested("hello from hidden"));
        require(has(effects, EffectKind::ShowWidget), "hidden submit: shows widget");
        require(find_kind(effects, EffectKind::SendPrompt) != nullptr, "hidden submit: sends prompt");
        require_state(core, CompanionState::Thinking, "hidden submit: thinking after send");
    }
    {
        BehaviourCore core = visible_core();
        core.handle(CompanionEvent::user_closed_widget());
        auto started = CompanionEvent::annotation_mark_started();
        started.generation = 3;
        core.handle(started);
        auto batch = CompanionEvent::annotation_completed_batch({"/tmp/crop.png"});
        batch.generation = 3;
        core.handle(batch);
        const auto effects = core.handle(CompanionEvent::prompt_submit_requested("what is this"));
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.size() == 1 &&
                    send->attachments[0] == "/tmp/crop.png",
                "hidden marked submit: attachment rides the send");
        require_state(core, CompanionState::Thinking, "hidden marked submit: thinking");
    }
    {
        BehaviourCore core = visible_core();
        core.handle(CompanionEvent::user_closed_widget());
        auto started = CompanionEvent::annotation_mark_started();
        started.generation = 5;
        core.handle(started);
        const auto effects = core.handle(CompanionEvent::prompt_submit_requested("hold on"));
        require(has(effects, EffectKind::SendHeldStatus), "hidden active-mark submit: held status");
        require_state(core, CompanionState::IdleVisible, "hidden active-mark submit: visible held");
    }
    // Pending-strip removal: explicit user drop of one attachment id.
    {
        BehaviourCore core = visible_core();
        auto started = CompanionEvent::annotation_mark_started();
        started.generation = 9;
        core.handle(started);
        auto batch = CompanionEvent::annotation_completed_batch({"/tmp/keep.png", "/tmp/drop.png"});
        batch.generation = 9;
        core.handle(batch);
        core.handle(CompanionEvent::annotation_attachment_removed("/tmp/drop.png"));
        const auto effects = core.handle(CompanionEvent::prompt_submit_requested("after removal"));
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.size() == 1 &&
                    send->attachments[0] == "/tmp/keep.png",
                "attachment removal: dropped id no longer rides the send");
        require_state(core, CompanionState::Thinking, "attachment removal: thinking after send");
    }
}

void test_quiet_handshake_no_reply_then_exit_nudge() {
    BehaviourCore core;
    const std::string hidden_token = quiet_held_core(core);
    require_state(core, CompanionState::QuietHeld, "quiet reply held");
    require(!hidden_token.empty(), "hidden turn token captured");

    // Round 1: model stays silent.
    auto effects = core.handle(CompanionEvent::reply_completed("NO_REPLY", hidden_token));
    require_state(core, CompanionState::QuietHeld, "NO_REPLY keeps held");
    require(!has(effects, EffectKind::ShowWidget), "NO_REPLY shows nothing");

    // Quiet exit: second hidden turn asks for the nudge.
    effects = core.handle(CompanionEvent::quiet_context_changed(false, QuietReason::None));
    require_state(core, CompanionState::QuietHeld, "still held during nudge generation");
    const Effect* round2 = find_kind(effects, EffectKind::SendHiddenTurn);
    require(round2 != nullptr, "quiet exit sends round-2 hidden turn");
    require(round2 != nullptr && round2->token != hidden_token, "round-2 has its own token");
    const std::string round2_token = round2 != nullptr ? round2->token : std::string{};

    effects = core.handle(CompanionEvent::reply_completed("the nudge text", round2_token));
    require_state(core, CompanionState::Nudging, "nudge surfaces");
    require(has(effects, EffectKind::ShowWidget), "nudge auto-opens");
    const Effect* nudge = find_kind(effects, EffectKind::PresentNudge);
    require(nudge != nullptr && nudge->text == "the nudge text", "nudge text presented");

    core.handle(CompanionEvent::user_opened_widget());
    require_state(core, CompanionState::IdleVisible, "opening nudging widget acknowledges");
}

void test_quiet_handshake_urgent_round1_surfaces_on_exit() {
    BehaviourCore core;
    const std::string hidden_token = quiet_held_core(core);
    auto effects = core.handle(CompanionEvent::reply_completed("urgent: look now", hidden_token));
    require_state(core, CompanionState::QuietHeld, "urgent nudge still held while quiet");
    require(!has(effects, EffectKind::PresentNudge), "urgent nudge not surfaced while quiet");

    effects = core.handle(CompanionEvent::quiet_context_changed(false, QuietReason::None));
    require_state(core, CompanionState::Nudging, "stored nudge surfaces on quiet exit");
    require(count_kind(effects, EffectKind::SendHiddenTurn) == 0,
            "stored nudge needs no second hidden turn");
    const Effect* nudge = find_kind(effects, EffectKind::PresentNudge);
    require(nudge != nullptr && nudge->text == "urgent: look now", "stored nudge text presented");
}

void test_quiet_cancellation_race() {
    BehaviourCore core;
    const std::string hidden_token = quiet_held_core(core);
    const auto effects = core.handle(CompanionEvent::user_opened_widget());
    require_state(core, CompanionState::IdleVisible, "open during hidden generation resolves held");
    const Effect* cancel = find_kind(effects, EffectKind::CancelPrompt);
    const Effect* remove = find_kind(effects, EffectKind::DeleteTurn);
    require(cancel != nullptr && cancel->token == hidden_token, "race cancels the hidden generation");
    require(remove != nullptr && remove->token == hidden_token, "race deletes the hidden turn data");
    require(cancel != nullptr && remove != nullptr &&
                &effects.front() != &effects.back(),
            "race emits effects");

    // After NO_REPLY there is no generation in flight: opening just acknowledges.
    BehaviourCore calm;
    const std::string calm_token = quiet_held_core(calm);
    calm.handle(CompanionEvent::reply_completed("NO_REPLY", calm_token));
    const auto calm_effects = calm.handle(CompanionEvent::user_opened_widget());
    require_state(calm, CompanionState::IdleVisible, "open after NO_REPLY");
    require(!has(calm_effects, EffectKind::CancelPrompt), "no generation to cancel after NO_REPLY");
}

void test_no_reply_token_matching() {
    // Normalized matching (internal audit audit finding): padding, case, and one
    // trailing punctuation mark do not turn NO_REPLY into nudge text.
    BehaviourCore core;
    const std::string hidden_token = quiet_held_core(core);
    core.handle(CompanionEvent::reply_completed("  NO_REPLY.  ", hidden_token));
    require_state(core, CompanionState::QuietHeld, "padded punctuated NO_REPLY counts as NO_REPLY");
    // Quiet exit now asks round 2; a lowercase token there also stays silent.
    auto effects = core.handle(CompanionEvent::quiet_context_changed(false, QuietReason::None));
    const Effect* round2 = find_kind(effects, EffectKind::SendHiddenTurn);
    require(round2 != nullptr, "round-2 hidden turn sent on quiet exit");
    const std::string round2_token = round2 != nullptr ? round2->token : std::string{};
    effects = core.handle(CompanionEvent::reply_completed("no_reply", round2_token));
    require_state(core, CompanionState::IdleVisible, "lowercase no_reply in round 2 surfaces held result quietly");
    require(!has(effects, EffectKind::PresentNudge), "token text is never presented as a nudge");
}

void test_voice_happy_path_and_mute() {
    BehaviourCore core = landed();
    auto effects = core.handle(CompanionEvent::wake_word_detected());
    require_state(core, CompanionState::Listening, "wake enters listening");
    require(core.voice_active(), "voice flag set on wake");
    require(has(effects, EffectKind::ShowWidget), "wake shows widget");
    require(has(effects, EffectKind::StartListening), "wake starts listening");
    const Effect* wake_timer = find_kind(effects, EffectKind::ScheduleTimeout);
    require(wake_timer != nullptr && wake_timer->timeout_kind == TimeoutKind::SilenceAfterWake,
            "wake schedules silence-after-wake timeout");
    require(wake_timer != nullptr && wake_timer->timeout_ms == 10000, "silence-after-wake default 10s");
    require(wake_timer != nullptr && wake_timer->generation == 1, "first arming is generation 1");

    effects = core.handle(CompanionEvent::speech_interim("hel"));
    require_state(core, CompanionState::Listening, "interim keeps listening");
    require(has(effects, EffectKind::ShowSubtitle), "interim subtitle effect");

    effects = core.handle(CompanionEvent::speech_final("hello there"));
    require_state(core, CompanionState::Thinking, "final transcript submits");
    require(has(effects, EffectKind::SendPrompt), "voice final sends prompt");
    const std::string voice_token = token_of(effects, EffectKind::SendPrompt);

    effects = core.handle(CompanionEvent::reply_completed("an answer", voice_token));
    require_state(core, CompanionState::Speaking, "voice reply speaks");
    const Effect* speak = find_kind(effects, EffectKind::SpeakText);
    require(speak != nullptr && speak->text == "an answer", "speak-text carries reply");

    effects = core.handle(CompanionEvent::tts_playback_finished());
    require_state(core, CompanionState::Listening, "playback end returns to follow-up listening");
    require(has(effects, EffectKind::ScheduleTimeout), "follow-up silence timeout scheduled");

    effects = core.handle(CompanionEvent::speech_final("mute"));
    require_state(core, CompanionState::IdleVisible, "exact mute exits voice to visible");
    require(!core.voice_active(), "voice flag cleared by mute");
    require(has(effects, EffectKind::StopListening), "mute stops listening");
    const Effect* trace = find_kind(effects, EffectKind::QueueContextTrace);
    require(trace != nullptr && trace->text.find("mute") != std::string::npos,
            "mute leaves a context trace");
}

void test_silence_aborts() {
    // Post-wake silence: firing the current generation aborts silently.
    {
        BehaviourCore core = landed();
        const auto wake = core.handle(CompanionEvent::wake_word_detected());
        const std::uint64_t gen = generation_of(wake, TimeoutKind::SilenceAfterWake);
        require(gen != 0, "wake arms a generation");
        const auto effects = core.handle(CompanionEvent::timeout_fired(TimeoutKind::SilenceAfterWake, gen));
        require_state(core, CompanionState::IdleVisible, "post-wake silence aborts voice");
        require(!core.voice_active(), "silence abort clears voice");
        require(has(effects, EffectKind::StopListening), "silence abort stops listening");
        require(!has(effects, EffectKind::SendPrompt), "silence abort makes no LLM call");
    }

    // Follow-up silence after playback aborts the same way.
    {
        BehaviourCore core = speaking_core();
        const auto done = core.handle(CompanionEvent::tts_playback_finished());
        require_state(core, CompanionState::Listening, "follow-up listening after playback");
        const std::uint64_t gen = generation_of(done, TimeoutKind::FollowupSilence);
        core.handle(CompanionEvent::timeout_fired(TimeoutKind::FollowupSilence, gen));
        require_state(core, CompanionState::IdleVisible, "follow-up silence exits voice");
        require(!core.voice_active(), "follow-up silence clears voice");
    }

    // Interim activity re-arms (trailing silence): the stale generation is
    // dropped, the re-armed generation aborts after walk-away silence.
    {
        BehaviourCore core = landed();
        const auto wake = core.handle(CompanionEvent::wake_word_detected());
        const std::uint64_t stale_gen = generation_of(wake, TimeoutKind::SilenceAfterWake);
        const auto interim = core.handle(CompanionEvent::speech_interim("starting to talk"));
        const std::uint64_t live_gen = generation_of(interim, TimeoutKind::SilenceAfterWake);
        require(live_gen != 0 && live_gen != stale_gen, "interim re-arms a fresh generation");
        core.handle(CompanionEvent::timeout_fired(TimeoutKind::SilenceAfterWake, stale_gen));
        require_state(core, CompanionState::Listening, "stale timeout generation dropped");
        core.handle(CompanionEvent::timeout_fired(TimeoutKind::SilenceAfterWake, live_gen));
        require_state(core, CompanionState::IdleVisible, "trailing silence after interim aborts");
    }

    // New-session reflex enters follow-up listening with a live abort path.
    {
        BehaviourCore core = listening_core();
        const auto effects = core.handle(CompanionEvent::speech_final("make a new session"));
        const std::uint64_t gen = generation_of(effects, TimeoutKind::FollowupSilence);
        require(gen != 0, "reflex arms follow-up silence");
        core.handle(CompanionEvent::timeout_fired(TimeoutKind::FollowupSilence, gen));
        require_state(core, CompanionState::IdleVisible, "post-reflex silence exits voice");
        require(!core.voice_active(), "post-reflex silence clears voice");
    }
}

void test_mute_exactness_during_speaking() {
    BehaviourCore core = speaking_core();
    auto effects = core.handle(CompanionEvent::speech_final("please mute the stream"));
    require_state(core, CompanionState::Speaking, "sentence containing mute never triggers");
    require(!has(effects, EffectKind::StopTts), "sentence mute does not stop TTS");

    effects = core.handle(CompanionEvent::speech_final("mute"));
    require_state(core, CompanionState::IdleVisible, "bare mute during playback exits voice");
    require(has(effects, EffectKind::StopTts), "bare mute stops TTS now");
    require(!core.voice_active(), "bare mute clears voice");

    // In Listening, a sentence with "mute" is an ordinary prompt, not a reflex.
    BehaviourCore listener = listening_core();
    effects = listener.handle(CompanionEvent::speech_final("mute the game audio please"));
    require_state(listener, CompanionState::Thinking, "sentence mute in listening is a prompt");
    require(has(effects, EffectKind::SendPrompt), "sentence mute sends as prompt");
}

void test_reflex_matcher_units() {
    const ReflexMatcher matcher;
    require(matcher.match("mute") == ReflexAction::Mute, "bare mute matches");
    require(matcher.match("  Mute. ") == ReflexAction::Mute, "case/punctuation-insensitive bare mute");
    require(matcher.match("mute please") == ReflexAction::None, "mute please does not match");
    require(matcher.match("unmute") == ReflexAction::None, "unmute does not match");
    require(matcher.match("please mute") == ReflexAction::None, "please mute does not match");
    require(matcher.match("") == ReflexAction::None, "empty transcript no match");
    require(matcher.match("hey hermes make a new session") == ReflexAction::NewSession,
            "wake-prefixed new session matches");
    require(matcher.match("Hey Hermes, start a new chat") == ReflexAction::NewSession,
            "wake+comma new chat matches");
    require(matcher.match("make a new session") == ReflexAction::NewSession, "bare new session matches");
    require(matcher.match("new session") == ReflexAction::NewSession, "short new session matches");
    require(matcher.match("create new session") == ReflexAction::NewSession,
            "article-less create new session matches");
    require(matcher.match("open a new session") == ReflexAction::NewSession,
            "open a new session matches");
    require(matcher.match("make a new session please") == ReflexAction::None,
            "new-session sentence with extra words does not match");
    require(matcher.match("explain the new session feature") == ReflexAction::None,
            "mentioning new session does not match");
    require(matcher.match("hey hermesmake a new session") == ReflexAction::None,
            "concatenated wake prefix does not match (word boundary required)");
    require(matcher.match("hey hermesnew session") == ReflexAction::None,
            "concatenated short form does not match");
    require(matcher.match("wait") == ReflexAction::Wait, "bare wait matches");
    require(matcher.match("Hey Hermes, wait") == ReflexAction::Wait,
            "wake-prefixed wait matches");
    require(matcher.match("wait a moment") == ReflexAction::None,
            "wait sentence does not match");

    // Configurable phrases replace (not extend) the defaults.
    const ReflexMatcher custom("hey assistant", {"shush", "hold on", "fresh start"});
    require(custom.match("shush") == ReflexAction::Mute, "custom mute phrase matches");
    require(custom.match("hey assistant, shush") == ReflexAction::Mute,
            "wake-prefixed custom mute matches");
    require(custom.match("hold on") == ReflexAction::Wait, "custom wait phrase matches");
    require(custom.match("fresh start") == ReflexAction::NewSession,
            "custom new-session phrase matches");
    require(custom.match("mute") == ReflexAction::None,
            "default mute phrase replaced by custom");
    require(custom.match("make a new session") == ReflexAction::NewSession,
            "canonical new-session forms still match with custom phrase");
}

void test_wait_reflex_flow() {
    // During playback: stop TTS instantly, back to listening, voice
    // session continues (unlike mute).
    {
        BehaviourCore core = speaking_core();
        auto effects = core.handle(CompanionEvent::speech_final("wait"));
        require_state(core, CompanionState::Listening, "wait during playback returns to listening");
        require(core.voice_active(), "wait keeps the voice session alive");
        require(has(effects, EffectKind::StopTts), "wait stops TTS now");
        require(has(effects, EffectKind::StartListening), "wait restarts listening");
        require(has(effects, EffectKind::QueueContextTrace), "wait queues a trace");
        require(!has(effects, EffectKind::SendPrompt), "wait never sends to the agent");
    }
    // During generation: cancel + rewind the outstanding turn, listen.
    {
        BehaviourCore core = listening_core();
        auto sent = core.handle(CompanionEvent::speech_final("what time is it"));
        require_state(core, CompanionState::Thinking, "setup: thinking after send");
        const Effect* send = find_kind(sent, EffectKind::SendPrompt);
        require(send != nullptr && !send->token.empty(), "setup: outstanding token");
        auto effects = core.handle(CompanionEvent::speech_final("wait"));
        require_state(core, CompanionState::Listening, "wait during generation returns to listening");
        require(has(effects, EffectKind::CancelPrompt), "wait cancels generation");
        require(has(effects, EffectKind::DeleteTurn), "wait rewinds the cancelled turn");
        const Effect* cancel = find_kind(effects, EffectKind::CancelPrompt);
        require(cancel != nullptr && cancel->token == send->token,
                "wait cancels the outstanding token");
        require(has(effects, EffectKind::StartListening), "wait restarts listening after cancel");
        // The cancelled turn landing later must be dropped as stale.
        auto late = core.handle(CompanionEvent::reply_completed("half past two", send->token, false));
        require(!has(late, EffectKind::SpeakText), "cancelled reply never speaks");
    }
    // In Listening: stay listening, no send, fresh silence window.
    {
        BehaviourCore core = listening_core();
        auto effects = core.handle(CompanionEvent::speech_final("wait"));
        require_state(core, CompanionState::Listening, "wait in listening stays listening");
        require(core.voice_active(), "wait in listening keeps voice");
        require(!has(effects, EffectKind::SendPrompt), "wait in listening sends nothing");
        require(generation_of(effects, TimeoutKind::FollowupSilence) != 0,
                "wait in listening re-arms the silence window");
    }
    // Non-reflex speech during generation is still ignored.
    {
        BehaviourCore core = listening_core();
        core.handle(CompanionEvent::speech_final("what time is it"));
        auto effects = core.handle(CompanionEvent::speech_final("and also the weather"));
        require_state(core, CompanionState::Thinking, "plain speech during generation ignored");
        require(!has(effects, EffectKind::SendPrompt), "no second send while thinking");
    }
    // Wake while Dormant (gateway attach/outage window): the strip
    // must still appear and listening must start — dropping the wake
    // here left the widget-side spotter talking to a deaf core.
    {
        BehaviourCore core;
        core.handle(CompanionEvent::component_enabled());
        require_state(core, CompanionState::Dormant, "setup: dormant before gateway");
        auto effects = core.handle(CompanionEvent::wake_word_detected());
        require_state(core, CompanionState::Listening, "wake from dormant enters listening");
        require(has(effects, EffectKind::ShowWidget), "wake from dormant shows the strip");
        require(has(effects, EffectKind::StartListening), "wake from dormant starts listening");
    }
}

void test_new_session_reflex_flow() {
    BehaviourCore core = listening_core();
    auto effects = core.handle(CompanionEvent::speech_final("hey hermes make a new session"));
    require_state(core, CompanionState::Listening, "new-session reflex keeps listening");
    require(has(effects, EffectKind::StartNewSession), "new-session reflex starts fresh session");
    const Effect* ack = find_kind(effects, EffectKind::SpeakCanned);
    require(ack != nullptr && ack->text == "new-session-ack", "ack clip spoken first");
    require(has(effects, EffectKind::QueueContextTrace), "new-session trace queued");

    effects = core.handle(CompanionEvent::session_renewed(true));
    const Effect* done = find_kind(effects, EffectKind::SpeakCanned);
    require(done != nullptr && done->text == "new-session-done", "success clip after renewal");

    BehaviourCore failing = listening_core();
    failing.handle(CompanionEvent::speech_final("make a new session"));
    effects = failing.handle(CompanionEvent::session_renewed(false));
    const Effect* failed = find_kind(effects, EffectKind::SpeakCanned);
    require(failed != nullptr && failed->text == "new-session-failed", "failure clip after failed renewal");

    // H-05 regression: after set_wake_phrase, the configured (non-default)
    // phrase prefixes reflexes and the old default no longer does.
    BehaviourCore synced = listening_core();
    synced.set_wake_phrase("hey assistant");
    effects = synced.handle(CompanionEvent::speech_final("Hey Assistant, make a new session"));
    require(has(effects, EffectKind::StartNewSession),
            "configured wake phrase prefixes new-session reflex");
    BehaviourCore unsynced = listening_core();
    effects = unsynced.handle(CompanionEvent::speech_final("hey assistant make a new session"));
    require(!has(effects, EffectKind::StartNewSession),
            "non-configured phrase does not prefix reflex (goes to LLM as prompt)");
}


CompanionEvent mark_started() {
    auto event = CompanionEvent::annotation_mark_started();
    event.generation = 1;
    return event;
}

CompanionEvent completed(const std::string& id) {
    auto event = CompanionEvent::annotation_completed(id);
    event.generation = 1;
    return event;
}

CompanionEvent cancelled() {
    auto event = CompanionEvent::annotation_cancelled();
    event.generation = 1;
    return event;
}

void test_annotation_hold_voice_path() {
    BehaviourCore core = listening_core();
    core.handle(mark_started());
    auto effects = core.handle(CompanionEvent::speech_final("explain this"));
    require_state(core, CompanionState::Listening, "held send does not submit yet");
    require(!has(effects, EffectKind::SendPrompt), "send held while marking");
    const Effect* status = find_kind(effects, EffectKind::SendHeldStatus);
    require(status != nullptr && status->text == "Waiting for you to mark before thinking",
            "held status wording (§5.2)");

    effects = core.handle(completed("att-1"));
    require_state(core, CompanionState::Thinking, "completed mark releases the held send");
    const Effect* send = find_kind(effects, EffectKind::SendPrompt);
    require(send != nullptr && send->text == "explain this", "held text sent after mark");
    require(send != nullptr && send->attachments.size() == 1 && send->attachments[0] == "att-1",
            "mark attachment rides the held send");
}

void test_annotation_esc_and_typed_paths() {
    // ESC resolves the hold: send proceeds without the cancelled mark.
    BehaviourCore core = listening_core();
    core.handle(mark_started());
    core.handle(CompanionEvent::speech_final("explain this"));
    auto effects = core.handle(cancelled());
    require_state(core, CompanionState::Thinking, "ESC releases the held send");
    const Effect* send = find_kind(effects, EffectKind::SendPrompt);
    require(send != nullptr && send->attachments.empty(), "ESC sends without the cancelled mark");

    // Typed path: submit while marking holds in IdleVisible.
    BehaviourCore typed = visible_core();
    typed.handle(mark_started());
    effects = typed.handle(CompanionEvent::prompt_submit_requested("typed question"));
    require_state(typed, CompanionState::IdleVisible, "typed submit held while marking");
    require(has(effects, EffectKind::SendHeldStatus), "typed hold shows waiting status");
    effects = typed.handle(completed("att-9"));
    require_state(typed, CompanionState::Thinking, "typed hold releases on mark completion");
    send = find_kind(effects, EffectKind::SendPrompt);
    require(send != nullptr && send->attachments.size() == 1 && send->attachments[0] == "att-9",
            "typed send carries the mark");

    // Mark completed before any text: attachment waits for the next send.
    BehaviourCore early = listening_core();
    early.handle(mark_started());
    early.handle(completed("att-early"));
    effects = early.handle(CompanionEvent::speech_final("what is this"));
    send = find_kind(effects, EffectKind::SendPrompt);
    require(send != nullptr && send->attachments.size() == 1 && send->attachments[0] == "att-early",
            "early mark attaches to the next send");
}

void test_proactive_cards_and_quiet_queue() {
    // L-24: the dead TelemetryNotice seam (no production emitter) was
    // removed; ProactiveNotice from plugin tools is the intake contract.
    std::vector<Effect> effects;

    // Quiet queues cards; quiet exit flushes them.
    BehaviourCore quiet = landed();
    quiet.handle(CompanionEvent::quiet_context_changed(true, QuietReason::Game));
    effects = quiet.handle(CompanionEvent::proactive_notice("n-1", "build finished",
                                                             NoticeSource::Cron, Urgency::Normal));
    require(!has(effects, EffectKind::PresentInboxCard), "quiet queues the card silently");
    effects = quiet.handle(CompanionEvent::quiet_context_changed(false, QuietReason::None));
    require(has(effects, EffectKind::PresentInboxCard), "quiet exit flushes queued cards");

    // Urgent notice from hidden auto-opens.
    BehaviourCore urgent = landed();
    effects = urgent.handle(CompanionEvent::proactive_notice("n-2", "action needed",
                                                              NoticeSource::PluginTool, Urgency::Urgent));
    require_state(urgent, CompanionState::IdleVisible, "urgent notice auto-opens");
    require(has(effects, EffectKind::PresentInboxCard), "urgent notice presents its card");

    // Dismissal emits the durable-record effect.
    effects = urgent.handle(CompanionEvent::inbox_card_dismissed("n-2"));
    require(has(effects, EffectKind::DismissCard), "dismissal emits durable effect");
}

void test_voice_capture_failed_exits_voice() {
    // L-12: capture death in Listening exits voice to IdleVisible.
    {
        BehaviourCore core = listening_core();
        require(core.voice_active(), "capture-fail: listening is voice-active");
        auto effects = core.handle(CompanionEvent::voice_capture_failed());
        require(!core.voice_active(), "capture-fail: listening exits voice");
        require_state(core, CompanionState::IdleVisible,
                      "capture-fail: listening lands IdleVisible");
        require(has(effects, EffectKind::StopListening),
                "capture-fail: StopListening emitted");
    }
    // Speaking: TTS stopped too.
    {
        BehaviourCore core = speaking_core();
        auto effects = core.handle(CompanionEvent::voice_capture_failed());
        require(!core.voice_active(), "capture-fail: speaking exits voice");
        require_state(core, CompanionState::IdleVisible,
                      "capture-fail: speaking lands IdleVisible");
        require(has(effects, EffectKind::StopTts), "capture-fail: StopTts emitted");
    }
    // Thinking: state preserved, voice off; completion lands IdleVisible.
    {
        BehaviourCore core = listening_core();
        auto sent = core.handle(CompanionEvent::speech_final("hello there"));
        const std::string token = token_of(sent, EffectKind::SendPrompt);
        require_state(core, CompanionState::Thinking, "capture-fail: driven to Thinking");
        core.handle(CompanionEvent::voice_capture_failed());
        require_state(core, CompanionState::Thinking,
                      "capture-fail: Thinking state preserved");
        require(!core.voice_active(), "capture-fail: Thinking voice off");
        core.handle(CompanionEvent::reply_completed("an answer", token));
        require_state(core, CompanionState::IdleVisible,
                      "capture-fail: completion lands IdleVisible");
    }
    // No voice active: no-op.
    {
        BehaviourCore core = landed();
        auto effects = core.handle(CompanionEvent::voice_capture_failed());
        require(effects.empty(), "capture-fail: idle no-op");
    }
}

void test_compaction_renewal_threshold() {
    BehaviourCore core = landed();
    auto effects = core.handle(CompanionEvent::compaction_count_observed(2));
    require(!has(effects, EffectKind::RecommendSessionRenewal), "below threshold stays quiet");
    effects = core.handle(CompanionEvent::compaction_count_observed(3));
    require(has(effects, EffectKind::RecommendSessionRenewal), "third compaction recommends renewal");
    // H3: the recommendation also carries ONE hidden turn telling the
    // agent to record open loops as agenda items before a fresh start.
    const Effect* hidden = find_kind(effects, EffectKind::SendHiddenTurn);
    require(hidden != nullptr && !hidden->token.empty(),
            "H3: renewal recommendation carries a hidden turn with a token");
    require(hidden->text.find("fresh start has just been recommended") != std::string::npos &&
                hidden->text.find("agenda") != std::string::npos &&
                hidden->text.find("NO_REPLY") != std::string::npos,
            "H3: hidden turn instructs agenda recording + silence");
    effects = core.handle(CompanionEvent::compaction_count_observed(4));
    require(!has(effects, EffectKind::RecommendSessionRenewal), "recommendation fires once");
    require(!has(effects, EffectKind::SendHiddenTurn), "H3 hidden turn fires once with the latch");
    core.handle(CompanionEvent::compaction_count_observed(0));
    effects = core.handle(CompanionEvent::compaction_count_observed(3));
    require(has(effects, EffectKind::RecommendSessionRenewal), "fresh session re-arms the threshold");
}

void test_wake_and_close_interpretations() {
    // Wake is ignored mid-think (non-voice) and while quiet-held.
    BehaviourCore thinking = thinking_core();
    thinking.handle(CompanionEvent::wake_word_detected());
    require_state(thinking, CompanionState::Thinking, "wake ignored while thinking");
    require(!thinking.voice_active(), "wake mid-think does not open voice");

    BehaviourCore held;
    quiet_held_core(held);
    held.handle(CompanionEvent::wake_word_detected());
    require_state(held, CompanionState::QuietHeld, "wake ignored while quiet-held");

    // Closing during voice listening exits voice mode.
    BehaviourCore listening = listening_core();
    const auto effects = listening.handle(CompanionEvent::user_closed_widget());
    require_state(listening, CompanionState::IdleHidden, "close during listening hides");
    require(!listening.voice_active(), "close during listening exits voice");
    require(has(effects, EffectKind::StopListening), "close stops the mic");

    // Disable from Speaking tears down speech + surfaces.
    BehaviourCore speaking = speaking_core();
    const auto off = speaking.handle(CompanionEvent::component_disabled());
    require_state(speaking, CompanionState::Disabled, "disable lands disabled");
    require(has(off, EffectKind::HideWidget), "disable hides surfaces");
    require(has(off, EffectKind::StopTts), "disable stops speech");
}

void test_proactivity_paused_event() {
    // Pause from IdleVisible returns core to IdleHidden with a hide,
    // and a later user open works again (no desync/brick).
    BehaviourCore visible = visible_core();
    const auto effects = visible.handle(CompanionEvent::proactivity_paused());
    require_state(visible, CompanionState::IdleHidden, "pause from visible hides core");
    require(has(effects, EffectKind::HideWidget), "pause from visible emits hide");
    const auto reopened = visible.handle(CompanionEvent::user_opened_widget());
    require_state(visible, CompanionState::IdleVisible, "open works again after pause");
    require(has(reopened, EffectKind::ShowWidget), "open after pause shows widget");

    // Pause during voice listening exits voice and hides.
    BehaviourCore listening = listening_core();
    const auto paused = listening.handle(CompanionEvent::proactivity_paused());
    require_state(listening, CompanionState::IdleHidden, "pause during listening hides");
    require(!listening.voice_active(), "pause during listening exits voice");
    require(has(paused, EffectKind::StopListening), "pause during listening stops mic");

    // Pause during speaking stops TTS.
    BehaviourCore speaking = speaking_core();
    const auto paused_speaking = speaking.handle(CompanionEvent::proactivity_paused());
    require_state(speaking, CompanionState::IdleHidden, "pause during speaking hides");
    require(has(paused_speaking, EffectKind::StopTts), "pause during speaking stops tts");

    // Pause while already hidden is a no-op (no effects, no state change).
    BehaviourCore hidden = landed();
    const auto noop = hidden.handle(CompanionEvent::proactivity_paused());
    require_state(hidden, CompanionState::IdleHidden, "pause while hidden stays hidden");
    require(noop.empty(), "pause while hidden emits nothing");
}

void test_panel_presented_event() {
    // A detached panel taking focus slides the widget back to
    // IdleHidden from any visible state, and the edge hotspot can
    // reopen it afterwards (no desync/brick).
    BehaviourCore visible = visible_core();
    const auto effects = visible.handle(CompanionEvent::panel_presented());
    require_state(visible, CompanionState::IdleHidden, "panel from visible hides core");
    require(has(effects, EffectKind::HideWidget), "panel from visible emits hide");
    const auto reopened = visible.handle(CompanionEvent::user_opened_widget());
    require_state(visible, CompanionState::IdleVisible, "open works again after panel");
    require(has(reopened, EffectKind::ShowWidget), "open after panel shows widget");

    // Panel during voice listening exits voice and hides.
    BehaviourCore listening = listening_core();
    const auto presented = listening.handle(CompanionEvent::panel_presented());
    require_state(listening, CompanionState::IdleHidden, "panel during listening hides");
    require(!listening.voice_active(), "panel during listening exits voice");
    require(has(presented, EffectKind::StopListening), "panel during listening stops mic");

    // Panel during an outstanding turn must NOT cancel it: the agent
    // keeps working in the background and its completion lands in
    // IdleHidden, reopening per the normal reply path.
    std::string token;
    BehaviourCore thinking = thinking_core(&token);
    const auto presented_thinking = thinking.handle(CompanionEvent::panel_presented());
    require_state(thinking, CompanionState::IdleHidden, "panel during thinking hides core");
    require(has(presented_thinking, EffectKind::HideWidget), "panel during thinking emits hide");
    require(!has(presented_thinking, EffectKind::CancelPrompt),
            "panel during thinking must not cancel the turn");
    const auto completed = thinking.handle(CompanionEvent::reply_completed("the answer", token));
    require_state(thinking, CompanionState::IdleVisible, "completion after panel reopens widget");
    require(has(completed, EffectKind::ShowWidget), "completion after panel shows widget");

    // Panel while already hidden is a no-op (no effects, no state change).
    BehaviourCore hidden = landed();
    const auto noop = hidden.handle(CompanionEvent::panel_presented());
    require_state(hidden, CompanionState::IdleHidden, "panel while hidden stays hidden");
    require(noop.empty(), "panel while hidden emits nothing");
}

void test_token_routing_drops_stale_and_duplicates() {
    // Duplicate original completion during AwaitingHiddenReply must not be
    // consumed as the hidden reply (internal audit finding 1).
    BehaviourCore core;
    std::string normal_token;
    const std::string hidden_token = quiet_held_core(core, &normal_token);
    auto effects = core.handle(CompanionEvent::reply_completed("dup original", normal_token));
    require_state(core, CompanionState::QuietHeld, "duplicate original dropped in quiet hold");
    require(!has(effects, EffectKind::PresentNudge), "duplicate original not treated as nudge");
    effects = core.handle(CompanionEvent::reply_completed("NO_REPLY", hidden_token));
    require_state(core, CompanionState::QuietHeld, "real hidden reply routes after duplicate dropped");
    effects = core.handle(CompanionEvent::quiet_context_changed(false, QuietReason::None));
    require(has(effects, EffectKind::SendHiddenTurn), "round 2 still sent after duplicate drop");

    // Stale hidden reply after the cancel race + a new prompt must not be
    // consumed as the new prompt's reply.
    BehaviourCore raced;
    const std::string raced_hidden = quiet_held_core(raced);
    raced.handle(CompanionEvent::user_opened_widget()); // race: cancel + delete
    auto submitted = raced.handle(CompanionEvent::prompt_submit_requested("fresh question"));
    const std::string fresh_token = token_of(submitted, EffectKind::SendPrompt);
    effects = raced.handle(CompanionEvent::reply_completed("stale hidden text", raced_hidden));
    require_state(raced, CompanionState::Thinking, "stale hidden reply dropped after race");
    require(effects.empty(), "stale hidden reply emits nothing");
    raced.handle(CompanionEvent::quiet_context_changed(false, QuietReason::None));
    effects = raced.handle(CompanionEvent::reply_completed("real answer", fresh_token));
    require_state(raced, CompanionState::IdleVisible, "fresh prompt reply routes normally");
}

void test_quiet_exit_before_no_reply_not_parked() {
    BehaviourCore core;
    const std::string hidden_token = quiet_held_core(core);
    core.handle(CompanionEvent::quiet_context_changed(false, QuietReason::None));
    require_state(core, CompanionState::QuietHeld, "still held while hidden reply in flight");
    const auto effects = core.handle(CompanionEvent::reply_completed("NO_REPLY", hidden_token));
    require_state(core, CompanionState::IdleVisible, "NO_REPLY after quiet exit does not park in QuietHeld");
    require(has(effects, EffectKind::ShowWidget), "held result surfaces on quiet exit");
}

void test_quiet_during_voice_turn() {
    BehaviourCore core = listening_core();
    auto effects = core.handle(CompanionEvent::speech_final("hello there"));
    const std::string token = token_of(effects, EffectKind::SendPrompt);
    core.handle(CompanionEvent::quiet_context_changed(true, QuietReason::Game));
    effects = core.handle(CompanionEvent::reply_completed("spoken answer", token));
    require_state(core, CompanionState::QuietHeld, "voice reply held by quiet precedence");
    require(!has(effects, EffectKind::SpeakText), "held voice reply is never spoken while quiet");
    require(has(effects, EffectKind::SendHiddenTurn), "hidden round sent for voice reply");
    const std::string hidden_token = token_of(effects, EffectKind::SendHiddenTurn);
    require(core.voice_active(), "voice mode retained across the hold");

    core.handle(CompanionEvent::reply_completed("NO_REPLY", hidden_token));
    effects = core.handle(CompanionEvent::quiet_context_changed(false, QuietReason::None));
    const std::string round2_token = token_of(effects, EffectKind::SendHiddenTurn);
    effects = core.handle(CompanionEvent::reply_completed("nudge text", round2_token));
    require_state(core, CompanionState::Speaking, "surfaced nudge is spoken in voice mode");
    const Effect* speak = find_kind(effects, EffectKind::SpeakText);
    require(speak != nullptr && speak->text == "nudge text", "nudge spoken via SpeakText");
    require(core.voice_active(), "voice still active after speaking the nudge");
}

void test_empty_text_guards() {
    BehaviourCore listener = listening_core();
    auto effects = listener.handle(CompanionEvent::speech_final("   "));
    require_state(listener, CompanionState::Listening, "empty final is not speech");
    require(!has(effects, EffectKind::SendPrompt), "empty final sends nothing");
    effects = listener.handle(CompanionEvent::speech_interim(" "));
    require(!has(effects, EffectKind::ShowSubtitle), "empty interim shows no subtitle");

    BehaviourCore typed = visible_core();
    effects = typed.handle(CompanionEvent::prompt_submit_requested("  "));
    require_state(typed, CompanionState::IdleVisible, "empty typed submit ignored");
    require(!has(effects, EffectKind::SendPrompt), "empty typed submit sends nothing");

    BehaviourCore voice = listening_core();
    effects = voice.handle(CompanionEvent::speech_final("hi"));
    const std::string voice_token = token_of(effects, EffectKind::SendPrompt);
    effects = voice.handle(CompanionEvent::reply_completed("  ", voice_token));
    require_state(voice, CompanionState::Listening, "empty voice reply returns to listening");
    require(has(effects, EffectKind::StartListening), "empty voice reply re-arms listening");
    require(!has(effects, EffectKind::SpeakText), "empty reply is never spoken");

    std::string text_token;
    BehaviourCore text_core = thinking_core(&text_token);
    effects = text_core.handle(CompanionEvent::reply_completed("", text_token));
    require_state(text_core, CompanionState::IdleVisible, "empty text reply completes the turn");
}

void test_annotation_teardown_on_exits() {
    // Mark then mute: the attachment must not ride the next unrelated prompt.
    {
        BehaviourCore core = listening_core();
        core.handle(mark_started());
        core.handle(completed("att-1"));
        core.handle(CompanionEvent::speech_final("mute"));
        const auto effects = core.handle(CompanionEvent::prompt_submit_requested("hi"));
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.empty(), "mute discards pending marks");
    }
    // Mark then new-session reflex: no carry-over into the fresh session.
    {
        BehaviourCore core = listening_core();
        core.handle(mark_started());
        core.handle(completed("att-1"));
        core.handle(CompanionEvent::speech_final("make a new session"));
        core.handle(CompanionEvent::session_renewed(true));
        const auto effects = core.handle(CompanionEvent::speech_final("hi"));
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.empty(), "new-session discards pending marks");
    }
    // Typed hold during Listening cancels the silence clocks (voice-held parity).
    {
        BehaviourCore core = listening_core();
        core.handle(mark_started());
        const auto effects = core.handle(CompanionEvent::prompt_submit_requested("typed"));
        require_state(core, CompanionState::Listening, "typed hold keeps listening");
        require(has(effects, EffectKind::SendHeldStatus), "typed hold shows waiting status");
        require(has(effects, EffectKind::CancelTimeout), "typed hold cancels silence clocks");
    }
    // Close during Listening discards the pending mark.
    {
        BehaviourCore core = listening_core();
        core.handle(mark_started());
        core.handle(completed("att-1"));
        core.handle(CompanionEvent::user_closed_widget());
        core.handle(CompanionEvent::user_opened_widget());
        const auto effects = core.handle(CompanionEvent::prompt_submit_requested("hi"));
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.empty(), "close discards pending marks");
    }
}

void test_quiet_reset_on_disable() {
    BehaviourCore core = landed();
    core.handle(CompanionEvent::quiet_context_changed(true, QuietReason::Locked));
    core.handle(CompanionEvent::component_disabled());
    core.handle(CompanionEvent::component_enabled());
    core.handle(CompanionEvent::gateway_reachability(true));
    require_state(core, CompanionState::IdleHidden, "re-enabled core lands idle-hidden");
    require(!core.quiet_active(), "quiet flag reset across disable cycle");
    const auto effects = core.handle(CompanionEvent::proactive_notice(
        "n-9", "summary", NoticeSource::Cron, Urgency::Normal));
    require(has(effects, EffectKind::PresentInboxCard), "notice presented, not queued forever");
}

void test_close_during_voice_thinking_teardown() {
    BehaviourCore core = listening_core();
    core.handle(CompanionEvent::speech_final("hi"));
    require_state(core, CompanionState::Thinking, "voice turn thinking");
    require(core.voice_active(), "voice active during thinking");
    const auto effects = core.handle(CompanionEvent::user_closed_widget());
    require_state(core, CompanionState::IdleHidden, "close during voice thinking hides");
    require(!core.voice_active(), "close during voice thinking exits voice mode");
    require(has(effects, EffectKind::StopListening), "close emits mic teardown");
}

void test_new_session_from_speaking_and_renewal_gating() {
    BehaviourCore core = speaking_core();
    auto effects = core.handle(CompanionEvent::speech_final("make a new session"));
    require_state(core, CompanionState::Listening, "speaking reflex returns to listening");
    require(has(effects, EffectKind::StopTts), "speaking reflex stops TTS");
    require(has(effects, EffectKind::StartListening), "speaking reflex re-opens the mic");

    // Renewal completing after mute must not speak canned lines in text mode.
    core.handle(CompanionEvent::speech_final("mute"));
    effects = core.handle(CompanionEvent::session_renewed(true));
    require(!has(effects, EffectKind::SpeakCanned), "no canned speech after voice exit");
}

void test_compaction_renewal_rearm_and_clamp() {
    BehaviourCore core = landed();
    require(has(core.handle(CompanionEvent::compaction_count_observed(3)),
                EffectKind::RecommendSessionRenewal),
            "threshold recommends renewal");
    core.handle(CompanionEvent::session_renewed(true));
    require(has(core.handle(CompanionEvent::compaction_count_observed(3)),
                EffectKind::RecommendSessionRenewal),
            "renewal re-arms the recommendation without a below-threshold observation");
    const auto negative = core.handle(CompanionEvent::compaction_count_observed(-2));
    require(!has(negative, EffectKind::RecommendSessionRenewal), "negative count clamped, no recommendation");
}

void test_disable_cancels_outstanding_turns() {
    std::string token;
    BehaviourCore core = thinking_core(&token);
    auto effects = core.handle(CompanionEvent::component_disabled());
    const Effect* cancel = find_kind(effects, EffectKind::CancelPrompt);
    require(cancel != nullptr && cancel->token == token, "disable cancels the outstanding prompt");

    BehaviourCore held;
    const std::string hidden_token = quiet_held_core(held);
    effects = held.handle(CompanionEvent::component_disabled());
    cancel = find_kind(effects, EffectKind::CancelPrompt);
    const Effect* remove = find_kind(effects, EffectKind::DeleteTurn);
    require(cancel != nullptr && cancel->token == hidden_token, "disable cancels quiet generation");
    require(remove != nullptr && remove->token == hidden_token, "disable deletes quiet generation data");
}

void test_quiet_gates_surfacing_paths() {
    // Wake word during quiet does not enter voice mode or surface the widget.
    {
        BehaviourCore core = landed();
        core.handle(CompanionEvent::quiet_context_changed(true, QuietReason::Fullscreen));
        const auto effects = core.handle(CompanionEvent::wake_word_detected());
        require_state(core, CompanionState::IdleHidden, "wake ignored while quiet (hidden)");
        require(!core.voice_active(), "no voice entry while quiet");
        require(!has(effects, EffectKind::StartListening), "wake while quiet starts no listening");
    }
    {
        BehaviourCore core = visible_core();
        core.handle(CompanionEvent::quiet_context_changed(true, QuietReason::Game));
        core.handle(CompanionEvent::wake_word_detected());
        require_state(core, CompanionState::IdleVisible, "wake ignored while quiet (visible)");
        require(!core.voice_active(), "no voice entry while quiet (visible)");
    }
    // Canned speech is gated on quiet for both the ack and the renewal result.
    {
        BehaviourCore core = listening_core();
        core.handle(CompanionEvent::quiet_context_changed(true, QuietReason::Locked));
        auto effects = core.handle(CompanionEvent::speech_final("make a new session"));
        require(has(effects, EffectKind::StartNewSession), "reflex still renews silently while quiet");
        require(!has(effects, EffectKind::SpeakCanned), "ack canned speech gated on quiet");
        effects = core.handle(CompanionEvent::session_renewed(true));
        require(!has(effects, EffectKind::SpeakCanned), "renewal canned speech gated on quiet");
    }
    // Quiet beginning mid-playback stops TTS and retains voice in Listening.
    {
        BehaviourCore core = speaking_core();
        const auto effects =
            core.handle(CompanionEvent::quiet_context_changed(true, QuietReason::Game));
        require(has(effects, EffectKind::StopTts), "quiet entry during Speaking stops TTS");
        require_state(core, CompanionState::Listening, "mid-speech quiet lands in follow-up listening");
        require(core.voice_active(), "voice retained after mid-speech quiet stop");
        require(generation_of(effects, TimeoutKind::FollowupSilence) != 0,
                "follow-up silence armed after mid-speech quiet stop");
    }
}

void test_interim_after_hold_no_rearm() {
    BehaviourCore core = landed();
    const auto wake = core.handle(CompanionEvent::wake_word_detected());
    const std::uint64_t wake_gen = generation_of(wake, TimeoutKind::SilenceAfterWake);
    core.handle(mark_started());
    core.handle(CompanionEvent::speech_final("explain this")); // held; timer disarmed
    const auto interim = core.handle(CompanionEvent::speech_interim("still thinking"));
    require(has(interim, EffectKind::ShowSubtitle), "interim subtitle still shown during hold");
    require(count_kind(interim, EffectKind::ScheduleTimeout) == 0,
            "interim does not re-arm a disarmed hold timer");
    core.handle(CompanionEvent::timeout_fired(TimeoutKind::SilenceAfterWake, wake_gen));
    require_state(core, CompanionState::Listening, "post-hold timeout fire cannot abort the hold");
    const auto flushed = core.handle(completed("att-1"));
    require_state(core, CompanionState::Thinking, "held send still flushes after interim");
    const Effect* send = find_kind(flushed, EffectKind::SendPrompt);
    require(send != nullptr && send->text == "explain this", "held text survived the interim");
}

void test_empty_token_annotation_flushes() {
    {
        BehaviourCore core = listening_core();
        core.handle(mark_started());
        core.handle(CompanionEvent::speech_final("explain this"));
        const auto effects = core.handle(completed(""));
        require_state(core, CompanionState::Thinking, "empty-token completion flushes held voice send");
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.empty(), "empty-token completion attaches nothing");
    }
    {
        BehaviourCore core = visible_core();
        core.handle(mark_started());
        core.handle(CompanionEvent::prompt_submit_requested("typed question"));
        const auto effects = core.handle(completed(""));
        require_state(core, CompanionState::Thinking, "empty-token completion flushes held typed send");
        require(has(effects, EffectKind::SendPrompt), "held typed text sent after empty-token completion");
    }
}

void test_annotation_discard_nonvoice_close() {
    {
        BehaviourCore core = visible_core();
        core.handle(mark_started());
        core.handle(completed("att-1"));
        core.handle(CompanionEvent::user_closed_widget());
        core.handle(CompanionEvent::user_opened_widget());
        const auto effects = core.handle(CompanionEvent::prompt_submit_requested("hi"));
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.empty(), "IdleVisible close discards pending marks");
    }
    {
        BehaviourCore core = visible_core();
        core.handle(CompanionEvent::prompt_submit_requested("hi"));
        core.handle(mark_started());
        core.handle(completed("att-1"));
        core.handle(CompanionEvent::user_closed_widget());
        core.handle(CompanionEvent::user_opened_widget());
        const auto effects = core.handle(CompanionEvent::prompt_submit_requested("next"));
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.empty(), "non-voice Thinking close discards pending marks");
    }
}

void test_nudging_annotation_teardown() {
    // Thinking-mark → quiet-hold → nudge → close → reopen → submit: the stale
    // attachment must not ride the next prompt (round-3 MINOR).
    {
        BehaviourCore core = visible_core();
        auto submitted = core.handle(CompanionEvent::prompt_submit_requested("hi"));
        const std::string token = token_of(submitted, EffectKind::SendPrompt);
        core.handle(mark_started());
        core.handle(completed("att-1"));
        core.handle(CompanionEvent::quiet_context_changed(true, QuietReason::Fullscreen));
        auto effects = core.handle(CompanionEvent::reply_completed("answer", token));
        const std::string hidden_token = token_of(effects, EffectKind::SendHiddenTurn);
        core.handle(CompanionEvent::reply_completed("nudge text", hidden_token));
        core.handle(CompanionEvent::quiet_context_changed(false, QuietReason::None));
        require_state(core, CompanionState::Nudging, "nudge surfaced");
        core.handle(CompanionEvent::user_closed_widget());
        core.handle(CompanionEvent::user_opened_widget());
        effects = core.handle(CompanionEvent::prompt_submit_requested("next"));
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.empty(), "Nudging close discards pending marks");
    }
    // Held variant: acknowledging the nudge discards the phantom hold, so the
    // next typed prompt sends immediately instead of waiting for a mark.
    {
        BehaviourCore core = visible_core();
        auto submitted = core.handle(CompanionEvent::prompt_submit_requested("first"));
        const std::string token = token_of(submitted, EffectKind::SendPrompt);
        core.handle(CompanionEvent::user_closed_widget());
        core.handle(CompanionEvent::user_opened_widget());
        core.handle(mark_started());
        core.handle(CompanionEvent::prompt_submit_requested("typed held"));
        core.handle(CompanionEvent::quiet_context_changed(true, QuietReason::Locked));
        auto effects = core.handle(CompanionEvent::reply_completed("answer", token));
        const std::string hidden_token = token_of(effects, EffectKind::SendHiddenTurn);
        core.handle(CompanionEvent::reply_completed("nudge", hidden_token));
        core.handle(CompanionEvent::quiet_context_changed(false, QuietReason::None));
        require_state(core, CompanionState::Nudging, "nudge surfaced with held text pending");
        core.handle(CompanionEvent::user_opened_widget());
        effects = core.handle(CompanionEvent::prompt_submit_requested("next"));
        require_state(core, CompanionState::Thinking, "post-nudge submit sends immediately, not held");
        require(!has(effects, EffectKind::SendHeldStatus), "no phantom hold after nudge acknowledge");
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.empty(), "post-nudge submit carries no stale marks");
    }
}

void test_user_requested_new_session() {
    // IdleVisible: plain StartNewSession, state unchanged.
    {
        BehaviourCore core = visible_core();
        const auto effects = core.handle(CompanionEvent::user_requested_new_session());
        require(has(effects, EffectKind::StartNewSession), "button emits StartNewSession");
        require_state(core, CompanionState::IdleVisible, "idle-visible stays after new-session request");
    }
    // Thinking with an outstanding turn: cancel it, then start new.
    {
        std::string token;
        BehaviourCore core = thinking_core(&token);
        const auto effects = core.handle(CompanionEvent::user_requested_new_session());
        const Effect* cancel = find_kind(effects, EffectKind::CancelPrompt);
        require(cancel != nullptr && cancel->token == token, "new-session cancels the outstanding turn");
        require(has(effects, EffectKind::StartNewSession), "new-session requested after cancel");
        require_state(core, CompanionState::IdleVisible, "thinking returns to idle-visible on new session");
    }
    // Listening (voice): stop listening and exit voice mode.
    {
        BehaviourCore core = listening_core();
        const auto effects = core.handle(CompanionEvent::user_requested_new_session());
        require(has(effects, EffectKind::StopListening), "voice stopped on new-session request");
        require(!core.voice_active(), "voice mode exited on new-session request");
        require_state(core, CompanionState::IdleVisible, "listening returns to idle-visible");
    }
}

void test_failed_completion_paths() {
    // Normal token + failed: ReplyFailed effect, turn unstuck.
    {
        std::string token;
        BehaviourCore core = thinking_core(&token);
        const auto effects =
            core.handle(CompanionEvent::reply_completed("the undelivered text", token, true));
        const Effect* failure = find_kind(effects, EffectKind::ReplyFailed);
        require(failure != nullptr && failure->text == "the undelivered text",
                "failed normal completion emits ReplyFailed carrying the failure detail");
        require(failure->user_text == "hello there",
                "ReplyFailed carries the stashed user prompt for entry-restore");
        require_state(core, CompanionState::IdleVisible, "failed completion unsticks Thinking");
        // H4: a delivery-failure trace is queued for the NEXT send.
        const Effect* trace = find_kind(effects, EffectKind::QueueContextTrace);
        require(trace != nullptr &&
                    trace->text.find("failed to reach you") != std::string::npos &&
                    trace->text.find("never answered") != std::string::npos,
                "H4: failed completion queues the delivery-failure trace");
    }
    // Voice turn + failed: mirrors the empty-completion path (re-arm listening).
    {
        BehaviourCore core = listening_core();
        const auto sent = core.handle(CompanionEvent::speech_final("hello there"));
        const std::string token = token_of(sent, EffectKind::SendPrompt);
        const auto effects =
            core.handle(CompanionEvent::reply_completed("gateway exploded", token, true));
        const Effect* failure = find_kind(effects, EffectKind::ReplyFailed);
        require(failure != nullptr && failure->user_text == "hello there",
                "failed voice completion carries the stashed prompt");
        require_state(core, CompanionState::Listening, "failed voice completion re-arms Listening");
        require(has(effects, EffectKind::StartListening), "failed voice completion restarts listening");
        require(core.voice_active(), "voice flag retained on failed voice completion");
    }
    // Hidden token + failed: treated as NO_REPLY (stay quiet), never prose-as-nudge.
    {
        BehaviourCore core;
        const std::string hidden_token = quiet_held_core(core);
        const auto effects =
            core.handle(CompanionEvent::reply_completed("anything", hidden_token, true));
        require_state(core, CompanionState::QuietHeld, "failed hidden completion stays quiet-held");
        require(!has(effects, EffectKind::PresentNudge), "failure prose never presented as nudge");
    }
}

void test_annotation_batch_and_generation() {
    // Batch completion: held send flushes ONCE carrying every attachment.
    {
        BehaviourCore core = listening_core();
        auto started = mark_started();
        started.generation = 7;
        core.handle(started);
        core.handle(CompanionEvent::speech_final("explain this"));
        auto batch = CompanionEvent::annotation_completed_batch({"/tmp/full.png", "/tmp/crop.png"});
        batch.generation = 7;
        const auto effects = core.handle(batch);
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.size() == 2 &&
                    send->attachments[0] == "/tmp/full.png" &&
                    send->attachments[1] == "/tmp/crop.png",
                "batch: both attachments ride the single flushed send");
        require_state(core, CompanionState::Thinking, "batch: held send released");
    }
    // Stale generation (previous mark's flight) is dropped.
    {
        BehaviourCore core = listening_core();
        auto started = mark_started();
        started.generation = 7;
        core.handle(started);
        core.handle(CompanionEvent::speech_final("explain this"));
        auto stale = CompanionEvent::annotation_completed_batch({"/tmp/stale.png"});
        stale.generation = 6;
        auto effects = core.handle(stale);
        require(!has(effects, EffectKind::SendPrompt), "stale generation dropped, hold intact");
        require_state(core, CompanionState::Listening, "stale: still holding");
        auto fresh = CompanionEvent::annotation_completed_batch({"/tmp/fresh.png"});
        fresh.generation = 7;
        effects = core.handle(fresh);
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.size() == 1 &&
                    send->attachments[0] == "/tmp/fresh.png",
                "current generation flushes");
    }
    // Generation 0 completions are rejected outright (untagged callers
    // resurrect discarded marks).
    {
        BehaviourCore core = listening_core();
        auto started = CompanionEvent::annotation_mark_started();
        started.generation = 5;
        core.handle(started);
        core.handle(CompanionEvent::speech_final("explain this"));
        auto untagged = CompanionEvent::annotation_completed_batch({"/tmp/nope.png"});
        auto effects = core.handle(untagged);
        require(!has(effects, EffectKind::SendPrompt), "gen-0 completion dropped");
        require_state(core, CompanionState::Listening, "gen-0: hold intact");
    }
    // Cap drops are surfaced and the flush is HELD (no silent subset send):
    // cancel then flushes with the kept subset.
    {
        BehaviourCore core = listening_core();
        auto started = CompanionEvent::annotation_mark_started();
        started.generation = 5;
        core.handle(started);
        core.handle(CompanionEvent::speech_final("explain this"));
        std::vector<std::string> many;
        for (int i = 0; i < 10; ++i) {
            many.push_back("/tmp/a" + std::to_string(i) + ".png");
        }
        auto batch = CompanionEvent::annotation_completed_batch(many);
        batch.generation = 5;
        auto effects = core.handle(batch);
        require(!has(effects, EffectKind::SendPrompt), "cap: flush held on drop");
        const Effect* notice = find_kind(effects, EffectKind::SendHeldStatus);
        require(notice != nullptr && notice->text.find("dropped") != std::string::npos,
                "cap: drop surfaced to the user");
        require_state(core, CompanionState::Listening, "cap: still held after drop notice");
        auto cancel = cancelled();
        cancel.generation = 5;
        effects = core.handle(cancel);
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.size() == 8,
                "cap: cancel flushes with kept subset");
    }
    // Post-hold re-mark completion acknowledges: flushes with the subset.
    {
        BehaviourCore core = listening_core();
        auto started = CompanionEvent::annotation_mark_started();
        started.generation = 5;
        core.handle(started);
        core.handle(CompanionEvent::speech_final("explain this"));
        std::vector<std::string> many;
        for (int i = 0; i < 10; ++i) {
            many.push_back("/tmp/b" + std::to_string(i) + ".png");
        }
        auto first = CompanionEvent::annotation_completed_batch(many);
        first.generation = 5;
        core.handle(first); // holds (pre_size 0 < cap, drops 2)
        auto restart = mark_started();
        restart.generation = 6;
        core.handle(restart);
        auto ack = CompanionEvent::annotation_completed_batch({"/tmp/extra.png"});
        ack.generation = 6;
        const auto effects = core.handle(ack);
        const Effect* send = find_kind(effects, EffectKind::SendPrompt);
        require(send != nullptr && send->attachments.size() == 8 &&
                    send->attachments[0] == "/tmp/b0.png",
                "cap: post-hold completion acknowledges and flushes subset");
        const Effect* ack_status = find_kind(effects, EffectKind::SendHeldStatus);
        require(ack_status != nullptr &&
                    ack_status->text.find("Sent with 8") != std::string::npos,
                "cap: ack flush emits completion status");
    }
    // Cap drop with no held text: no "Sent" status, no SendPrompt.
    {
        BehaviourCore core = listening_core();
        auto started = CompanionEvent::annotation_mark_started();
        started.generation = 5;
        core.handle(started);
        std::vector<std::string> many;
        for (int i = 0; i < 10; ++i) {
            many.push_back("/tmp/c" + std::to_string(i) + ".png");
        }
        auto batch = CompanionEvent::annotation_completed_batch(many);
        batch.generation = 5;
        auto effects = core.handle(batch); // holds (pre_size 0 < cap)
        auto restart = mark_started();
        restart.generation = 6;
        core.handle(restart);
        auto ack = CompanionEvent::annotation_completed_batch({"/tmp/extra.png"});
        ack.generation = 6;
        effects = core.handle(ack); // pre_size == cap, but nothing held
        require(find_kind(effects, EffectKind::SendPrompt) == nullptr,
                "cap: no-held-text ack emits no SendPrompt");
        const Effect* st = find_kind(effects, EffectKind::SendHeldStatus);
        require(st != nullptr && st->text.find("Extras dropped (limit 8)") != std::string::npos &&
                    st->text.find("Sent with") == std::string::npos,
                "cap: no-held-text ack notices extras without claiming Sent");
    }
    // Cap drop ack while Thinking: extras noticed, never "Sent".
    {
        BehaviourCore core = thinking_core();
        auto started = CompanionEvent::annotation_mark_started();
        started.generation = 5;
        core.handle(started);
        std::vector<std::string> many;
        for (int i = 0; i < 10; ++i) {
            many.push_back("/tmp/d" + std::to_string(i) + ".png");
        }
        auto batch = CompanionEvent::annotation_completed_batch(many);
        batch.generation = 5;
        core.handle(batch); // holds (pre_size 0 < cap)
        auto restart = mark_started();
        restart.generation = 6;
        core.handle(restart);
        auto ack = CompanionEvent::annotation_completed_batch({"/tmp/extra2.png"});
        ack.generation = 6;
        const auto effects = core.handle(ack);
        require(find_kind(effects, EffectKind::SendPrompt) == nullptr,
                "cap: Thinking ack emits no SendPrompt");
        const Effect* st = find_kind(effects, EffectKind::SendHeldStatus);
        require(st != nullptr && st->text.find("Extras dropped (limit 8)") != std::string::npos &&
                    st->text.find("Sent with") == std::string::npos,
                "cap: Thinking ack notices extras without claiming Sent");
    }
    // Untouched generation across clear: a post-clear mark with a NEW
    // widget generation cannot be completed by the pre-clear flight.
    {
        BehaviourCore core = visible_core();
        auto first = mark_started();
        first.generation = 5;
        core.handle(first);
        core.handle(CompanionEvent::prompt_submit_requested("typed question"));
        core.handle(CompanionEvent::user_closed_widget());
        auto second = mark_started();
        second.generation = 6;
        core.handle(second);
        core.handle(CompanionEvent::user_opened_widget());
        auto stale = CompanionEvent::annotation_completed_batch({"/tmp/stale.png"});
        stale.generation = 5;
        auto effects = core.handle(stale);
        require(!has(effects, EffectKind::SendPrompt),
                "monotonic: pre-clear generation cannot complete post-clear mark");
    }
    // Completion after close (annotation state cleared) is dropped.
    {
        BehaviourCore core = visible_core();
        auto started = CompanionEvent::annotation_mark_started();
        started.generation = 3;
        core.handle(started);
        core.handle(CompanionEvent::user_closed_widget());
        auto late = CompanionEvent::annotation_completed_batch({"/tmp/late.png"});
        late.generation = 3;
        const auto effects = core.handle(late);
        require(!has(effects, EffectKind::SendPrompt), "post-close completion dropped");
    }
}

void test_voice_disabled_exits_voice() {
    // NM-10: disabling voice mid-exchange stops TTS + listening and
    // lands IdleVisible (surface stays open — e.g. Settings).
    BehaviourCore core = speaking_core();
    const auto effects = core.handle(CompanionEvent::voice_disabled());
    require(has(effects, EffectKind::StopTts), "disable stops TTS");
    require(has(effects, EffectKind::StopListening), "disable stops listening");
    require_state(core, CompanionState::IdleVisible, "disable lands idle-visible");
    require(!core.voice_active(), "disable clears voice");

    // Live epoch: disable also stops the epoch.
    BehaviourCore live = landed();
    live.handle(CompanionEvent::live_session_started());
    const auto live_effects = live.handle(CompanionEvent::voice_disabled());
    require(has(live_effects, EffectKind::StopLiveSession),
            "disable stops the live session");
    require(!live.live_active(), "disable clears live");

    // Idle: no-op, no spurious effects.
    BehaviourCore idle = landed();
    const auto idle_effects = idle.handle(CompanionEvent::voice_disabled());
    require(idle_effects.empty(), "disable while idle is a no-op");
}

} // namespace

int main() {
    test_enable_gateway_lifecycle();
    test_open_close_and_text_turn();
    test_reply_arrives_while_widget_closed();
    test_voice_reply_speaks_after_widget_closed();
    test_typed_reply_during_live_epoch_stamps_standard();
    test_live_session_lifecycle();
    test_hidden_submit_is_implicit_open();
    test_quiet_handshake_no_reply_then_exit_nudge();
    test_quiet_handshake_urgent_round1_surfaces_on_exit();
    test_quiet_cancellation_race();
    test_no_reply_token_matching();
    test_voice_happy_path_and_mute();
    test_silence_aborts();
    test_mute_exactness_during_speaking();
    test_reflex_matcher_units();
    test_wait_reflex_flow();
    test_new_session_reflex_flow();
    test_annotation_hold_voice_path();
    test_annotation_batch_and_generation();
    test_annotation_esc_and_typed_paths();
    test_proactive_cards_and_quiet_queue();
    test_compaction_renewal_threshold();
    test_voice_capture_failed_exits_voice();
    test_wake_and_close_interpretations();
    test_proactivity_paused_event();
    test_panel_presented_event();
    test_token_routing_drops_stale_and_duplicates();
    test_quiet_exit_before_no_reply_not_parked();
    test_quiet_during_voice_turn();
    test_empty_text_guards();
    test_annotation_teardown_on_exits();
    test_quiet_reset_on_disable();
    test_close_during_voice_thinking_teardown();
    test_new_session_from_speaking_and_renewal_gating();
    test_compaction_renewal_rearm_and_clamp();
    test_disable_cancels_outstanding_turns();
    test_voice_disabled_exits_voice();
    test_quiet_gates_surfacing_paths();
    test_interim_after_hold_no_rearm();
    test_empty_token_annotation_flushes();
    test_annotation_discard_nonvoice_close();
    test_nudging_annotation_teardown();
    test_user_requested_new_session();
    test_failed_completion_paths();

    std::cout << "Companion BehaviourCore tests passed (" << g_checks << " checks)\n";
    return 0;
}
