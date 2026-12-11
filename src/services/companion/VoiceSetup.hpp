#pragma once

#include "core/Command.hpp"
#include "services/companion/VoiceConfig.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <optional>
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
// The wake spotter is a sliding-window Parakeet verifier served by
// parakeet-server from the STT runtime; readiness = server binary
// (executable) + configured STT model present.
[[nodiscard]] std::optional<std::filesystem::path> spotter_server(const VoiceConfig& config);
[[nodiscard]] bool stt_binary_ready(const std::string& command_template);
[[nodiscard]] std::optional<std::filesystem::path> find_stt_binary(
    const std::filesystem::path& models_dir);

// H-04: download size caps for the suggested local stack, disclosed in
// voice_status/onboarding before any pull. These are hard maxima the
// fetcher enforces, stated plainly ("up to"), not measured sizes.
struct VoiceSizeCaps {
    std::uintmax_t stt_runtime_max_bytes = 0;
    std::uintmax_t stt_model_max_bytes = 0;
};
[[nodiscard]] VoiceSizeCaps voice_size_caps();

} // namespace realmheart::services::companion
