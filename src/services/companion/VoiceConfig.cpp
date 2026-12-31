#include "services/companion/VoiceConfig.hpp"

#include "services/companion/GatewayProtocol.hpp"

#include <algorithm>
#include <fcntl.h>
#include <fstream>
#include <unistd.h>
#include <utility>

namespace realmheart::services::companion {
namespace {

using JsonObject = JsonValue::Object;

[[nodiscard]] std::filesystem::path xdg_path(const char* env_name, const char* fallback) {
    if (const char* value = std::getenv(env_name); value != nullptr && value[0] != '\0') {
        return std::filesystem::path(value);
    }
    const char* home = std::getenv("HOME");
    if (home == nullptr || home[0] == '\0') {
        return std::filesystem::path(fallback);
    }
    return std::filesystem::path(home) / fallback;
}

void engine_to_json(const VoiceEngineConfig& engine, JsonObject& out) {
    const auto field = [&](const char* key, const std::string& value) {
        out.emplace_back(key, JsonValue(value));
    };
    field("backend", voice_backend_name(engine.backend));
    field("command", engine.local_command);
    field("model", engine.local_model_path);
    field("voice", engine.voice);
    field("phrase", engine.phrase);
    field("endpoint", engine.cloud_endpoint);
    field("cloud_model", engine.cloud_model);
    field("api_key_env", engine.cloud_api_key_env);
}

bool engine_from_json(const JsonValue* value, VoiceEngineConfig& out) {
    if (value == nullptr || !value->is_object()) {
        return false;
    }
    const std::string backend = value->find("backend") != nullptr
                                    ? value->find("backend")->as_string()
                                    : std::string("local");
    if (!parse_voice_backend(backend, out.backend)) {
        return false;
    }
    const auto str_field = [&](const char* key, std::string& target) {
        const JsonValue* field = value->find(key);
        if (field == nullptr) {
            return true; // absent: keep the seeded default
        }
        if (!field->is_string()) {
            return false;
        }
        target = field->as_string();
        return true;
    };
    return str_field("command", out.local_command) &&
           str_field("model", out.local_model_path) && str_field("voice", out.voice) &&
           str_field("phrase", out.phrase) && str_field("endpoint", out.cloud_endpoint) &&
           str_field("cloud_model", out.cloud_model) &&
           str_field("api_key_env", out.cloud_api_key_env);
}

} // namespace

const char* voice_backend_name(VoiceBackend backend) {
    return backend == VoiceBackend::Cloud ? "cloud" : "local";
}

const char* voice_engine_name(VoiceEngineKind kind) {
    switch (kind) {
        case VoiceEngineKind::Wake:
            return "wake";
        case VoiceEngineKind::Stt:
            return "stt";
        case VoiceEngineKind::Tts:
            return "tts";
    }
    return "tts";
}

bool parse_voice_backend(const std::string& text, VoiceBackend& out) {
    if (text == "local") {
        out = VoiceBackend::Local;
        return true;
    }
    if (text == "cloud") {
        out = VoiceBackend::Cloud;
        return true;
    }
    return false;
}

const char* live_voice_mode_name(LiveVoiceMode mode) {
    return mode == LiveVoiceMode::Live ? "live" : "standard";
}

bool parse_live_voice_mode(const std::string& text, LiveVoiceMode& out) {
    if (text == "live") {
        out = LiveVoiceMode::Live;
        return true;
    }
    if (text == "standard") {
        out = LiveVoiceMode::Standard;
        return true;
    }
    return false;
}

const std::vector<std::string>& gemini_live_voices() {
    static const std::vector<std::string> voices = {
        "Puck",       "Kore",       "Charon",    "Fenrir",    "Aoede",
        "Leda",       "Orus",       "Zephyr",    "Callirrhoe", "Autonoe",
        "Enceladus",  "Iapetus",    "Umbriel",   "Algieba",   "Despina",
        "Erinome",    "Algenib",    "Rasalgethi", "Laomedeia", "Achernar",
        "Alnilam",    "Schedar",    "Gacrux",    "Pulcherrima", "Achird",
        "Zubenelgenubi", "Vindemiatrix", "Sadachbia", "Sadaltager", "Sulafat",
    };
    return voices;
}

bool gemini_live_is_catalog_voice(const std::string& voice) {
    const std::vector<std::string>& voices = gemini_live_voices();
    return std::find(voices.begin(), voices.end(), voice) != voices.end();
}

bool parse_voice_engine(const std::string& text, VoiceEngineKind& out) {
    if (text == "wake") {
        out = VoiceEngineKind::Wake;
        return true;
    }
    if (text == "stt") {
        out = VoiceEngineKind::Stt;
        return true;
    }
    if (text == "tts") {
        out = VoiceEngineKind::Tts;
        return true;
    }
    return false;
}

const VoiceEngineConfig& VoiceConfig::for_kind(VoiceEngineKind kind) const {
    switch (kind) {
        case VoiceEngineKind::Wake:
            return wake;
        case VoiceEngineKind::Stt:
            return stt;
        case VoiceEngineKind::Tts:
            return tts;
    }
    return tts;
}

VoiceEngineConfig& VoiceConfig::for_kind(VoiceEngineKind kind) {
    switch (kind) {
        case VoiceEngineKind::Wake:
            return wake;
        case VoiceEngineKind::Stt:
            return stt;
        case VoiceEngineKind::Tts:
            return tts;
    }
    return tts;
}

VoiceConfig VoiceConfig::suggested_defaults() {
    VoiceConfig config;
    config.enabled = false; // H-03: text-only until explicitly enabled
    // M-23 (owner 2026-12-30): shipped code default is "Hey Hermes".
    // Existing live configs keep whatever phrase they already saved
    // (the owner's own setup stays "Hey Assistant" until he changes it).
    config.wake.phrase = "Hey Hermes";
    // M-14 (owner 2026-12-30): dedicated KWS model dir is the wake
    // asset (sherpa-onnx zipformer-gigaspeech 3.3M). The spotter
    // streams it as primary and confirms hits with the STT stack;
    // wake setup pulls this model AND the Parakeet stack.
    config.wake.local_model_path =
        (companion_voice_models_dir(VoiceEngineKind::Wake) / kWakeKwsModelDirName).string();
    config.stt.local_command = "parakeet-cli transcribe --model {model} --input {wav} --decoder tdt --json";
    config.stt.local_model_path =
        (companion_voice_models_dir(VoiceEngineKind::Stt) / "tdt_ctc-110m-q8_0.gguf").string();
    // Pocket TTS 18.2M: {model} is the pinned standalone binary voice
    // setup installs; --text={text} (equals form) keeps leading-dash
    // prose from being parsed as a CLI flag. --max-tokens 500 lifts
    // the binary's 50-token default, which silently truncated long
    // chunks (latter half of a reply missing). Weights land in the HF
    // cache on first use (setup pre-warms them).
    config.tts.local_command =
        "{model} generate --language english_18m_2026-10 --voice {voice} "
        "--text={text} --output-path {wav_out} --max-tokens 500 -q";
    config.tts.local_model_path = pocket_tts_binary_path().string();
    config.tts.voice = kPocketTtsDefaultVoice;
    return config;
}

const std::vector<std::string>& pocket_tts_voices() {
    // The 27 predefined voices of english_18m_2026-10 (alba is the
    // built-in default). Two recordings (jean, cosette) are CC-BY-NC;
    // everything else is CC-BY/CC0/not-stated upstream. Kept in code so
    // the settings dropdown and voice_configure share one catalog.
    static const std::vector<std::string> voices = {
        "alba",     "anna",    "azelma",  "bill_boerst", "caro_davy", "charles",
        "cosette",  "daan",    "eponine", "estelle",     "eve",       "fantine",
        "george",   "giovanni", "jane",    "javert",      "jean",      "juergen",
        "lola",     "marius",  "mary",    "michael",     "paul",      "peter_yearsley",
        "rafael",   "stuart_bell", "vera",
    };
    return voices;
}

bool pocket_tts_is_catalog_voice(const std::string& voice) {
    const std::vector<std::string>& voices = pocket_tts_voices();
    return std::find(voices.begin(), voices.end(), voice) != voices.end();
}

std::filesystem::path pocket_tts_binary_path() {
#if defined(__aarch64__)
    constexpr const char* kSubdir = "pocket-tts-3.3.0-aarch64-unknown-linux-gnu";
#else
    constexpr const char* kSubdir = "pocket-tts-3.3.0-x86_64-unknown-linux-gnu";
#endif
    return companion_voice_models_dir(VoiceEngineKind::Tts) / "pocket-tts-runtime" /
           kSubdir / "pocket-tts";
}

std::string VoiceConfig::to_json() const {
    JsonObject root;
    JsonObject wake_json;
    JsonObject stt_json;
    JsonObject tts_json;
    engine_to_json(wake, wake_json);
    engine_to_json(stt, stt_json);
    engine_to_json(tts, tts_json);
    root.emplace_back("enabled", JsonValue(enabled));
    root.emplace_back("wake", JsonValue(std::move(wake_json)));
    root.emplace_back("stt", JsonValue(std::move(stt_json)));
    root.emplace_back("tts", JsonValue(std::move(tts_json)));
    JsonObject reflex_json;
    reflex_json.emplace_back("mute", JsonValue(mute_phrase));
    reflex_json.emplace_back("wait", JsonValue(wait_phrase));
    reflex_json.emplace_back("new_session", JsonValue(new_session_phrase));
    root.emplace_back("reflex_phrases", JsonValue(std::move(reflex_json)));
    JsonObject live_json;
    live_json.emplace_back("mode", JsonValue(live_voice_mode_name(live_mode)));
    live_json.emplace_back("model", JsonValue(live_model));
    if (!live_endpoint.empty()) {
        live_json.emplace_back("endpoint", JsonValue(live_endpoint));
    }
    live_json.emplace_back("voice", JsonValue(live_voice));
    live_json.emplace_back("mirror_to_home", JsonValue(live_mirror_to_home));
    root.emplace_back("live", JsonValue(std::move(live_json)));
    return JsonValue(std::move(root)).dump();
}

bool VoiceConfig::from_json(const std::string& text, std::string& error) {
    const auto parsed = JsonValue::parse(text, &error);
    if (!parsed.has_value() || !parsed->is_object()) {
        if (error.empty()) {
            error = "voice config root is not an object";
        }
        return false;
    }
    VoiceConfig next = suggested_defaults();
    const auto apply = [&](const char* key, VoiceEngineConfig& target) {
        const JsonValue* section = parsed->find(key);
        if (section != nullptr && !engine_from_json(section, target)) {
            error = std::string("invalid voice engine section: ") + key;
            return false;
        }
        return true;
    };
    if (!apply("wake", next.wake) || !apply("stt", next.stt) || !apply("tts", next.tts)) {
        return false;
    }
    // Reflex phrases: absent section keeps defaults; present fields
    // must be strings (never silently cleared, like engine fields).
    if (const JsonValue* reflex = parsed->find("reflex_phrases"); reflex != nullptr) {
        if (!reflex->is_object()) {
            error = "invalid voice reflex_phrases section";
            return false;
        }
        const auto reflex_field = [&](const char* key, std::string& target) {
            const JsonValue* field = reflex->find(key);
            if (field == nullptr) {
                return true;
            }
            if (!field->is_string()) {
                error = std::string("reflex_phrases.") + key + " must be a string";
                return false;
            }
            target = field->as_string();
            return true;
        };
        if (!reflex_field("mute", next.mute_phrase) ||
            !reflex_field("wait", next.wait_phrase) ||
            !reflex_field("new_session", next.new_session_phrase)) {
            return false;
        }
    }
    // One-way migration off the old Linnet default stack: a local TTS
    // section still pointing at linnet-tts (adapter, venv python, or a
    // linnet-en-* voice) is the pre-Pocket suggested default, not a
    // deliberate custom engine — repoint it at the Pocket 18.2M
    // defaults. Cloud sections and deliberate custom local commands
    // that never mention Linnet are untouched.
    if (next.tts.backend == VoiceBackend::Local) {
        const std::string& command = next.tts.local_command;
        const std::string& model = next.tts.local_model_path;
        const bool legacy_linnet =
            command.find("linnet") != std::string::npos ||
            model.find("linnet") != std::string::npos ||
            next.tts.voice.rfind("linnet-", 0) == 0;
        if (legacy_linnet) {
            const VoiceConfig defaults = suggested_defaults();
            next.tts.local_command = defaults.tts.local_command;
            next.tts.local_model_path = defaults.tts.local_model_path;
            next.tts.voice = defaults.tts.voice;
        }
    }
    // Pocket configs minted before --max-tokens existed: the binary's
    // 50-token default truncates long chunks mid-reply. Append the
    // lift once (idempotent migration, local pocket commands only).
    if (next.tts.backend == VoiceBackend::Local &&
        next.tts.local_command.find("english_18m_2026-10") != std::string::npos &&
        next.tts.local_command.find("--max-tokens") == std::string::npos) {
        next.tts.local_command += " --max-tokens 500";
    }
    // Live-mode section: absent keeps Standard defaults (pre-Live configs
    // must not silently start streaming audio to a cloud live model).
    if (const JsonValue* live = parsed->find("live"); live != nullptr) {
        if (!live->is_object()) {
            error = "invalid voice live section";
            return false;
        }
        if (const JsonValue* mode_field = live->find("mode"); mode_field != nullptr) {
            if (!mode_field->is_string() ||
                !parse_live_voice_mode(mode_field->as_string(), next.live_mode)) {
                error = "voice live.mode must be \"standard\" or \"live\"";
                return false;
            }
        }
        const auto live_str_field = [&](const char* key, std::string& target) {
            const JsonValue* field = live->find(key);
            if (field == nullptr) {
                return true;
            }
            if (!field->is_string() || field->as_string().empty()) {
                error = std::string("voice live.") + key + " must be a non-empty string";
                return false;
            }
            target = field->as_string();
            return true;
        };
        if (!live_str_field("model", next.live_model) ||
            !live_str_field("voice", next.live_voice)) {
            return false;
        }
        if (const JsonValue* endpoint = live->find("endpoint");
            endpoint != nullptr) {
            if (!endpoint->is_string()) {
                error = "voice live.endpoint must be a string";
                return false;
            }
            next.live_endpoint = endpoint->as_string(); // empty = Google default
        }
        if (const JsonValue* mirror = live->find("mirror_to_home"); mirror != nullptr) {
            if (!mirror->is_bool()) {
                error = "voice live.mirror_to_home must be a boolean";
                return false;
            }
            next.live_mirror_to_home = mirror->as_bool();
        }
    }
    if (const JsonValue* enabled_field = parsed->find("enabled"); enabled_field != nullptr) {
        if (!enabled_field->is_bool()) {
            error = "voice enabled must be a boolean";
            return false;
        }
        next.enabled = enabled_field->as_bool();
    } else {
        // Migration: a voice.json predating the flag was explicitly set
        // up by its owner — keep voice on rather than silently muting it,
        // and flag it so the surface gives a loud one-time notice.
        next.enabled = true;
        next.migrated_legacy_enabled = true;
    }
    *this = std::move(next);
    return true;
}

bool VoiceConfig::load_from(const std::filesystem::path& path, std::string& error) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        *this = suggested_defaults();
        return true; // first run: suggested local defaults, nothing persisted yet
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > 1024 * 1024) {
        error = "voice config too large or unreadable: " + path.string();
        return false;
    }
    std::ifstream in(path);
    if (!in) {
        error = "cannot open voice config: " + path.string();
        return false;
    }
    const std::string text{std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>()};
    return from_json(text, error);
}

bool VoiceConfig::save_to(const std::filesystem::path& path, std::string& error) const {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) {
        error = "cannot create voice config dir: " + path.parent_path().string();
        return false;
    }
    const std::filesystem::path tmp = path.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) {
            error = "cannot write voice config temp: " + tmp.string();
            return false;
        }
        out << to_json() << '\n';
        out.flush();
        if (!out) {
            error = "voice config write failed: " + tmp.string();
            std::filesystem::remove(tmp, ec);
            return false;
        }
        out.close();
        if (!out) {
            error = "voice config close failed: " + tmp.string();
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    {
        const int fd = ::open(tmp.c_str(), O_RDONLY);
        if (fd >= 0) {
            ::fsync(fd);
            ::close(fd);
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        error = "cannot install voice config: " + path.string();
        std::filesystem::remove(tmp, ec);
        return false;
    }
    {
        const int dir_fd = ::open(path.parent_path().string().c_str(), O_RDONLY);
        if (dir_fd >= 0) {
            ::fsync(dir_fd);
            ::close(dir_fd);
        }
    }
    return true;
}

std::filesystem::path companion_voice_dir() {
    return xdg_path("XDG_STATE_HOME", ".local/state") / "realmheart" / "companion";
}

std::filesystem::path companion_voice_config_path() {
    return companion_voice_dir() / "voice.json";
}

std::filesystem::path companion_voice_models_dir(VoiceEngineKind kind) {
    return companion_voice_dir() / "voice-models" / voice_engine_name(kind);
}

} // namespace realmheart::services::companion
