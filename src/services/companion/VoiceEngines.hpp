#pragma once

#include "core/Command.hpp"
#include "services/companion/VoiceConfig.hpp"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace realmheart::services::companion {

struct EngineResult {
    bool ok = false;
    std::string text;  // STT transcript
    std::string error; // structured failure detail (surfaced to Hermes/UI)
};

class ISttEngine {
public:
    virtual ~ISttEngine() = default;
    // Utterance-level transcription of a WAV file (16 kHz mono expected;
    // engines that need other shapes fail with a structured error).
    [[nodiscard]] virtual EngineResult transcribe(const std::string& wav_path) = 0;
};

class ITtsEngine {
public:
    virtual ~ITtsEngine() = default;
    [[nodiscard]] virtual EngineResult synthesize(const std::string& text,
                                                  const std::string& wav_out_path) = 0;
};

using CommandRunner = std::function<core::CommandResult(const std::vector<std::string>&)>;
using HttpPoster = std::function<std::optional<std::string>(
    const std::string& url, const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& body, int deadline_ms, std::string& error)>;

[[nodiscard]] CommandRunner default_command_runner(int deadline_ms = 120000);
[[nodiscard]] HttpPoster default_http_poster();

// Shared endpoint validation (scheme/host/port/no-userinfo/no-control-or-
// space in the decoded path): used by configure-time checks, status
// readiness, and the HTTP client itself so the standards cannot diverge.
[[nodiscard]] bool voice_endpoint_valid(const std::string& url);

// L-10: true when a cloud engine's endpoint is plaintext http to a
// non-loopback host (audio/API key would traverse unencrypted).
// Status + configure surfaces warn from this single predicate.
[[nodiscard]] bool cloud_endpoint_plaintext_warning(const VoiceEngineConfig& engine);

// Split a command template on whitespace and substitute {key} placeholders.
// Returns nullopt on an unknown placeholder or a placeholder whose value is
// empty (a missing value must never silently shift argv), and a leading "~/"
// in substituted values expands against $HOME.
[[nodiscard]] std::optional<std::vector<std::string>> render_command_template(
    const std::string& templ, const std::map<std::string, std::string>& values);

// Pure request-shaping helpers (unit-tested without network).
[[nodiscard]] std::string build_multipart_body(
    const std::string& boundary,
    const std::vector<std::pair<std::string, std::string>>& fields,
    const std::string& file_field, const std::string& filename,
    const std::string& content_type, const std::string& file_bytes);
[[nodiscard]] std::string build_tts_json_body(const std::string& model, const std::string& text,
                                              const std::string& voice);
[[nodiscard]] std::optional<std::string> extract_stt_text(const std::string& json);

// Pure text shaping for playback: split a reply into speakable sentence
// chunks (<= 200 chars, clause fallback), strip light markdown. The
// chunker feeds the startup-buffer playback loop; subtitles show chunks.
[[nodiscard]] std::vector<std::string> voice_speak_chunks(const std::string& text);

[[nodiscard]] std::unique_ptr<ISttEngine> make_stt_engine(const VoiceEngineConfig& config,
                                                          CommandRunner runner = {},
                                                          HttpPoster poster = {});
[[nodiscard]] std::unique_ptr<ITtsEngine> make_tts_engine(const VoiceEngineConfig& config,
                                                          CommandRunner runner = {},
                                                          HttpPoster poster = {});

} // namespace realmheart::services::companion
