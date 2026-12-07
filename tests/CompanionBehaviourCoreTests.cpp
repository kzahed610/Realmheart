#include "services/companion/BehaviourCore.hpp"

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

BehaviourCore thinking_core() {
    BehaviourCore core = visible_core();
    core.handle(CompanionEvent::prompt_submit_requested("hello there"));
    return core;
}

BehaviourCore speaking_core() {
    BehaviourCore core = listening_core();
    core.handle(CompanionEvent::speech_final("hello there"));
    core.handle(CompanionEvent::reply_completed("an answer"));
    return core;
}

// Drives a fresh core into QuietHeld/AwaitingHiddenReply and returns the
// hidden turn token core-side (captured from the SendHiddenTurn effect).
std::string quiet_held_core(BehaviourCore& core) {
    core = thinking_core();
    core.handle(CompanionEvent::quiet_context_changed(true, QuietReason::Fullscreen));
    const auto effects = core.handle(CompanionEvent::reply_completed("the withheld reply"));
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

    effects = core.handle(CompanionEvent::reply_delta("an "));
    require_state(core, CompanionState::Thinking, "delta keeps thinking");
    require(has(effects, EffectKind::ReplyDelta), "delta passthrough effect");

    effects = core.handle(CompanionEvent::reply_completed("an answer"));
    require_state(core, CompanionState::IdleVisible, "reply completes to visible");
    require(has(effects, EffectKind::ShowWidget), "reply auto-open effect");

    effects = core.handle(CompanionEvent::user_closed_widget());
    require_state(core, CompanionState::IdleHidden, "close hides");
    require(has(effects, EffectKind::HideWidget), "close hide effect");
}

void test_reply_arrives_while_widget_closed() {
    BehaviourCore core = thinking_core();
    core.handle(CompanionEvent::user_closed_widget());
    require_state(core, CompanionState::IdleHidden, "closed mid-think");
    const auto effects = core.handle(CompanionEvent::reply_completed("late answer"));
    require_state(core, CompanionState::IdleVisible, "background reply auto-opens (§3.2)");
    require(has(effects, EffectKind::ShowWidget), "background reply shows widget");
}

void test_quiet_handshake_no_reply_then_exit_nudge() {
    BehaviourCore core;
    const std::string hidden_token = quiet_held_core(core);
    require_state(core, CompanionState::QuietHeld, "quiet reply held");
    require(!hidden_token.empty(), "hidden turn token captured");

    // Round 1: model stays silent.
    auto effects = core.handle(CompanionEvent::reply_completed("NO_REPLY"));
    require_state(core, CompanionState::QuietHeld, "NO_REPLY keeps held");
    require(!has(effects, EffectKind::ShowWidget), "NO_REPLY shows nothing");

    // Quiet exit: second hidden turn asks for the nudge.
    effects = core.handle(CompanionEvent::quiet_context_changed(false, QuietReason::None));
    require_state(core, CompanionState::QuietHeld, "still held during nudge generation");
    const Effect* round2 = find_kind(effects, EffectKind::SendHiddenTurn);
    require(round2 != nullptr, "quiet exit sends round-2 hidden turn");
    require(round2 != nullptr && round2->token != hidden_token, "round-2 has its own token");

    effects = core.handle(CompanionEvent::reply_completed("the nudge text"));
    require_state(core, CompanionState::Nudging, "nudge surfaces");
    require(has(effects, EffectKind::ShowWidget), "nudge auto-opens");
    const Effect* nudge = find_kind(effects, EffectKind::PresentNudge);
    require(nudge != nullptr && nudge->text == "the nudge text", "nudge text presented");

    core.handle(CompanionEvent::user_opened_widget());
    require_state(core, CompanionState::IdleVisible, "opening nudging widget acknowledges");
}

void test_quiet_handshake_urgent_round1_surfaces_on_exit() {
    BehaviourCore core;
    quiet_held_core(core);
    auto effects = core.handle(CompanionEvent::reply_completed("urgent: look now"));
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
    quiet_held_core(calm);
    calm.handle(CompanionEvent::reply_completed("NO_REPLY"));
    const auto calm_effects = calm.handle(CompanionEvent::user_opened_widget());
    require_state(calm, CompanionState::IdleVisible, "open after NO_REPLY");
    require(!has(calm_effects, EffectKind::CancelPrompt), "no generation to cancel after NO_REPLY");
}

void test_no_reply_token_matching() {
    BehaviourCore core;
    quiet_held_core(core);
    core.handle(CompanionEvent::reply_completed("  NO_REPLY  "));
    require_state(core, CompanionState::QuietHeld, "padded NO_REPLY still counts as NO_REPLY");
    // Quiet exit now asks round 2; a punctuated token is nudge text, not NO_REPLY.
    core.handle(CompanionEvent::quiet_context_changed(false, QuietReason::None));
    const auto effects = core.handle(CompanionEvent::reply_completed("NO_REPLY."));
    require_state(core, CompanionState::Nudging, "punctuated token is nudge text (exact match only)");
    require(has(effects, EffectKind::PresentNudge), "punctuated token presented as nudge");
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
    require(wake_timer != nullptr && wake_timer->timeout_ms == 5000, "silence-after-wake default 5s");

    effects = core.handle(CompanionEvent::speech_interim("hel"));
    require_state(core, CompanionState::Listening, "interim keeps listening");
    require(has(effects, EffectKind::ShowSubtitle), "interim subtitle effect");

    effects = core.handle(CompanionEvent::speech_final("hello there"));
    require_state(core, CompanionState::Thinking, "final transcript submits");
    require(has(effects, EffectKind::SendPrompt), "voice final sends prompt");

    effects = core.handle(CompanionEvent::reply_completed("an answer"));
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
    BehaviourCore core = listening_core();
    auto effects = core.handle(CompanionEvent::timeout_fired(TimeoutKind::SilenceAfterWake));
    require_state(core, CompanionState::IdleVisible, "post-wake silence aborts voice");
    require(!core.voice_active(), "silence abort clears voice");
    require(has(effects, EffectKind::StopListening), "silence abort stops listening");
    require(!has(effects, EffectKind::SendPrompt), "silence abort makes no LLM call");

    BehaviourCore follow = speaking_core();
    follow.handle(CompanionEvent::tts_playback_finished());
    require_state(follow, CompanionState::Listening, "follow-up listening after playback");
    follow.handle(CompanionEvent::timeout_fired(TimeoutKind::FollowupSilence));
    require_state(follow, CompanionState::IdleVisible, "follow-up silence exits voice");
    require(!follow.voice_active(), "follow-up silence clears voice");

    // Stale timeout after speech started must not abort.
    BehaviourCore talked = listening_core();
    talked.handle(CompanionEvent::speech_interim("starting to talk"));
    talked.handle(CompanionEvent::timeout_fired(TimeoutKind::SilenceAfterWake));
    require_state(talked, CompanionState::Listening, "stale wake timeout ignored after speech");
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
    require(matcher.match("make a new session please") == ReflexAction::None,
            "new-session sentence with extra words does not match");
    require(matcher.match("explain the new session feature") == ReflexAction::None,
            "mentioning new session does not match");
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
}

void test_annotation_hold_voice_path() {
    BehaviourCore core = listening_core();
    core.handle(CompanionEvent::annotation_mark_started());
    auto effects = core.handle(CompanionEvent::speech_final("explain this"));
    require_state(core, CompanionState::Listening, "held send does not submit yet");
    require(!has(effects, EffectKind::SendPrompt), "send held while marking");
    const Effect* status = find_kind(effects, EffectKind::SendHeldStatus);
    require(status != nullptr && status->text == "Waiting for you to mark before thinking",
            "held status wording (§5.2)");

    effects = core.handle(CompanionEvent::annotation_completed("att-1"));
    require_state(core, CompanionState::Thinking, "completed mark releases the held send");
    const Effect* send = find_kind(effects, EffectKind::SendPrompt);
    require(send != nullptr && send->text == "explain this", "held text sent after mark");
    require(send != nullptr && send->attachments.size() == 1 && send->attachments[0] == "att-1",
            "mark attachment rides the held send");
}

void test_annotation_esc_and_typed_paths() {
    // ESC resolves the hold: send proceeds without the cancelled mark.
    BehaviourCore core = listening_core();
    core.handle(CompanionEvent::annotation_mark_started());
    core.handle(CompanionEvent::speech_final("explain this"));
    auto effects = core.handle(CompanionEvent::annotation_cancelled());
    require_state(core, CompanionState::Thinking, "ESC releases the held send");
    const Effect* send = find_kind(effects, EffectKind::SendPrompt);
    require(send != nullptr && send->attachments.empty(), "ESC sends without the cancelled mark");

    // Typed path: submit while marking holds in IdleVisible.
    BehaviourCore typed = visible_core();
    typed.handle(CompanionEvent::annotation_mark_started());
    effects = typed.handle(CompanionEvent::prompt_submit_requested("typed question"));
    require_state(typed, CompanionState::IdleVisible, "typed submit held while marking");
    require(has(effects, EffectKind::SendHeldStatus), "typed hold shows waiting status");
    effects = typed.handle(CompanionEvent::annotation_completed("att-9"));
    require_state(typed, CompanionState::Thinking, "typed hold releases on mark completion");
    send = find_kind(effects, EffectKind::SendPrompt);
    require(send != nullptr && send->attachments.size() == 1 && send->attachments[0] == "att-9",
            "typed send carries the mark");

    // Mark completed before any text: attachment waits for the next send.
    BehaviourCore early = listening_core();
    early.handle(CompanionEvent::annotation_mark_started());
    early.handle(CompanionEvent::annotation_completed("att-early"));
    effects = early.handle(CompanionEvent::speech_final("what is this"));
    send = find_kind(effects, EffectKind::SendPrompt);
    require(send != nullptr && send->attachments.size() == 1 && send->attachments[0] == "att-early",
            "early mark attaches to the next send");
}

void test_telemetry_seam_and_proactive_cards() {
    BehaviourCore core = landed();
    auto effects = core.handle(CompanionEvent::telemetry_notice("t-1", "ignored signal", false));
    require_state(core, CompanionState::IdleHidden, "ignored telemetry changes nothing");
    require(effects.empty(), "ignored telemetry emits nothing");

    effects = core.handle(CompanionEvent::telemetry_notice("t-2", "fan is loud", true));
    require(has(effects, EffectKind::PresentInboxCard), "surfaced telemetry presents a card");
    require_state(core, CompanionState::IdleHidden, "plain card does not open the widget");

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

void test_compaction_renewal_threshold() {
    BehaviourCore core = landed();
    auto effects = core.handle(CompanionEvent::compaction_count_observed(2));
    require(!has(effects, EffectKind::RecommendSessionRenewal), "below threshold stays quiet");
    effects = core.handle(CompanionEvent::compaction_count_observed(3));
    require(has(effects, EffectKind::RecommendSessionRenewal), "third compaction recommends renewal");
    effects = core.handle(CompanionEvent::compaction_count_observed(4));
    require(!has(effects, EffectKind::RecommendSessionRenewal), "recommendation fires once");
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

} // namespace

int main() {
    test_enable_gateway_lifecycle();
    test_open_close_and_text_turn();
    test_reply_arrives_while_widget_closed();
    test_quiet_handshake_no_reply_then_exit_nudge();
    test_quiet_handshake_urgent_round1_surfaces_on_exit();
    test_quiet_cancellation_race();
    test_no_reply_token_matching();
    test_voice_happy_path_and_mute();
    test_silence_aborts();
    test_mute_exactness_during_speaking();
    test_reflex_matcher_units();
    test_new_session_reflex_flow();
    test_annotation_hold_voice_path();
    test_annotation_esc_and_typed_paths();
    test_telemetry_seam_and_proactive_cards();
    test_compaction_renewal_threshold();
    test_wake_and_close_interpretations();

    std::cout << "Companion BehaviourCore tests passed (" << g_checks << " checks)\n";
    return 0;
}
