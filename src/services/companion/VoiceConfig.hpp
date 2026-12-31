#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace realmheart::services::companion {

enum class VoiceBackend { Local, Cloud };
enum class VoiceEngineKind { Wake, Stt, Tts };

// Voice conversation mode (Settings → Voice). Standard = the chained
// wake→STT→Hermes→TTS pipeline; Live = Gemini Live speech-to-speech with
// Realmheart-owned audio/memory (PLAN-2026-12-25-live-duplex). The wake
// word fires whichever mode is selected; Standard is the default until
// the user explicitly opts into Live (key/profile disclosure lives in
// the widget Settings, Phase 3).
enum class LiveVoiceMode { Standard, Live };

[[nodiscard]] const char* live_voice_mode_name(LiveVoiceMode mode);
[[nodiscard]] bool parse_live_voice_mode(const std::string& text, LiveVoiceMode& out);

// Gemini Live defaults. Owner-switched 2026-12-26 (first live-mic test:
// gemini-3.8-live responded slowly and in the wrong language after the
// pre-setup audio loss; gemini-4-live is the drop-in replacement on the
// same endpoint with lower first-audio latency). Kore remains a valid
// core voice on 4-live. The model string stays user-configurable.
inline constexpr const char* kGeminiLiveDefaultModel = "gemini-4-live";
inline constexpr const char* kGeminiLiveDefaultVoice = "Kore";
// The 30 prebuilt voices for gemini-4-live (Google capabilities table;
// same catalog Hermes ships). Free text stays allowed via config for
// newly released voices; this catalog drives the Settings dropdown.
[[nodiscard]] const std::vector<std::string>& gemini_live_voices();
[[nodiscard]] bool gemini_live_is_catalog_voice(const std::string& voice);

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
    // H-03 (owner middle option 2026-12-30): a pre-flag voice.json
    // migrates to enabled=true AND sets this so the widget can give a
    // loud one-time notice (then persists the explicit field, so it
    // never repeats). Not serialized.
    bool migrated_legacy_enabled = false;
    VoiceEngineConfig wake;
    VoiceEngineConfig stt;
    VoiceEngineConfig tts;
    // Spoken-command phrases (Settings → Spoken commands). Persisted
    // so the user's wording survives restarts; synced into the core
    // reflex matcher on every load/change.
    std::string mute_phrase = "mute";
    std::string wait_phrase = "wait";
    std::string new_session_phrase; // empty = canonical forms only
    // Live-mode settings (persisted; absent section = Standard defaults).
    LiveVoiceMode live_mode = LiveVoiceMode::Standard;
    std::string live_model = kGeminiLiveDefaultModel;
    // Optional custom Gemini API root (installer/wizard-set; empty =
    // Google default). Live client derives token + WS URLs from it.
    std::string live_endpoint;
    std::string live_voice = kGeminiLiveDefaultVoice;
    // Mirror the epoch-end summary pointer note into HOME (plan §15).
    // Default on per owner decision; user-toggleable in Settings.
    bool live_mirror_to_home = true;

    [[nodiscard]] const VoiceEngineConfig& for_kind(VoiceEngineKind kind) const;
    VoiceEngineConfig& for_kind(VoiceEngineKind kind);

    // Suggested defaults: local engines everywhere (windowed-ASR wake
    // spotter over the Parakeet STT stack, Parakeet 110M STT, Pocket
    // TTS English 18.2M; L-27). Suggestions only — the user's configured
    // choice always wins and can be switched at any time.
    [[nodiscard]] static VoiceConfig suggested_defaults();

    [[nodiscard]] bool load_from(const std::filesystem::path& path, std::string& error);
    [[nodiscard]] bool save_to(const std::filesystem::path& path, std::string& error) const;
    [[nodiscard]] std::string to_json() const;
    [[nodiscard]] bool from_json(const std::string& text, std::string& error);
};

// Wake KWS model (M-14 spike winner, owner 2026-12-30): sherpa-onnx
// zipformer-gigaspeech 3.3M int8 set. Directory name under
// companion_voice_models_dir(Wake); wake.local_model_path points here
// and the spotter streams it as the primary listener (Parakeet
// confirms hits + strided fallback windows). See WAKE_BUDGET.md.
inline constexpr const char* kWakeKwsModelDirName =
    "sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01";

// Pocket TTS (Kyutai) suggested local TTS: the 18.2M-parameter English
// model (`english_18m_2026-10`: 15.6M flow LM + 2.6M decoder) run by the
// pinned standalone Rust binary pulled by voice setup. Weights/tokenizer
// and the predefined-voice embeddings are fetched by the binary into the
// shared Hugging Face cache on first use (setup pre-warms them).
inline constexpr const char* kPocketTtsLanguage = "english_18m_2026-10";
inline constexpr const char* kPocketTtsDefaultVoice = "alba";
[[nodiscard]] const std::vector<std::string>& pocket_tts_voices();
[[nodiscard]] bool pocket_tts_is_catalog_voice(const std::string& voice);
// Where voice setup installs the pinned pocket-tts binary (the suggested
// tts.local_model_path; the weights themselves live in the HF cache).
[[nodiscard]] std::filesystem::path pocket_tts_binary_path();

// $XDG_STATE_HOME/realmheart/companion (fallback ~/.local/state/realmheart/companion)
[[nodiscard]] std::filesystem::path companion_voice_dir();
[[nodiscard]] std::filesystem::path companion_voice_config_path();
[[nodiscard]] std::filesystem::path companion_voice_models_dir(VoiceEngineKind kind);

} // namespace realmheart::services::companion
