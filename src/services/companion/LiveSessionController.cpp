#include "services/companion/LiveSessionController.hpp"

#include <glib.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace realmheart::services::companion {
namespace {

using JsonObject = JsonValue::Object;

[[nodiscard]] std::string collapse_ws(const std::string& text) {
    std::istringstream in(text);
    std::ostringstream out;
    std::string word;
    bool first = true;
    while (in >> word) {
        if (!first) {
            out << ' ';
        }
        out << word;
        first = false;
    }
    return out.str();
}

[[nodiscard]] std::vector<std::string> split_sentences(const std::string& text) {
    std::vector<std::string> sentences;
    std::string current;
    for (std::size_t i = 0; i < text.size(); ++i) {
        current.push_back(text[i]);
        const char c = text[i];
        if ((c == '.' || c == '!' || c == '?') &&
            (i + 1 >= text.size() || text[i + 1] == ' ')) {
            const std::string trimmed = collapse_ws(current);
            if (!trimmed.empty()) {
                sentences.push_back(trimmed);
            }
            current.clear();
            while (i + 1 < text.size() && text[i + 1] == ' ') {
                ++i;
            }
        }
    }
    const std::string tail = collapse_ws(current);
    if (!tail.empty()) {
        sentences.push_back(tail);
    }
    return sentences;
}

[[nodiscard]] std::size_t word_count(const std::string& text) {
    std::istringstream in(text);
    std::size_t count = 0;
    std::string word;
    while (in >> word) {
        ++count;
    }
    return count;
}

[[nodiscard]] std::string json_string_field(const JsonValue& object, const char* key) {
    const JsonValue* field = object.find(key);
    return field != nullptr ? field->as_string() : std::string{};
}

// Stable text fingerprint (FNV-1a 64) for watermark fallback compare.
[[nodiscard]] std::string fnv1a_hex(const std::string& text) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (const unsigned char c : text) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << hash;
    return out.str();
}

// Foreign-final silence check (mirrors the widget's NO_REPLY rule):
// empty/whitespace or a bare "no_reply" marker never surfaces.
[[nodiscard]] bool is_silent_live_final(const std::string& text) {
    std::size_t begin = 0;
    while (begin < text.size() &&
           std::isspace(static_cast<unsigned char>(text[begin])) != 0) {
        ++begin;
    }
    std::size_t end = text.size();
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(text[end - 1])) != 0) {
        --end;
    }
    if (end > begin && (text[end - 1] == '.' || text[end - 1] == '!' || text[end - 1] == '?')) {
        --end;
    }
    if (begin >= end) {
        return true;
    }
    std::string normalized = text.substr(begin, end - begin);
    for (char& ch : normalized) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return normalized == "no_reply";
}

[[nodiscard]] JsonValue object_of(std::initializer_list<std::pair<std::string, JsonValue>> items) {
    JsonObject object;
    for (auto& [key, value] : items) {
        object.emplace_back(key, std::move(value));
    }
    return JsonValue(std::move(object));
}

} // namespace

std::string live_clean_spoken_reply(const std::string& text) {
    // Relay marker (owner 2026-12-31): [[RELAY-ANSWER]] is consumed by
    // the widget's alert framing; never let it reach speech on any
    // cleaned path (delegation relays, foreign finals).
    std::string marked = text;
    {
        const std::string marker = "[[RELAY-ANSWER]]";
        std::size_t pos = 0;
        while ((pos = marked.find(marker, pos)) != std::string::npos) {
            marked.erase(pos, marker.size());
        }
    }
    std::string stripped;
    stripped.reserve(marked.size());
    for (const char c : marked) {
        if (c == '`' || c == '*') {
            continue;
        }
        stripped.push_back(c);
    }
    // Drop leading markdown markers per line (#, >, -, +).
    std::string cleaned;
    std::istringstream lines(stripped);
    std::string line;
    while (std::getline(lines, line)) {
        std::size_t begin = 0;
        while (begin < line.size() && line[begin] == ' ') {
            ++begin;
        }
        if (begin < line.size() &&
            (line[begin] == '#' || line[begin] == '>' || line[begin] == '-' ||
             line[begin] == '+')) {
            ++begin;
            while (begin < line.size() && line[begin] == ' ') {
                ++begin;
            }
        }
        cleaned += line.substr(begin);
        cleaned.push_back('\n');
    }
    cleaned = collapse_ws(cleaned);
    // Relay safety bound (owner 2026-12-29): the LIVE agent is
    // instructed to keep replies under 300 words (frame guidance), so
    // this cap should never bind in normal operation — it exists only
    // so an agent that ignores the budget cannot dump unbounded text
    // into the live context/TPM window in one turn. Legitimately long
    // explanations pass through whole.
    if (word_count(cleaned) <= 2000) {
        return cleaned;
    }
    const std::vector<std::string> sentences = split_sentences(cleaned);
    std::string kept;
    std::size_t kept_words = 0;
    for (const std::string& sentence : sentences) {
        const std::size_t words = word_count(sentence);
        if (!kept.empty() && kept_words + words > 1800) {
            break;
        }
        if (kept.empty() && words > 1800) {
            std::istringstream in(sentence);
            std::string word;
            std::size_t taken = 0;
            while (taken < 1800 && (in >> word)) {
                if (!kept.empty()) {
                    kept.push_back(' ');
                }
                kept += word;
                ++taken;
            }
            kept += "…";
            break;
        }
        if (!kept.empty()) {
            kept.push_back(' ');
        }
        kept += sentence;
        kept_words += words;
    }
    // No chat surface exists in live mode (owner 2026-12-26): never
    // refer the user to one.
    std::string out = kept + " That's the short version.";
    if (!sentences.empty() && sentences.back().ends_with('?') &&
        kept.find(sentences.back()) == std::string::npos) {
        out += " " + sentences.back();
    }
    return out;
}

LiveSessionController::LiveSessionController(LiveControllerConfig config, Callback callback)
    : config_(std::move(config)), callback_(std::move(callback)) {
    worker_ = std::thread([this] { worker_loop(); });
}

LiveSessionController::~LiveSessionController() {
    shutdown();
    if (worker_.joinable()) {
        worker_.join();
    }
}

void LiveSessionController::enqueue(Command command) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutdown_) {
            return;
        }
        commands_.push_back(std::move(command));
    }
    cv_.notify_all();
}

void LiveSessionController::start_epoch(std::vector<LiveSeedTurn> seed_turns) {
    Command command;
    command.kind = Command::Kind::Start;
    command.seed_turns = std::move(seed_turns);
    enqueue(std::move(command));
}

void LiveSessionController::stop_epoch() {
    Command command;
    command.kind = Command::Kind::Stop;
    enqueue(std::move(command));
}

void LiveSessionController::send_audio(std::vector<std::uint8_t> pcm16) {
    Command command;
    command.kind = Command::Kind::Audio;
    command.audio = std::move(pcm16);
    enqueue(std::move(command));
}

void LiveSessionController::send_text_turn(std::string text) {
    Command command;
    command.kind = Command::Kind::TextTurn;
    command.text = std::move(text);
    enqueue(std::move(command));
}

void LiveSessionController::send_client_note(std::string text) {
    Command command;
    command.kind = Command::Kind::ClientNote;
    command.text = std::move(text);
    enqueue(std::move(command));
}

void LiveSessionController::rotate_bridge_session() {
    Command command;
    command.kind = Command::Kind::RotateBridge;
    enqueue(std::move(command));
}

void LiveSessionController::set_workspace_context(std::string line) {
    Command command;
    command.kind = Command::Kind::WorkspaceContext;
    command.text = std::move(line);
    enqueue(std::move(command));
}

std::string LiveSessionController::workspace_segment() const {
    if (workspace_context_.empty()) {
        return {};
    }
    return " Desktop now: " + workspace_context_ + ".";
}

void LiveSessionController::submit_hidden_alert(std::string text) {
    Command command;
    command.kind = Command::Kind::HiddenAlert;
    command.text = std::move(text);
    enqueue(std::move(command));
}

void LiveSessionController::ensure_bridge_watch() {
    Command command;
    command.kind = Command::Kind::EnsureBridgeWatch;
    enqueue(std::move(command));
}

// Rotation primer (owner 2026-12-31): session.create alone leaves a
// bound-but-never-prompted LIVE-N that does not surface in Hermes
// session lists (owner-hit repeatedly: "New Session does not create
// LIVE-N"). Submit one hidden initialization prompt into the fresh
// session; the agent's exact marker reply proves the session exists,
// gives it transcript content, and is swallowed here (owned
// completion) — never relayed to the live model or spoken. Worker
// thread only.
void LiveSessionController::submit_session_primer() {
    if (bridge_ == nullptr || !bridge_->connected() ||
        bridge_->session_id().empty() || delegation_.has_value() ||
        !active_alert_token_.empty() || !active_primer_token_.empty()) {
        return;
    }
    const std::string token = "live-primer-" + std::to_string(++primer_seq_);
    const std::string prompt =
        "[System — session initialization (hidden, automated). This is a "
        "freshly created LIVE delegation session for the user's voice "
        "assistant. Do not use any tools and do not address the user. "
        "Reply with ONLY this exact line, nothing else: "
        "NEW SESSION CREATED FOR LIVE DELEGATIONS]";
    // Register before the RPC (fast completions settle during submit).
    active_primer_token_ = token;
    const auto outcome =
        bridge_->submit_prompt(token, prompt, prompt, true, {}, "", "");
    if (!outcome.ok) {
        active_primer_token_.clear();
        g_warning("companion live bridge: session primer submit failed: %s",
                  outcome.error.c_str());
        return;
    }
    if (!outcome.settled_during_submit) {
        active_primer_admission_ = outcome.admission_id;
    }
}

void LiveSessionController::cancel_session_primer() {
    const std::string admission = active_primer_admission_;
    active_primer_token_.clear();
    active_primer_admission_.clear();
    if (!admission.empty() && bridge_ != nullptr) {
        std::string ignored;
        (void)bridge_->cancel_prompt(admission, ignored);
    }
}

void LiveSessionController::flush_pending_alert() {
    if (!pending_alert_text_.empty() && !delegation_.has_value()) {
        std::string text = std::move(pending_alert_text_);
        pending_alert_text_.clear();
        submit_alert_now(text);
    }
}

void LiveSessionController::submit_alert_now(const std::string& text) {
    LiveControllerEvent out;
    out.kind = LiveControllerEvent::Kind::ProactiveAlertReady;
    out.request_text = text;
    // Idle submission allowed (owner-hit 2026-12-31): boot/onboarding/
    // escalate packets are phrased by the agent BEFORE any live epoch
    // starts — the widget starts the epoch only when this reply lands
    // (ProactiveAlertReady with text). Previously the epoch started at
    // delivery time and the mic opened on a context-less model while
    // the agent was still working.
    if (bridge_ == nullptr) {
        emit(std::move(out)); // empty text: widget falls back to HOME delivery
        return;
    }
    std::string error;
    if (!ensure_bridge(error)) {
        emit(std::move(out));
        return;
    }
    const std::string token = "live-alert-" + std::to_string(++alert_seq_);
    active_alert_token_ = token;
    active_alert_text_ = text;
    std::string voice_context =
        "[Live voice session: the user is speaking with a live voice model "
        "that relays requests to you via ask_hermes. Reply in complete plain "
        "spoken prose (no markdown, tables, lists, symbols or URLs), under "
        "300 words; use the companion panel tool for anything visual. "
        "You are the LIVE agent and NOT speaking to the user: your "
        "reply is read aloud (paraphrased) by a separate voice model \u2014 "
        "just return the message for it to speak; do not address the "
        "user yourself or use alert/card tools for this reply." +
        live_transcript_pointer(false) + workspace_segment() + "]";
    voice_context +=
        " Write for the ear only: your reply will be spoken aloud to a "
        "user who cannot see any screen or text. Never write visual "
        "references (\"take a look\", \"as shown\", \"above/below\", "
        "\"here's the draft\") and never read file paths, URLs or lists "
        "verbatim; phrase everything as direct speech.";
    {
        const std::size_t budget =
            voice_context.size() + 1 < 6000 ? 6000 - voice_context.size() - 1 : 0;
        const std::string tail = context_tail(budget);
        if (!tail.empty()) {
            voice_context += "\n" + tail;
        }
    }
    const std::string prompt =
        "[System — proactive alert. The user has NOT been told yet; reply "
        "with a message suitable to be spoken to the user by a voice "
        "assistant (it will be paraphrased when spoken; write complete plain "
        "spoken prose under 300 words and include key details/IDs for "
        "follow-ups. Reply with ONLY that message \u2014 no process "
        "narration, no internal ids or tool details. If your reply asks "
        "the user a question they are expected to answer (onboarding / "
        "setup flows), end the reply with a separate final line "
        "containing only [[RELAY-ANSWER]] — the voice layer strips that "
        "marker and instructs the live model to relay the user's answer "
        "back to you via ask_hermes. Omit the marker otherwise.)\nAlert: " +
        text;
    const auto outcome =
        bridge_->submit_prompt(token, prompt, prompt, true, {}, "voice-live", voice_context);
    if (!outcome.ok) {
        active_alert_token_.clear();
        active_alert_admission_.clear();
        active_alert_text_.clear();
        alert_in_flight_.store(false);
        if (outcome.error.find("already outstanding") == std::string::npos &&
            bridge_ != nullptr) {
            bridge_->disconnect(); // dead connection: next ensure rebinds
        }
        if (outcome.error.find("already outstanding") != std::string::npos) {
            // Another turn (rotation primer / delegation / newer alert)
            // holds the bridge slot. Queue instead of failing: an
            // empty ready here would make the widget HOME-requeue this
            // packet while the LIVE lane owns it (duplicate-delivery
            // vector, owner-hit 2026-12-31). Flushed on slot-free
            // completions (delegation finish / primer settle / alert
            // settle); a newer alert supersedes this queued slot.
            pending_alert_text_ = text;
            return;
        }
        emit(std::move(out));
        return;
    }
    if (!outcome.settled_during_submit) {
        active_alert_admission_ = outcome.admission_id;
        alert_in_flight_.store(true);
    }
}

void LiveSessionController::ensure_foreign_watermark_loaded() {
    if (foreign_watermark_loaded_) {
        return;
    }
    foreign_watermark_loaded_ = true;
    if (config_.live_store_dir.empty()) {
        return;
    }
    const std::filesystem::path path =
        std::filesystem::path(config_.live_store_dir) / "foreign-live-watermark.json";
    std::ifstream in(path);
    if (!in) {
        return;
    }
    const std::string text{std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>()};
    std::string error;
    const auto parsed = JsonValue::parse(text, &error);
    if (!parsed.has_value() || !parsed->is_object()) {
        return;
    }
    const JsonValue* sessions = parsed->find("sessions");
    if (sessions == nullptr || !sessions->is_object() || sessions->as_object() == nullptr) {
        return;
    }
    for (const auto& [session_id, value] : *sessions->as_object()) {
        if (session_id.empty() || !value.is_object()) {
            continue;
        }
        ForeignWatermark wm;
        wm.admission_id = json_string_field(value, "admission_id");
        wm.replay_epoch = json_string_field(value, "replay_epoch");
        const JsonValue* seq = value.find("seq");
        wm.seq = seq != nullptr && seq->is_number() ? seq->as_int(-1) : -1;
        const JsonValue* row = value.find("final_row_id");
        wm.final_row_id = row != nullptr && row->is_number() ? row->as_int(0) : 0;
        wm.text_hash = json_string_field(value, "text_hash");
        const JsonValue* baseline = value.find("baseline_pending");
        wm.baseline_pending = baseline != nullptr && baseline->as_bool(false);
        if (const JsonValue* seen = value.find("seen_admissions");
            seen != nullptr && seen->as_array() != nullptr) {
            for (const JsonValue& item : *seen->as_array()) {
                if (item.is_string() && !item.as_string().empty()) {
                    wm.seen_admissions.push_back(item.as_string());
                }
            }
        }
        foreign_watermarks_[session_id] = std::move(wm);
    }
}

void LiveSessionController::save_foreign_watermarks() {
    if (config_.live_store_dir.empty()) {
        return;
    }
    while (foreign_watermarks_.size() > 16) {
        foreign_watermarks_.erase(foreign_watermarks_.begin());
    }
    JsonObject sessions;
    for (const auto& [session_id, wm] : foreign_watermarks_) {
        JsonObject obj;
        obj.emplace_back("admission_id", JsonValue(wm.admission_id));
        obj.emplace_back("replay_epoch", JsonValue(wm.replay_epoch));
        obj.emplace_back("seq", JsonValue(wm.seq));
        obj.emplace_back("final_row_id", JsonValue(wm.final_row_id));
        obj.emplace_back("text_hash", JsonValue(wm.text_hash));
        obj.emplace_back("baseline_pending", JsonValue(wm.baseline_pending));
        JsonValue::Array seen;
        for (const std::string& admission : wm.seen_admissions) {
            seen.emplace_back(admission);
        }
        obj.emplace_back("seen_admissions", JsonValue(std::move(seen)));
        sessions.emplace_back(session_id, JsonValue(std::move(obj)));
    }
    JsonObject root;
    root.emplace_back("sessions", JsonValue(std::move(sessions)));
    const std::filesystem::path dir(config_.live_store_dir);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return;
    }
    const std::filesystem::path target = dir / "foreign-live-watermark.json";
    const std::filesystem::path tmp = dir / "foreign-live-watermark.json.tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) {
            return;
        }
        out << JsonValue(std::move(root)).dump() << '\n';
        if (!out) {
            std::filesystem::remove(tmp, ec);
            return;
        }
    }
    std::filesystem::rename(tmp, target, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
    }
}

LiveSessionController::ForeignWatermark& LiveSessionController::foreign_watermark_for(
    const std::string& session_id) {
    ensure_foreign_watermark_loaded();
    return foreign_watermarks_[session_id];
}

void LiveSessionController::prime_foreign_watermark() {
    if (bridge_ == nullptr) {
        return;
    }
    const std::string session_id = bridge_->session_id();
    if (session_id.empty() || foreign_primed_sessions_.contains(session_id)) {
        return;
    }
    foreign_primed_sessions_.insert(session_id);
    ForeignWatermark& wm = foreign_watermark_for(session_id);
    const long long seed_row = bridge_->seeded_last_assistant_row_id();
    if (seed_row > wm.final_row_id) {
        wm.final_row_id = seed_row;
    }
    if (wm.text_hash.empty() && !bridge_->seeded_last_assistant_text().empty()) {
        wm.text_hash = fnv1a_hex(bridge_->seeded_last_assistant_text());
    }
    if ((seed_row > 0 || !bridge_->seeded_last_assistant_text().empty()) &&
        wm.admission_id.empty() && wm.seq < 0) {
        wm.baseline_pending = true;
    }
}

void LiveSessionController::observe_owned_completion(const BridgeEvent& event) {
    prime_foreign_watermark();
    const std::string session_id =
        !event.session_id.empty() ? event.session_id
                                  : (bridge_ != nullptr ? bridge_->session_id() : std::string{});
    if (session_id.empty()) {
        return;
    }
    ForeignWatermark& wm = foreign_watermark_for(session_id);
    if (event.final_row_id > wm.final_row_id) {
        wm.final_row_id = event.final_row_id;
    }
    if (event.seq >= 0 && (event.replay_epoch != wm.replay_epoch || event.seq >= wm.seq)) {
        wm.seq = event.seq;
        wm.replay_epoch = event.replay_epoch;
    }
    if (!event.admission_id.empty()) {
        wm.admission_id = event.admission_id;
        if (std::find(wm.seen_admissions.begin(), wm.seen_admissions.end(),
                      event.admission_id) == wm.seen_admissions.end()) {
            wm.seen_admissions.push_back(event.admission_id);
            while (wm.seen_admissions.size() > 64) {
                wm.seen_admissions.pop_front();
            }
        }
    }
    if (!event.text.empty()) {
        wm.text_hash = fnv1a_hex(event.text);
    }
    wm.baseline_pending = false;
    save_foreign_watermarks();
}

bool LiveSessionController::accept_foreign_completion(const BridgeEvent& event) {
    prime_foreign_watermark();
    const std::string session_id =
        !event.session_id.empty() ? event.session_id
                                  : (bridge_ != nullptr ? bridge_->session_id() : std::string{});
    if (session_id.empty()) {
        return false;
    }
    ForeignWatermark& wm = foreign_watermark_for(session_id);
    const std::string hash = fnv1a_hex(event.text);
    bool have_criterion = true;
    bool accept = false;
    if (event.final_row_id > 0) {
        accept = event.final_row_id > wm.final_row_id;
    } else if (wm.baseline_pending && !wm.text_hash.empty() && hash == wm.text_hash) {
        // Replay of the seeded latest row without a row address: swallow
        // exactly this sighting, then clear the baseline.
        accept = false;
    } else if (event.seq >= 0 && !event.replay_epoch.empty() && wm.seq >= 0 &&
               event.replay_epoch == wm.replay_epoch) {
        accept = event.seq > wm.seq;
    } else if (!event.admission_id.empty()) {
        accept = wm.admission_id != event.admission_id &&
                 std::find(wm.seen_admissions.begin(), wm.seen_admissions.end(),
                           event.admission_id) == wm.seen_admissions.end();
    } else if (!wm.text_hash.empty()) {
        accept = hash != wm.text_hash;
    } else {
        have_criterion = false;
        accept = true;
    }
    (void)have_criterion;
    if (!accept) {
        if (!event.admission_id.empty() &&
            std::find(wm.seen_admissions.begin(), wm.seen_admissions.end(),
                      event.admission_id) == wm.seen_admissions.end()) {
            wm.seen_admissions.push_back(event.admission_id);
            while (wm.seen_admissions.size() > 64) {
                wm.seen_admissions.pop_front();
            }
        }
        if (event.final_row_id == 0 && event.seq >= 0 &&
            (wm.seq < 0 || event.seq > wm.seq)) {
            wm.seq = event.seq;
            wm.replay_epoch = event.replay_epoch;
        }
        wm.baseline_pending = false;
        save_foreign_watermarks();
        g_message("companion live: foreign final suppressed (stale/duplicate) "
                  "admission=%s row=%lld seq=%lld",
                  event.admission_id.c_str(), event.final_row_id, event.seq);
        return false;
    }
    if (event.final_row_id > wm.final_row_id) {
        wm.final_row_id = event.final_row_id;
    }
    if (event.seq >= 0 && (event.replay_epoch != wm.replay_epoch || event.seq >= wm.seq)) {
        wm.seq = event.seq;
        wm.replay_epoch = event.replay_epoch;
    }
    if (!event.admission_id.empty()) {
        wm.admission_id = event.admission_id;
        if (std::find(wm.seen_admissions.begin(), wm.seen_admissions.end(),
                      event.admission_id) == wm.seen_admissions.end()) {
            wm.seen_admissions.push_back(event.admission_id);
            while (wm.seen_admissions.size() > 64) {
                wm.seen_admissions.pop_front();
            }
        }
    }
    wm.text_hash = hash;
    wm.baseline_pending = false;
    save_foreign_watermarks();
    return true;
}

void LiveSessionController::request_rotation() {
    Command command;
    command.kind = Command::Kind::Rotate;
    enqueue(std::move(command));
}

void LiveSessionController::cancel_delegation() {
    Command command;
    command.kind = Command::Kind::CancelDelegation;
    enqueue(std::move(command));
}

void LiveSessionController::shutdown() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutdown_) {
            return;
        }
        shutdown_ = true;
        Command command;
        command.kind = Command::Kind::Shutdown;
        commands_.push_back(std::move(command));
    }
    cv_.notify_all();
}

void LiveSessionController::emit(LiveControllerEvent event) {
    if (callback_) {
        callback_(event);
    }
}

std::string LiveSessionController::live_transcript_pointer(bool full_guidance) const {
    if (config_.live_store_dir.empty()) {
        return {};
    }
    const std::string transcript = config_.live_store_dir + "/transcript.jsonl";
    if (!full_guidance) {
        return " Full live conversation transcript: " + transcript +
               " \u2014 read the recent tail on EVERY delegation before "
               "acting; if this request conflicts with, truncates or "
               "inverts what the user actually said there, the "
               "transcript wins over the delegated wording.";
    }
    // Primer guidance (owner design 2026-12-28): the LIVE session holds
    // no small talk, so the record store is the only full context. The
    // agent reads on demand (summary first, transcript tail/search for
    // detail) instead of the controller stuffing growing history into
    // the capped voice_context frame on every delegation.
    return " Full live conversation (including small talk that never reaches this "
           "session) is appended as JSONL at " +
           transcript + ", with a distilled summary at " + config_.live_store_dir +
           "/summary.txt \u2014 on EVERY delegation, read the summary first "
           "and skim the recent transcript tail before acting. The "
           "transcript is ground truth for what the user actually said "
           "and wanted (exact names/numbers/decisions and original "
           "wording): if this delegated request conflicts with, "
           "truncates or inverts it, follow the transcript and note "
           "the discrepancy in your reply. Records carry "
           "epoch and delegation_id linking requests to their results; after a "
           "fresh session rotation, older epochs are background only if the user "
           "references them.";
}

void LiveSessionController::append_context(bool from_user, const std::string& fragment) {
    if (fragment.empty()) {
        return;
    }
    if (!recent_.empty() && recent_.back().from_user == from_user) {
        recent_.back().text += fragment;
    } else {
        recent_.push_back(SpokenTurn{from_user, fragment});
    }
    while (recent_.size() > 200) {
        recent_.pop_front();
    }
}

std::string LiveSessionController::context_tail(std::size_t max_chars) const {
    std::vector<std::string> lines;
    std::size_t total = 0;
    for (auto it = recent_.rbegin(); it != recent_.rend(); ++it) {
        std::string line = std::string(it->from_user ? "User: " : "Assistant: ") + it->text;
        if (!lines.empty() && total + 1 + line.size() > max_chars) {
            break;
        }
        if (lines.empty() && line.size() > max_chars) {
            line = line.substr(line.size() - max_chars);
        }
        total += line.size() + 1;
        lines.push_back(std::move(line));
    }
    std::reverse(lines.begin(), lines.end());
    std::string out;
    for (const std::string& line : lines) {
        if (!out.empty()) {
            out.push_back('\n');
        }
        out += line;
    }
    return out;
}

std::vector<LiveSeedTurn> LiveSessionController::reseed_turns() const {
    std::vector<LiveSeedTurn> turns;
    std::size_t remaining = 6000;
    std::vector<LiveSeedTurn> picked;
    for (auto it = recent_.rbegin(); it != recent_.rend(); ++it) {
        const std::size_t cost = live_estimate_tokens(it->text);
        if (cost > remaining) {
            break;
        }
        remaining -= cost;
        picked.push_back(LiveSeedTurn{it->from_user, it->text});
        if (picked.size() >= 24) {
            break;
        }
    }
    std::reverse(picked.begin(), picked.end());
    return picked;
}

bool LiveSessionController::connect_gemini(const std::string& resume_handle,
                                           std::string& error) {
    GeminiLiveConfig gemini_config = config_.gemini;
    gemini_config.resume_handle = resume_handle;
    gemini_ = std::make_unique<GeminiLiveClient>(
        gemini_config, [this](const GeminiLiveEvent& event) { on_gemini_event(event); },
        config_.gemini_transport_factory, config_.gemini_poster);
    return gemini_->mint_and_connect(config_.api_key, error);
}

bool LiveSessionController::ensure_bridge(std::string& error) {
    if (bridge_ != nullptr && bridge_->connected() && !bridge_->session_id().empty()) {
        // Stale-session guard (owner-hit 2026-12-31): the bound session
        // may have been deleted externally (pin removed/replaced while
        // we kept running). Submits then fail against a ghost id and
        // callers fall back to wrong lanes (onboarding packet landed
        // in HOME). The pin file is ground truth: if it is missing or
        // names a different session, drop the stale binding and
        // rebind fresh below.
        if (!config_.bridge.pin_path.empty()) {
            std::string pinned_id;
            std::ifstream pin_in(config_.bridge.pin_path);
            if (pin_in) {
                const std::string text{std::istreambuf_iterator<char>(pin_in),
                                       std::istreambuf_iterator<char>()};
                std::string parse_error;
                if (const auto parsed = JsonValue::parse(text, &parse_error)) {
                    pinned_id = json_string_field(*parsed, "session_id");
                }
            }
            if (pinned_id != bridge_->session_id()) {
                g_warning("companion live bridge: stale bound session %s "
                          "(pin=%s) - rebinding fresh",
                          bridge_->session_id().c_str(),
                          pinned_id.empty() ? "<none>" : pinned_id.c_str());
                bridge_->disconnect();
                last_logged_bridge_session_.clear();
            }
            if (bridge_->connected() && !bridge_->session_id().empty()) {
                // Liveness probe (owner-hit 2026-12-31): after suspend
                // the socket can be a zombie -- connected() stays true
                // while every RPC fails (submits burned 3 retries,
                // packet fell back lanes). Probe session.stats at most
                // every 30s; failure drops to a fresh rebind below.
                const auto now = std::chrono::steady_clock::now();
                if (now - last_bridge_probe_at_ > std::chrono::seconds(30)) {
                    last_bridge_probe_at_ = now;
                    std::string probe_error;
                    if (!bridge_->session_compression_count(probe_error).has_value()) {
                        g_warning("companion live bridge: liveness probe "
                                  "failed (%s) - rebinding fresh",
                                  probe_error.c_str());
                        bridge_->disconnect();
                        last_logged_bridge_session_.clear();
                    }
                }
            }
        }
    }
    if (bridge_ != nullptr && bridge_->connected() && !bridge_->session_id().empty()) {
        if (bridge_rotate_pending_) {
            std::string rot_error;
            if (bridge_->bind_new_session(rot_error)) {
                bridge_rotate_pending_ = false;
                delegations_since_primer_ = 999;
                live_frame_session_id_.clear();
                bridge_backoff_s_ = 5;
                last_logged_bridge_session_ = bridge_->session_id();
                g_message("companion live bridge: bound session %s (rotated)",
                          bridge_->session_id().c_str());
                submit_session_primer();
                return true;
            }
            error = rot_error;
            next_bridge_retry_ = std::chrono::steady_clock::now() +
                                 std::chrono::seconds(bridge_backoff_s_);
            bridge_backoff_s_ = std::min(bridge_backoff_s_ * 2, 60);
            return false;
        }
        return true;
    }
    if (std::chrono::steady_clock::now() < next_bridge_retry_) {
        error = "LIVE backend reconnect pending";
        return false;
    }
    if (bridge_ == nullptr) {
        bridge_ = std::make_unique<SessionBridge>(
            config_.bridge, [this](const BridgeEvent& event) { on_bridge_event(event); });
    }
    bool ok = bridge_->connected() || bridge_->connect(error);
    if (ok && bridge_->session_id().empty()) {
        ok = bridge_->bind_session(error);
    }
    if (ok && bridge_->session_id() != last_logged_bridge_session_) {
        last_logged_bridge_session_ = bridge_->session_id();
        g_message("companion live bridge: bound session %s",
                  bridge_->session_id().c_str());
    }
    if (ok && bridge_rotate_pending_) {
        // Fresh-bind rotation (edge case 2026-12-31): a successor was
        // requested before any session existed (fresh install / new
        // session immediately closed). Bind the successor NOW instead
        // of leaving the pending flag for a later delegation.
        std::string rot_error;
        if (bridge_->bind_new_session(rot_error)) {
            bridge_rotate_pending_ = false;
            delegations_since_primer_ = 999;
            live_frame_session_id_.clear();
            submit_session_primer();
        } else {
            error = rot_error;
            ok = false;
        }
    }
    if (!ok) {
        g_warning("companion live bridge: ensure failed: %s", error.c_str());
        next_bridge_retry_ = std::chrono::steady_clock::now() +
                             std::chrono::seconds(bridge_backoff_s_);
        bridge_backoff_s_ = std::min(bridge_backoff_s_ * 2, 60);
        return false;
    }
    bridge_backoff_s_ = 5;
    return true;
}

void LiveSessionController::handle_start(const std::vector<LiveSeedTurn>& seed_turns) {
    if (live_active_) {
        return;
    }
    seed_pending_ = seed_turns;
    user_turn_pending_ = false;
    resumed_after_rotation_ = false;
    recent_.clear();
    started_emitted_ = false;
    // Gemini connects FIRST (fast); the LIVE bridge attaches lazily in the
    // worker loop once idle (attach subprocess takes seconds, must not
    // delay the user-facing live start).
    next_bridge_retry_ = std::chrono::steady_clock::now();
    std::string error;
    if (!connect_gemini("", error)) {
        live_active_ = false;
        gemini_.reset();
        LiveControllerEvent event;
        event.kind = LiveControllerEvent::Kind::LiveEnded;
        event.text = error;
        event.quota = error.find("quota") != std::string::npos ||
                      error.find("rate limit") != std::string::npos;
        emit(std::move(event));
        return;
    }
    live_active_ = true;
}

void LiveSessionController::handle_stop() {
    user_turn_pending_ = false;
    resumed_after_rotation_ = false;
    // Epoch end DETACHES any in-flight delegation (owner ask 2026-12-28):
    // mute/close ends the user's participation, never the Hermes task.
    // The turn keeps running on the bridge (the worker keeps pumping it
    // after Gemini closes); its completion emits DelegationFinished with
    // no live epoch and the widget surfaces it by the chosen method.
    // Explicit user cancels (Wait reflex, cancel_hermes tool, steer) and
    // New-Session rotation (RotateBridge) still cancel for real.
    if (delegation_.has_value()) {
        delegation_->detached = true;
    }
    if (pending_relay_.has_value()) {
        // Finished but not yet spoken when the epoch ended: emit now so
        // the widget surfaces it detached instead of dropping it.
        LiveControllerEvent out;
        out.kind = pending_relay_->external ? LiveControllerEvent::Kind::ForeignLiveReply
                                             : LiveControllerEvent::Kind::DelegationFinished;
        out.delegation_id = pending_relay_->delegation_id;
        out.request_text = pending_relay_->request;
        out.result_text = pending_relay_->full_text;
        out.text = pending_relay_->spoken;
        pending_relay_.reset();
        emit(std::move(out));
    }
    const bool was_active = live_active_;
    if (gemini_ != nullptr) {
        gemini_->close();
        gemini_.reset();
    }
    live_active_ = false;
    started_emitted_ = false;
    gemini_busy_ = false;
    relay_open_ = false;
    rotation_pending_ = false;
    delegation_ack_pending_ = false;
    pending_alert_text_.clear();
    active_alert_token_.clear();
    active_alert_text_.clear();
    pending_relay_.reset();
    seed_pending_.clear();
    recent_.clear();
    if (was_active) {
        LiveControllerEvent event;
        event.kind = LiveControllerEvent::Kind::LiveEnded;
        event.text = "stopped";
        emit(std::move(event));
    }
}

void LiveSessionController::rotate_now() {
    rotation_pending_ = false;
    resumed_after_rotation_ = true;
    if (pending_delegation_.has_value()) {
        const PendingDelegation dropped = *pending_delegation_;
        pending_delegation_.reset();
    }
    started_emitted_ = false; // next SetupComplete re-emits LiveStarted (ready cue)
    const std::string handle = gemini_ != nullptr ? gemini_->resume_handle() : std::string{};
    if (gemini_ != nullptr) {
        gemini_->close();
        gemini_.reset();
    }
    gemini_busy_ = false;
    relay_open_ = false;
    std::string error;
    bool ok = connect_gemini(handle, error);
    if (!ok && !handle.empty()) {
        // RAM handle refused/expired: fresh seed rotation is the mechanism.
        ok = connect_gemini("", error);
        if (ok) {
            seed_pending_ = reseed_turns();
        }
    }
    if (!ok) {
        live_active_ = false;
        started_emitted_ = false;
        LiveControllerEvent event;
        event.kind = LiveControllerEvent::Kind::LiveEnded;
        event.text = error;
        emit(std::move(event));
        return;
    }
    LiveControllerEvent event;
    event.kind = LiveControllerEvent::Kind::LiveRotated;
    emit(std::move(event));
}

void LiveSessionController::flush_delegation_ack() {
    if (!delegation_ack_pending_ || !live_active_ || gemini_ == nullptr || gemini_busy_) {
        return;
    }
    if (std::chrono::steady_clock::now() < delegation_ack_deadline_) {
        return;
    }
    delegation_ack_pending_ = false;
    std::string ignored;
    // Model-generated filler (owner direction 2026-12-26): the live model
    // itself acknowledges, in its own voice, via a text turn — same
    // channel as the [Task result] relay. Never a synthesized clip.
    gemini_->send_text_turn(
        "[Task status] The user is waiting on something you went to check and "
        "have not acknowledged it yet. Say one short natural sentence that "
        "you're looking into it (in your own words), then stop and wait "
        "silently for the result. Do not guess or answer the request yourself.",
        ignored);
}

void LiveSessionController::flush_pending_relay() {
    if (!pending_relay_.has_value() || gemini_ == nullptr || !live_active_ || gemini_busy_ ||
        !started_emitted_) {
        return;
    }
    if (std::chrono::steady_clock::now() - last_input_at_ < std::chrono::milliseconds(900)) {
        return;
    }
    std::string error;
    // Immersive relay (owner 2026-12-29): instruct the model to give
    // the answer conversationally, never announcing task/tool
    // mechanics ("tool call finished" broke immersion). Foreign LIVE
    // finals get the same treatment with takeover wording.
    const std::string relay_text =
        pending_relay_->external
            ? "[New message] The latest message from your other session is "
              "ready. Relay it naturally in your own voice as the "
              "continuation of the conversation — do not announce that "
              "anything finished, do not mention tools or calls; just "
              "give the message conversationally, then stop: "
            : "[Task result] The answer to the user's request is ready. Relay it "
              "naturally in your own voice as the continuation of the "
              "conversation — do not announce that a task or tool finished, do "
              "not mention Hermes, tools or calls; just give the answer "
              "conversationally, then stop: ";
    if (gemini_->send_text_turn(relay_text + pending_relay_->spoken, error)) {
        relay_open_ = true;
        pending_relay_.reset();
    }
}

void LiveSessionController::drop_pending_delegation(const char* reason) {
    (void)reason; // kept for call-site diagnostics
    if (!pending_delegation_.has_value()) {
        return;
    }
    const PendingDelegation dropped = *pending_delegation_;
    pending_delegation_.reset();
    if (gemini_ != nullptr) {
        std::string ignored;
        gemini_->send_tool_response(
            dropped.gemini_call_id, dropped.receipt_name,
            object_of({{"status", JsonValue("held")},
                       {"note", JsonValue("The user is still speaking - do "
                                         "not delegate yet. Wait for them to "
                                         "finish completely, then call again "
                                         "with their complete verbatim "
                                         "request.")}}),
            "SILENT", ignored);
    }
}

void LiveSessionController::submit_delegation(const std::string& gemini_call_id,
                                              const std::string& request,
                                              const std::string& receipt_name,
                                              const std::string& receipt_status) {
    if (firing_pending_delegation_) {
        submit_delegation_now(gemini_call_id, request, receipt_name, receipt_status);
        return;
    }
    // Finish-window hold (owner-hit 2026-12-31): never submit on a
    // fragment. The call fires after 1.2s without new user speech;
    // any new speech drops it (see InputTranscription handling).
    if (pending_delegation_.has_value()) {
        drop_pending_delegation("superseded by newer tool call");
    }
    PendingDelegation pending;
    pending.gemini_call_id = gemini_call_id;
    pending.request = request;
    pending.receipt_name = receipt_name;
    pending.receipt_status = receipt_status;
    pending.deadline = std::chrono::steady_clock::now() +
                       std::chrono::milliseconds(1200);
    pending_delegation_ = std::move(pending);
}

void LiveSessionController::submit_delegation_now(const std::string& gemini_call_id,
                                              const std::string& request,
                                              const std::string& receipt_name,
                                              const std::string& receipt_status) {
    if (delegation_.has_value() && !delegation_->cancelled && !delegation_->superseded) {
        std::string ignored;
        gemini_->send_tool_response(
            gemini_call_id, receipt_name,
            object_of({{"status", JsonValue("busy")},
                       {"note", JsonValue("The task already running was NOT replaced and "
                                      "this request was NOT started. If it changes the "
                                      "running task call steer_hermes; otherwise wait "
                                      "for it to finish.")}}),
            "SILENT", ignored);
        return;
    }
    std::string error;
    if (!ensure_bridge(error)) {
        std::string ignored;
        gemini_->send_tool_response(
            gemini_call_id, receipt_name,
            object_of({{"error", JsonValue("Hermes backend unreachable: " + error)}}), "", ignored);
        LiveControllerEvent event;
        event.kind = LiveControllerEvent::Kind::DelegationFailed;
        event.request_text = request;
        event.text = error;
        emit(std::move(event));
        return;
    }
    const std::string token = "live-del-" + std::to_string(++delegation_seq_);
    // Live-frame primer: full topology briefing on the first delegation of
    // each bound LIVE session and every 10th after (context refresh);
    // short frame line otherwise. Then the lazy proactive context (exact
    // original text when one was delivered since the last delegation),
    // then the spoken tail sized to the gateway's 6000-byte cap so the
    // frame lines at the FRONT are never truncated away.
    if (bridge_->session_id() != live_frame_session_id_) {
        live_frame_session_id_ = bridge_->session_id();
        delegations_since_primer_ = 999;
    }
    const bool primer_due = delegations_since_primer_ >= 10;
    // Reply guidance (owner 2026-12-28): COMPLETE but speakable — the
    // live model paraphrases, so it needs substance to explain
    // follow-ups; terse one-liners starve it. No markdown/tables/
    // symbols (speech mangles them); visual content goes to panels.
    std::string voice_context =
        primer_due
            ? ("[Live voice session: the user is speaking with a live voice "
               "model that relays requests to you via ask_hermes. The live "
               "model converses naturally and speaks your replies "
               "paraphrased. You are NOT speaking to the user in this "
               "session \u2014 write for that relay voice model: never greet "
               "or address the user yourself, and never use alert/card "
               "tools to notify the user of your reply (the voice model "
               "speaks it; panels only for separate visual content). "
               "So reply COMPLETELY in plain spoken prose \u2014 "
               "full explanation, caveats and details included, written the "
               "way a person talks. No markdown, code blocks, tables, lists, "
               "symbols, URLs or emojis (speech mangles them); spell out "
               "numbers and units where it helps. Don't compress to "
               "one-liners: the live model needs substance to explain "
               "follow-ups. Keep it under 300 words: a complete summary "
               "of what the live model needs, not a dump \u2014 if more "
               "detail is needed than fits, put the full version on a "
               "panel and summarise here. For tables, graphs, lists or long structured "
               "output, use the companion panel tool to show it on screen "
               "instead of long text. Proactive messages from the system may "
               "appear in this context \u2014 they were already delivered to "
               "the user by the live model" +
               live_transcript_pointer(true) + workspace_segment() + "]")
            : ("[Live voice session: the user is speaking with a live voice "
               "model that relays requests to you via ask_hermes. Reply "
               "completely in plain spoken prose (no markdown, code blocks, "
               "tables, lists, symbols or URLs), under 300 words; use the "
               "companion panel tool for anything visual. You are not "
               "speaking to the user: your reply is read aloud "
               "(paraphrased) by the live voice model \u2014 just return "
               "the answer for it to speak; do not use alert tools "
               "for your reply. Control words (mute, stop, wait, new "
               "session) are handled locally by the system \u2014 never "
               "delegate those; stay silent or acknowledge in a word. "
               "If the relayed request paraphrases the user's words, "
               "prefer their exact phrasing from the transcript tail "
               "below — especially negations and conditions: "
               "\"suggest only, do not add\" must never become \"add\"." +
               live_transcript_pointer(false) + workspace_segment() + "]");
    // Spoken-only rule (owner-hit 2026-12-31): agent replies that say
    // "take a look" / "as shown above" get read aloud verbatim by the
    // live model -- on a voice call there is no screen. Both frames.
    voice_context +=
        " Write for the ear only: your reply will be spoken aloud to a "
        "user who cannot see any screen or text. Never write visual "
        "references (\"take a look\", \"as shown\", \"above/below\", "
        "\"here's the draft\") and never read file paths, URLs or lists "
        "verbatim; phrase everything as direct speech.";
    {
        const std::size_t budget =
            voice_context.size() + 1 < 6000 ? 6000 - voice_context.size() - 1 : 0;
        const std::string tail = context_tail(budget);
        if (!tail.empty()) {
            voice_context += "\n" + tail;
        }
    }
    auto outcome = bridge_->submit_prompt(token, request, "", false, {}, "voice-live",
                                          voice_context);
    if (!outcome.ok &&
        (receipt_name == "steer_hermes" || !active_primer_token_.empty() ||
         !active_alert_token_.empty()) &&
        outcome.error.find("already outstanding") != std::string::npos) {
        // The rotation primer / an idle-phrasing alert still holds the
        // bridge's single outstanding slot — or, on the steer path,
        // the just-cancelled previous turn has not settled yet
        // (prompt.cancel "started" receipts retain the slot until the
        // terminal completion lands). Wait (bounded) pumping for the
        // slot to free, then retry: previously a steer racing its own
        // cancellation busy-dropped silently and the correction never
        // reached the agent (owner-hit 2026-12-31). A cancelled alert
        // completes empty and the widget requeues the original text
        // to HOME; nothing is lost.
        if (!active_alert_token_.empty() && !active_alert_admission_.empty() &&
            bridge_ != nullptr) {
            std::string ignored;
            (void)bridge_->cancel_prompt(active_alert_admission_, ignored);
        }
        cancel_session_primer();
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::seconds(2);
        while (!outcome.ok && std::chrono::steady_clock::now() < deadline &&
               outcome.error.find("already outstanding") != std::string::npos) {
            bridge_->pump(10);
            outcome = bridge_->submit_prompt(token, request, "", false, {}, "voice-live",
                                             voice_context);
        }
    }
    if (outcome.ok) {
        user_turn_pending_ = false; // handed to the agent
        delegations_since_primer_ = primer_due ? 0 : delegations_since_primer_ + 1;
    }
    if (!outcome.ok) {
        std::string ignored;
        if (outcome.error.find("already outstanding") != std::string::npos) {
            // A previous turn is still running in Hermes (e.g. its tool
            // call was cancelled model-side but the agent turn lives on).
            // Same contract as the local busy path: silent receipt, no
            // failure surfaced to the user (first live test 2026-12-26).
            gemini_->send_tool_response(
                gemini_call_id, receipt_name,
                object_of({{"status", JsonValue("busy")},
                           {"note", JsonValue("A task is already running; it was not "
                                              "replaced. Wait for it to finish.")}}),
                "SILENT", ignored);
            return;
        }
        if (bridge_ != nullptr) {
            bridge_->disconnect(); // dead connection: next ensure rebinds
        }
        gemini_->send_tool_response(
            gemini_call_id, receipt_name,
            object_of({{"error", JsonValue(outcome.error)}}), "", ignored);
        LiveControllerEvent event;
        event.kind = LiveControllerEvent::Kind::DelegationFailed;
        event.request_text = request;
        event.text = outcome.error;
        emit(std::move(event));
        return;
    }
    delegation_ = Delegation{gemini_call_id, token, outcome.admission_id, request, "", false,
                             false};
    // Arm the acknowledgement nudge: cleared by any model speech; if
    // Gemini stays silent (tool-call-only turn), the worker prompts it
    // to speak a checking sentence in its own voice.
    delegation_ack_pending_ = true;
    delegation_ack_deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    std::string ignored;
    gemini_->send_tool_response(gemini_call_id, receipt_name,
                                object_of({{"status", JsonValue(receipt_status)}}), "SILENT",
                                ignored);
    LiveControllerEvent event;
    event.kind = LiveControllerEvent::Kind::DelegationStarted;
    event.text = request;
    event.request_text = request;
    event.delegation_id = token;
    emit(std::move(event));
}

void LiveSessionController::steer_delegation(const std::string& gemini_call_id,
                                             const std::string& message) {
    if (!delegation_.has_value() || delegation_->cancelled || delegation_->superseded) {
        std::string ignored;
        gemini_->send_tool_response(
            gemini_call_id, "steer_hermes",
            object_of({{"error", JsonValue("No task is running; call ask_hermes to start one.")}}),
            "", ignored);
        return;
    }
    delegation_->superseded = true;
    const std::string old_admission = delegation_->admission_id;
    if (!old_admission.empty() && bridge_ != nullptr) {
        std::string ignored;
        bridge_->cancel_prompt(old_admission, ignored); // completion flush swallows via flag
    }
    delegation_.reset();
    pending_relay_.reset();
    // Stale-result guard: anything already being read aloud is cut, and a
    // silent note tells the model the pending result predates the change.
    if (relay_open_) {
        relay_open_ = false;
        std::string ignored;
        gemini_->send_client_note(
            "[Task status] Stop reading that result: it was produced before the user's "
            "latest change and does not include it. Never say it was updated — the "
            "updated answer will follow shortly.",
            ignored);
    }
    submit_delegation(gemini_call_id, message, "steer_hermes", "steered");
}

void LiveSessionController::cancel_delegation_internal() {
    drop_pending_delegation("explicit cancel");
    delegation_ack_pending_ = false;
    if (!delegation_.has_value()) {
        return;
    }
    delegation_->cancelled = true;
    const Delegation finished = *delegation_;
    if (!finished.admission_id.empty() && bridge_ != nullptr) {
        std::string ignored;
        bridge_->cancel_prompt(finished.admission_id, ignored);
    }
    delegation_.reset();
    flush_pending_alert();
    pending_relay_.reset();
    LiveControllerEvent event;
    event.kind = LiveControllerEvent::Kind::DelegationCancelled;
    event.delegation_id = finished.token;
    event.request_text = finished.request;
    emit(std::move(event));
}

void LiveSessionController::on_gemini_event(const GeminiLiveEvent& event) {
    using Kind = GeminiLiveEvent::Kind;
    switch (event.kind) {
        case Kind::SetupComplete: {
            if (live_active_ && !started_emitted_) {
                started_emitted_ = true;
                LiveControllerEvent out;
                out.kind = LiveControllerEvent::Kind::LiveStarted;
                emit(std::move(out));
            }
            std::string ignored;
            for (const LiveSeedTurn& turn : seed_pending_) {
                gemini_->send_client_content(turn.text, false,
                                             turn.from_user ? "user" : "model", ignored);
            }
            if (!seed_pending_.empty()) {
            }
            seed_pending_.clear();
            if (user_turn_pending_ && resumed_after_rotation_) {
                resumed_after_rotation_ = false;
                // Rotation resumed mid-request (owner-hit 2026-12-31):
                // the acknowledgement was spoken but the delegation
                // never fired, and a resumed model sits silent. Nudge
                // it to delegate the pending user turn now.
                gemini_->send_text_turn(
                    "[System] Session resumed after rotation "
                    "mid-conversation. If the user's last message has "
                    "not been delegated yet, delegate it now verbatim "
                    "via ask_hermes. If you already delegated it, stay "
                    "silent and wait for the result. Do not greet or "
                    "restart topics.",
                    ignored);
            }
            break;
        }
        case Kind::InputTranscription:
            last_input_at_ = std::chrono::steady_clock::now();
            user_turn_pending_ = true;
            // Finish-window: new speech EXTENDS the hold (deadline is
            // rechecked against last_input_at_ at expiry) instead of
            // dropping the delegation -- dropping lost a sweep call
            // when the user added "report back" (owner-hit 2027-01-01).
            // Explicit cancels still drop via cancel_delegation_internal.
            append_context(true, event.text);
            {
                LiveControllerEvent out;
                out.kind = LiveControllerEvent::Kind::InputTranscription;
                out.text = event.text;
                emit(std::move(out));
            }
            break;
        case Kind::OutputTranscription:
            delegation_ack_pending_ = false; // model acknowledged in its own voice
            gemini_busy_ = true;
            append_context(false, event.text);
            {
                LiveControllerEvent out;
                out.kind = LiveControllerEvent::Kind::OutputTranscription;
                out.text = event.text;
                emit(std::move(out));
            }
            break;
        case Kind::AudioOutput:
            delegation_ack_pending_ = false;
            gemini_busy_ = true;
            {
                LiveControllerEvent out;
                out.kind = LiveControllerEvent::Kind::AudioOutput;
                out.audio_pcm = event.audio_pcm;
                emit(std::move(out));
            }
            break;
        case Kind::TurnComplete: {
            gemini_busy_ = false;
            relay_open_ = false;
            if (!delegation_.has_value() && !pending_delegation_.has_value()) {
                user_turn_pending_ = false; // answered in speech, nothing owed
            }
            LiveControllerEvent out;
            out.kind = LiveControllerEvent::Kind::TurnComplete;
            emit(std::move(out));
            if (rotation_pending_) {
                rotate_now();
            }
            break;
        }
        case Kind::Interrupted:
            gemini_busy_ = false;
            if (relay_open_) {
                relay_open_ = false;
                pending_relay_.reset();
                std::string ignored;
                gemini_->send_client_note(
                    "[Task status] Stop reading that result: it was produced before the "
                    "user's latest change and does not include it. Never say it was "
                    "updated — the updated answer will follow shortly.",
                    ignored);
            }
            {
                LiveControllerEvent out;
                out.kind = LiveControllerEvent::Kind::Interrupted;
                emit(std::move(out));
            }
            break;
        case Kind::GoAway: {
            LiveControllerEvent out;
            out.kind = LiveControllerEvent::Kind::GoAway;
            out.text = event.text;
            emit(std::move(out));
            if (gemini_busy_) {
                rotation_pending_ = true;
            } else {
                rotate_now();
            }
            break;
        }
        case Kind::Usage: {
            LiveControllerEvent out;
            out.kind = LiveControllerEvent::Kind::Usage;
            out.usage = event.usage;
            emit(std::move(out));
            break;
        }
        case Kind::ErrorFrame: {
            LiveControllerEvent out;
            out.kind = LiveControllerEvent::Kind::Error;
            out.text = event.text;
            emit(std::move(out));
            break;
        }
        case Kind::SessionResumption:
            break; // client retains the RAM handle; nothing to forward
        case Kind::ToolCallCancellation: {
            if (delegation_.has_value() &&
                std::find(event.cancelled_ids.begin(), event.cancelled_ids.end(),
                          delegation_->gemini_call_id) != event.cancelled_ids.end()) {
                cancel_delegation_internal();
            }
            break;
        }
        case Kind::ToolCall: {
            if (event.tool_name == "ask_hermes") {
                submit_delegation(event.tool_id, json_string_field(event.tool_args, "request"));
            } else if (event.tool_name == "steer_hermes") {
                std::string message = json_string_field(event.tool_args, "message");
                if (message.empty()) {
                    message = json_string_field(event.tool_args, "request");
                }
                steer_delegation(event.tool_id, message);
            } else if (event.tool_name == "cancel_hermes") {
                cancel_delegation_internal();
                std::string ignored;
                gemini_->send_tool_response(
                    event.tool_id, "cancel_hermes",
                    object_of({{"status", JsonValue("cancelled")}}), "SILENT", ignored);
            } else {
                std::string ignored;
                gemini_->send_tool_response(
                    event.tool_id, event.tool_name,
                    object_of({{"error", JsonValue("Unknown tool: " + event.tool_name)}}), "",
                    ignored);
            }
            break;
        }
    }
}

void LiveSessionController::on_bridge_event(const BridgeEvent& event) {
    using Kind = BridgeEvent::Kind;
    if (event.kind == Kind::ApprovalRequested || event.kind == Kind::ApprovalSettled) {
        LiveControllerEvent out;
        out.kind = event.kind == Kind::ApprovalRequested
                       ? LiveControllerEvent::Kind::ApprovalRequested
                       : LiveControllerEvent::Kind::ApprovalSettled;
        out.prompt_id = event.prompt_id;
        out.approval_session_id = event.session_id;
        out.execution_generation = event.execution_generation;
        out.command = event.command;
        out.text = event.command;
        out.description = event.description;
        out.approval_kind = event.approval_kind;
        out.why = event.why;
        out.choices = event.choices;
        out.job_indexes = event.job_indexes;
        out.job_summaries = event.job_summaries;
        out.deadline_at = event.deadline_at;
        emit(std::move(out));
        return;
    }
    if (event.kind == Kind::ReplyCompleted && !active_alert_token_.empty() &&
        event.core_token == active_alert_token_) {
        observe_owned_completion(event);
        LiveControllerEvent out;
        out.kind = LiveControllerEvent::Kind::ProactiveAlertReady;
        out.request_text = active_alert_text_;
        out.text = event.status == "complete" ? event.text : "";
        active_alert_token_.clear();
        active_alert_admission_.clear();
        active_alert_text_.clear();
        alert_in_flight_.store(false);
        emit(std::move(out));
        flush_pending_alert(); // slot free: a queued newer alert may submit
        return;
    }
    if (event.kind == Kind::ReplyCompleted && !active_primer_token_.empty() &&
        event.core_token == active_primer_token_) {
        // Rotation primer marker: owned completion — record the
        // watermark (so it can never resurface as a foreign final)
        // and swallow. The live model never hears it.
        observe_owned_completion(event);
        active_primer_token_.clear();
        active_primer_admission_.clear();
        flush_pending_alert(); // slot free: a queued alert may submit now
        return;
    }
    if (event.kind == Kind::ReplyCompleted && delegation_.has_value() &&
        event.core_token == delegation_->token) {
        observe_owned_completion(event);
        if (delegation_->cancelled || delegation_->superseded) {
            return; // settled by the cancel/steer path; never relayed
        }
        const Delegation finished = *delegation_;
        delegation_.reset();
        flush_pending_alert();
        if (event.status != "complete") {
            LiveControllerEvent out;
            out.kind = LiveControllerEvent::Kind::DelegationFailed;
            out.delegation_id = finished.token;
            out.request_text = finished.request;
            out.text = event.text;
            emit(std::move(out));
            if (gemini_ != nullptr && live_active_) {
                std::string ignored;
                gemini_->send_client_note(
                    "[Task status] The lookup didn't come through. Tell the user "
                    "in one short natural sentence that you couldn't get that "
                    "just now, and ask whether they'd like you to try again or "
                    "help with something else. Do not mention tools, tasks or "
                    "Hermes.",
                    ignored);
            }
            return;
        }
        const std::string spoken = live_clean_spoken_reply(event.text);
        // Stage the relay only against a live epoch: a detached
        // completion (epoch already ended) is surfaced by the widget
        // from the DelegationFinished event below, never via Gemini.
        if (live_active_) {
            pending_relay_ = PendingRelay{spoken, event.text, finished.request, finished.token};
        }
        LiveControllerEvent out;
        out.kind = LiveControllerEvent::Kind::DelegationFinished;
        out.delegation_id = finished.token;
        out.request_text = finished.request;
        out.result_text = event.text;
        out.text = spoken;
        emit(std::move(out));
        flush_pending_relay();
        return;
    }
    // Foreign final on the bound LIVE session: a turn this controller
    // did not submit (manual Desktop turn, cron, another client) just
    // finished. Latest-only watermark decides; middle speeches
    // (deltas/tool chatter) never reach here.
    if (event.kind == Kind::ReplyCompleted && event.core_token.empty() &&
        event.status == "complete" && !is_silent_live_final(event.text)) {
        if (!accept_foreign_completion(event)) {
            return; // replay/duplicate/stale: never speak old text again
        }
        const std::string spoken = live_clean_spoken_reply(event.text);
        if (spoken.empty()) {
            return;
        }
        std::string identity = "hash-" + fnv1a_hex(event.text);
        if (!event.admission_id.empty()) {
            identity = event.admission_id;
        } else if (event.final_row_id > 0) {
            identity = "row-" + std::to_string(event.final_row_id);
        } else if (event.seq >= 0) {
            identity = "seq-" + std::to_string(event.seq);
        }
        g_message("companion live: foreign final accepted identity=%s active=%d row=%lld",
                  identity.c_str(), live_active_ ? 1 : 0, event.final_row_id);
        if (live_active_) {
            // Latest wins: replaces any unspoken pending relay. The
            // silent note lands in the model context immediately (even
            // mid-speech); the spoken relay fires at the next quiet
            // boundary via flush_pending_relay.
            pending_relay_ = PendingRelay{spoken, event.text, "", identity, true};
            if (started_emitted_ && gemini_ != nullptr) {
                std::string ignored;
                gemini_->send_client_note(
                    "[Background update from your other session — silent "
                    "context. Do not interrupt or restart anything you are "
                    "saying now; use this when you next speak and relay it "
                    "then: " +
                        spoken,
                    ignored);
            }
            flush_pending_relay();
        } else {
            LiveControllerEvent out;
            out.kind = LiveControllerEvent::Kind::ForeignLiveReply;
            out.delegation_id = identity;
            out.result_text = event.text;
            out.text = spoken;
            emit(std::move(out));
        }
        return;
    }
    if (!delegation_.has_value() || event.core_token != delegation_->token) {
        return;
    }
    switch (event.kind) {
        case Kind::ReplyDelta:
            delegation_->accumulated += event.text;
            break;
        case Kind::ToolStarted: {
            LiveControllerEvent out;
            out.kind = LiveControllerEvent::Kind::DelegationProgress;
            out.delegation_id = delegation_->token;
            out.tool_name = event.tool_name;
            emit(std::move(out));
            const auto now = std::chrono::steady_clock::now();
            if (now - last_status_note_at_ >= std::chrono::seconds(12) &&
                gemini_ != nullptr && live_active_) {
                last_status_note_at_ = now;
                std::string ignored;
                gemini_->send_client_note(
                    "[Task status] (silent) Still working on the user's request — "
                    "do not speak unless the user asks; wait quietly for the "
                    "result.",
                    ignored);
            }
            break;
        }
        default:
            break;
    }
}

void LiveSessionController::worker_loop() {
    std::deque<std::vector<std::uint8_t>> audio_out;
    while (true) {
        std::vector<Command> batch;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait_for(lock, std::chrono::milliseconds(5),
                         [this] { return shutdown_ || !commands_.empty(); });
            if (shutdown_ && commands_.empty()) {
                break;
            }
            batch.assign(commands_.begin(), commands_.end());
            commands_.clear();
        }
        bool stop = false;
        for (Command& command : batch) {
            switch (command.kind) {
                case Command::Kind::Start:
                    handle_start(command.seed_turns);
                    break;
                case Command::Kind::Stop:
                    handle_stop();
                    break;
                case Command::Kind::Audio:
                    audio_out.push_back(std::move(command.audio));
                    while (audio_out.size() > 3000) {
                        // Bounded cap covers slow connects (~60s of speech);
                        // drop-oldest beyond that, never block capture.
                        audio_out.pop_front();
                    }
                    break;
                case Command::Kind::TextTurn:
                    if (gemini_ != nullptr && live_active_) {
                        std::string ignored;
                        gemini_->send_text_turn(command.text, ignored);
                    }
                    break;
                case Command::Kind::ClientNote:
                    if (gemini_ != nullptr && live_active_) {
                        std::string ignored;
                        gemini_->send_client_note(command.text, ignored);
                    }
                    break;
                case Command::Kind::CancelDelegation:
                    cancel_delegation_internal();
                    break;
                case Command::Kind::Rotate:
                    if (live_active_) {
                        rotation_pending_ = true; // loop/TurnComplete rotates when idle
                    }
                    break;
                case Command::Kind::RotateBridge:
                    // Cancel any in-flight delegation (its completion is
                    // swallowed by the cancelled flag), then rotate the
                    // LIVE Hermes session. Eager bind when connected
                    // (owner 2026-12-28: LIVE-N should exist immediately,
                    // not only at the next delegation); lazy fallback via
                    // ensure_bridge when disconnected/not yet bound.
                    cancel_delegation_internal();
                    cancel_session_primer();
                    bridge_rotate_pending_ = true;
                    if (bridge_ != nullptr && bridge_->connected() &&
                        !bridge_->session_id().empty()) {
                        std::string rot_error;
                        if (bridge_->bind_new_session(rot_error)) {
                            bridge_rotate_pending_ = false;
                            delegations_since_primer_ = 999;
                            live_frame_session_id_.clear();
                            bridge_backoff_s_ = 5;
                            last_logged_bridge_session_ = bridge_->session_id();
                            g_message("companion live bridge: bound session %s (rotated)",
                                      bridge_->session_id().c_str());
                            submit_session_primer();
                        } else {
                            // Pending rotation retries via the worker-loop
                            // ensure path below (previously only a later
                            // delegation drove it — successor invisible
                            // until then, owner-hit 2026-12-31).
                            g_warning("companion live bridge: eager rotation failed: %s",
                                      rot_error.c_str());
                        }
                    } else {
                        // Not bound yet (fresh install / immediate
                        // close after rotation): create the successor
                        // now via ensure_bridge (bind + rotate).
                        std::string ensure_error;
                        (void)ensure_bridge(ensure_error);
                    }
                    break;
                case Command::Kind::WorkspaceContext:
                    workspace_context_ = command.text;
                    break;
                case Command::Kind::HiddenAlert:
                    if (delegation_.has_value() && !delegation_->cancelled) {
                        pending_alert_text_ = command.text; // flushed on settle
                    } else {
                        submit_alert_now(command.text);
                    }
                    break;
                case Command::Kind::EnsureBridgeWatch:
                    bridge_watch_enabled_ = true;
                    {
                        std::string watch_error;
                        (void)ensure_bridge(watch_error);
                    }
                    break;
                case Command::Kind::Shutdown:
                    stop = true;
                    break;
            }
        }
        if (stop) {
            break;
        }
        if (gemini_ != nullptr && live_active_) {
            // Pump BEFORE draining audio: frames captured during connect
            // must not be sent until setupComplete (first live-mic test
            // 2026-12-26: pre-setup frames were dropped server-side, the
            // model heard only a fragment and answered in Spanish).
            // Pump also delivers SetupComplete, which flushes seed turns
            // ahead of the buffered user audio.
            if (!gemini_->pump(5)) {
                LiveControllerEvent event;
                event.kind = LiveControllerEvent::Kind::LiveEnded;
                event.text = gemini_->last_error();
                event.quota = event.text.find("quota") != std::string::npos;
                gemini_.reset();
                live_active_ = false;
                started_emitted_ = false;
                gemini_busy_ = false;
                relay_open_ = false;
                emit(std::move(event));
                if (pending_relay_.has_value() && pending_relay_->external) {
                    LiveControllerEvent foreign;
                    foreign.kind = LiveControllerEvent::Kind::ForeignLiveReply;
                    foreign.delegation_id = pending_relay_->delegation_id;
                    foreign.result_text = pending_relay_->full_text;
                    foreign.text = pending_relay_->spoken;
                    pending_relay_.reset();
                    emit(std::move(foreign));
                }
            } else if (started_emitted_) {
                // Setup complete: drain buffered capture in order, paced
                // (~2 frames/loop ≈ 4-8x realtime catch-up; steady-state
                // arrivals are 1 frame/20ms so the cap never lags). Pre-
                // setup frames stay queued (bounded drop-oldest at
                // ingest) — never sent early. A pure burst made the
                // server's VAD clip utterance heads ("ist" for "test",
                // live test 2026-12-26).
                std::string ignored;
                // Adaptive catch-up: big backlogs (slow connect) drain 4x
                // faster; steady-state realtime unaffected.
                int budget = audio_out.size() > 250 ? 8 : 2;
                while (!audio_out.empty() && budget-- > 0) {
                    gemini_->send_audio_pcm16(audio_out.front().data(),
                                              audio_out.front().size(), ignored);
                    audio_out.pop_front();
                }
            }
        } else {
            audio_out.clear();
        }
        if (bridge_ != nullptr) {
            bridge_->pump(5);
        }
        if ((live_active_ || bridge_watch_enabled_) &&
            (bridge_ == nullptr || !bridge_->connected() || bridge_->session_id().empty() ||
             bridge_rotate_pending_) &&
            !gemini_busy_) {
            std::string ignored;
            (void)ensure_bridge(ignored); // lazy attach while idle
        }
        flush_pending_relay();
        flush_delegation_ack();
        if (rotation_pending_ && !gemini_busy_ &&
            !pending_delegation_.has_value() &&
            (!user_turn_pending_ ||
             std::chrono::steady_clock::now() - last_input_at_ >
                 std::chrono::seconds(5))) {
            rotate_now();
        }
        if (pending_delegation_.has_value() && !live_active_) {
            // Epoch ended during the hold: never fire into a dead epoch.
            const PendingDelegation dropped = *pending_delegation_;
            pending_delegation_.reset();
        }
        if (pending_delegation_.has_value() &&
            std::chrono::steady_clock::now() >= pending_delegation_->deadline &&
            std::chrono::steady_clock::now() - last_input_at_ >=
                std::chrono::milliseconds(1200)) {
            PendingDelegation ready = *pending_delegation_;
            pending_delegation_.reset();
            firing_pending_delegation_ = true;
            submit_delegation_now(ready.gemini_call_id, ready.request,
                                  ready.receipt_name, ready.receipt_status);
            firing_pending_delegation_ = false;
        }
    }
    handle_stop();
    if (bridge_ != nullptr) {
        bridge_->disconnect();
    }
}

} // namespace realmheart::services::companion
