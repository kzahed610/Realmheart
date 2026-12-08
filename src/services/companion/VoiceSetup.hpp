#pragma once

#include "core/Command.hpp"
#include "services/companion/VoiceConfig.hpp"

#include <atomic>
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
                                        int deadline_seconds, std::uintmax_t max_bytes,
                                        std::string& error)>;
using VoiceExtractor = std::function<bool(const std::string& archive_path,
                                          const std::string& dest_dir, std::string& error)>;

[[nodiscard]] VoiceFetcher default_voice_fetcher(
    const std::atomic<bool>* cancelled = nullptr);
[[nodiscard]] VoiceExtractor default_voice_extractor(
    const std::atomic<bool>* cancelled = nullptr);

// Pull the suggested local wake model (Sherpa-ONNX KWS gigaspeech) into
// models_dir and verify the expected files landed. Idempotent: a complete
// existing install short-circuits without downloading. `cancelled`, when
// set, aborts between steps (and inside the default fetcher/extractor).
[[nodiscard]] VoiceSetupResult pull_wake_model(const std::filesystem::path& models_dir,
                                                VoiceFetcher fetcher = {},
                                                VoiceExtractor extractor = {},
                                                const std::atomic<bool>* cancelled = nullptr);

// Pull the STT runtime (parakeet.cpp) and Parakeet 110M GGUF; both
// SHA-256 pinned. `model_dest_override`, when non-empty, is where the GGUF
// lands instead of the default name inside models_dir. Returns the
// discovered parakeet-cli binary path in installed_path on success.
[[nodiscard]] VoiceSetupResult pull_stt_stack(const std::filesystem::path& models_dir,
                                              VoiceFetcher fetcher = {},
                                              VoiceExtractor extractor = {},
                                              const std::atomic<bool>* cancelled = nullptr,
                                              const std::filesystem::path& model_dest_override = {});

// Linnet TTS has no single-file release artifact; setup verifies a local
// install (adapter script + model + tokenizer + voices) and reports
// precisely what is missing.
[[nodiscard]] VoiceSetupResult probe_linnet_tts(const VoiceEngineConfig& config);
[[nodiscard]] VoiceSetupResult setup_engine(VoiceEngineKind kind, const VoiceConfig& config,
                                            VoiceFetcher fetcher = {},
                                            VoiceExtractor extractor = {},
                                            const std::atomic<bool>* cancelled = nullptr);

// Presence probes for status reporting (no network, no execution).
// Wake: exact expected files in the configured model dir (or the default
// models dir when the configured path does not hold them).
[[nodiscard]] bool wake_model_ready(const std::filesystem::path& models_dir);
[[nodiscard]] bool wake_model_ready_at(const std::filesystem::path& model_dir);
[[nodiscard]] bool stt_binary_ready(const std::string& command_template);
[[nodiscard]] std::optional<std::filesystem::path> find_stt_binary(
    const std::filesystem::path& models_dir);

} // namespace realmheart::services::companion
