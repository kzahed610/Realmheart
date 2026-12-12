#pragma once

#include <filesystem>
#include <string>

namespace realmheart::services::companion {

enum class VoiceBackend { Local, Cloud };
enum class VoiceEngineKind { Wake, Stt, Tts };

[[nodiscard]] const char* voice_backend_name(VoiceBackend backend);
[[nodiscard]] const char* voice_engine_name(VoiceEngineKind kind);
[[nodiscard]] bool parse_voice_backend(const std::string& text, VoiceBackend& out);
[[nodiscard]] bool parse_voice_engine(const std::string& text, VoiceEngineKind& out);

// Per-engine provider slot. Local engines run a command template with
// {placeholder} substitution; cloud engines POST to an endpoint. The API
// key is never stored here — only the environment variable that holds it.
struct VoiceEngineConfig {
    VoiceBackend backend = VoiceBackend::Local;
    std::string local_command;    // argv template, whitespace-split
    std::string local_model_path; // model file or model directory
    std::string voice;            // TTS voice name (local or cloud)
    std::string phrase;           // wake phrase (no retraining needed)
    std::string cloud_endpoint;   // full URL
    std::string cloud_model;      // provider model string
    std::string cloud_api_key_env;
};

struct VoiceConfig {
    // H-03: consent gate for the always-on microphone. Fresh installs
    // (no voice.json yet) start disabled/text-only until onboarding or
    // voice_configure enables voice; a pre-existing voice.json without
    // the field migrates to enabled (it was explicitly set up).
    bool enabled = false;
    VoiceEngineConfig wake;
    VoiceEngineConfig stt;
    VoiceEngineConfig tts;

    [[nodiscard]] const VoiceEngineConfig& for_kind(VoiceEngineKind kind) const;
    VoiceEngineConfig& for_kind(VoiceEngineKind kind);

    // Suggested defaults: local engines everywhere (windowed-ASR wake
    // spotter over the Parakeet STT stack, Parakeet 110M STT, Linnet
    // TTS; L-27). Suggestions only — the user's configured choice
    // always wins and can be switched at any time.
    [[nodiscard]] static VoiceConfig suggested_defaults();

    [[nodiscard]] bool load_from(const std::filesystem::path& path, std::string& error);
    [[nodiscard]] bool save_to(const std::filesystem::path& path, std::string& error) const;
    [[nodiscard]] std::string to_json() const;
    [[nodiscard]] bool from_json(const std::string& text, std::string& error);
};

// $XDG_STATE_HOME/realmheart/companion (fallback ~/.local/state/realmheart/companion)
[[nodiscard]] std::filesystem::path companion_voice_dir();
[[nodiscard]] std::filesystem::path companion_voice_config_path();
[[nodiscard]] std::filesystem::path companion_voice_models_dir(VoiceEngineKind kind);

} // namespace realmheart::services::companion
