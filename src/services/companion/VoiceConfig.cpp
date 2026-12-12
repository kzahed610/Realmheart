#include "services/companion/VoiceConfig.hpp"

#include "services/companion/GatewayProtocol.hpp"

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
    config.wake.phrase = "Hey Assistant";
    // L-27: the windowed-ASR spotter verifies phrases against the STT
    // stack (spotter_server probes the STT model + parakeet-server);
    // there is no sherpa KWS model. The old default pointed at a
    // sherpa directory nothing downloads or probes — repurposed to
    // the asset the spotter actually needs. (Phrase unchanged per
    // owner direction: wake-word rebase is parked separately.)
    config.wake.local_model_path =
        (companion_voice_models_dir(VoiceEngineKind::Stt) / "tdt_ctc-110m-q8_0.gguf").string();
    config.stt.local_command = "parakeet-cli transcribe --model {model} --input {wav} --decoder tdt --json";
    config.stt.local_model_path =
        (companion_voice_models_dir(VoiceEngineKind::Stt) / "tdt_ctc-110m-q8_0.gguf").string();
    config.tts.local_command = "{adapter} --input {text_file} --output {wav_out} --voice {voice}";
    config.tts.local_model_path = "~/.local/share/linnet-tts/hermes_adapter.py";
    config.tts.voice = "linnet-en-f1";
    return config;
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
    if (const JsonValue* enabled_field = parsed->find("enabled"); enabled_field != nullptr) {
        if (!enabled_field->is_bool()) {
            error = "voice enabled must be a boolean";
            return false;
        }
        next.enabled = enabled_field->as_bool();
    } else {
        // Migration: a voice.json predating the flag was explicitly set
        // up by its owner — keep voice on rather than silently muting it.
        next.enabled = true;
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
