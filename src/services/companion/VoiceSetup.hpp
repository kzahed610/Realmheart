#pragma once

#include "core/Command.hpp"
#include "services/companion/VoiceConfig.hpp"

#include <filesystem>
#include <functional>
#include <string>

namespace realmheart::services::companion {

struct VoiceSetupResult {
    bool ok = false;
    std::string engine;        // "wake" / "stt" / "tts"
    std::string detail;        // success: what is ready where
    std::string error;         // failure: structured detail for Hermes/UI
    std::string installed_path;
};

using VoiceFetcher = std::function<bool(const std::string& url, const std::string& dest_path,
                                        int deadline_seconds, std::string& error)>;
using VoiceExtractor = std::function<bool(const std::string& archive_path,
                                          const std::string& dest_dir, std::string& error)>;

[[nodiscard]] VoiceFetcher default_voice_fetcher();
[[nodiscard]] VoiceExtractor default_voice_extractor();

// Pull the suggested local wake model (Sherpa-ONNX KWS gigaspeech) into
// models_dir and verify the expected files landed. Idempotent: a complete
// existing install short-circuits without downloading.
[[nodiscard]] VoiceSetupResult pull_wake_model(const std::filesystem::path& models_dir,
                                                VoiceFetcher fetcher = {},
                                                VoiceExtractor extractor = {});

// Pull the STT runtime (transcribe.cpp) and Parakeet 110M GGUF. Returns the
// discovered transcribe-cli binary path in installed_path on success.
[[nodiscard]] VoiceSetupResult pull_stt_stack(const std::filesystem::path& models_dir,
                                              VoiceFetcher fetcher = {},
                                              VoiceExtractor extractor = {});

// Linnet TTS has no single-file release artifact; setup verifies a local
// install (adapter script + model + tokenizer + voices) and reports
// precisely what is missing.
[[nodiscard]] VoiceSetupResult probe_linnet_tts(const VoiceEngineConfig& config);
[[nodiscard]] VoiceSetupResult setup_engine(VoiceEngineKind kind, const VoiceConfig& config,
                                            VoiceFetcher fetcher = {},
                                            VoiceExtractor extractor = {});

// Presence probes for status reporting (no network, no execution).
[[nodiscard]] bool wake_model_ready(const std::filesystem::path& models_dir);
[[nodiscard]] bool stt_binary_ready(const std::string& command_template);

} // namespace realmheart::services::companion
