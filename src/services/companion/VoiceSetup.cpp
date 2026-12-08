#include "services/companion/VoiceSetup.hpp"

#include <gio/gio.h>

#include <fstream>
#include <sstream>

namespace realmheart::services::companion {
namespace {

constexpr const char* kWakeUrl =
    "https://github.com/k2-fsa/sherpa-onnx/releases/download/kws-models/"
    "sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01.tar.bz2";
constexpr const char* kWakeSha256 =
    "f170013b4716e41b62b9bfd809687c207cef798ef9bc6534d524e17af9b6561a";
constexpr const char* kWakeDirName = "sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01";

constexpr const char* kSttRuntimeUrlX64 =
    "https://github.com/handy-computer/transcribe.cpp/releases/download/v0.6.0/"
    "transcribe-native-0.6.0-linux-x86_64-cpu-vulkan.tar.gz";
constexpr const char* kSttRuntimeUrlArm =
    "https://github.com/handy-computer/transcribe.cpp/releases/download/v0.6.0/"
    "transcribe-native-0.6.0-linux-aarch64-cpu-vulkan.tar.gz";
constexpr const char* kSttModelUrl =
    "https://huggingface.co/handy-computer/parakeet-tdt_ctc-110m-gguf/resolve/main/"
    "parakeet-tdt_ctc-110m-Q8_0.gguf";
constexpr const char* kSttModelName = "parakeet-tdt_ctc-110m-Q8_0.gguf";

[[nodiscard]] std::string sha256_file(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return {};
    }
    GChecksum* checksum = g_checksum_new(G_CHECKSUM_SHA256);
    char buffer[65536];
    while (in) {
        in.read(buffer, sizeof(buffer));
        const std::streamsize got = in.gcount();
        if (got > 0) {
            g_checksum_update(checksum, reinterpret_cast<const guchar*>(buffer),
                              static_cast<gsize>(got));
        }
    }
    const char* digest = g_checksum_get_string(checksum);
    std::string out = digest != nullptr ? digest : "";
    g_checksum_free(checksum);
    return out;
}

[[nodiscard]] bool dir_has_suffix_file(const std::filesystem::path& dir,
                                       const std::string& suffix) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return false;
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (entry.is_regular_file(ec) &&
            name.size() >= suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] VoiceSetupResult setup_error(const char* engine, std::string message) {
    VoiceSetupResult result;
    result.engine = engine;
    result.error = std::move(message);
    return result;
}

[[nodiscard]] VoiceSetupResult setup_ok(const char* engine, std::string detail,
                                        std::filesystem::path installed) {
    VoiceSetupResult result;
    result.ok = true;
    result.engine = engine;
    result.detail = std::move(detail);
    result.installed_path = installed.string();
    return result;
}

// Download to dest (directly or via .part + rename), enforce cap and digest.
[[nodiscard]] bool fetch_verified(const std::string& url, const std::filesystem::path& dest,
                                  const std::string& expected_sha256, std::uintmax_t max_bytes,
                                  int deadline_seconds, const VoiceFetcher& fetcher,
                                  std::string& error) {
    std::error_code ec;
    std::filesystem::create_directories(dest.parent_path(), ec);
    const std::filesystem::path part = dest.string() + ".part";
    if (!fetcher(url, part.string(), deadline_seconds, error)) {
        std::filesystem::remove(part, ec);
        return false;
    }
    const auto size = std::filesystem::file_size(part, ec);
    if (ec || size == 0 || size > max_bytes) {
        error = "download size out of bounds for " + url;
        std::filesystem::remove(part, ec);
        return false;
    }
    if (!expected_sha256.empty()) {
        const std::string digest = sha256_file(part);
        if (digest != expected_sha256) {
            error = "sha256 mismatch for " + url + " (got " + digest + ")";
            std::filesystem::remove(part, ec);
            return false;
        }
    }
    std::filesystem::rename(part, dest, ec);
    if (ec) {
        error = "cannot install download to " + dest.string();
        return false;
    }
    return true;
}

[[nodiscard]] std::string host_arch() {
    core::CommandOptions options;
    options.deadline = std::chrono::milliseconds(5000);
    const core::CommandResult result = core::run_capture({"uname", "-m"}, options);
    return result.succeeded() ? core::trim(result.output) : std::string{};
}

[[nodiscard]] std::optional<std::filesystem::path> find_named_file(
    const std::filesystem::path& root, const std::string& filename) {
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) {
        return std::nullopt;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) {
        if (entry.is_regular_file(ec) && entry.path().filename() == filename) {
            return entry.path();
        }
    }
    return std::nullopt;
}

} // namespace

VoiceFetcher default_voice_fetcher() {
    return [](const std::string& url, const std::string& dest_path, int deadline_seconds,
              std::string& error) {
        core::CommandOptions options;
        options.deadline = std::chrono::seconds(deadline_seconds);
        options.terminate_grace = std::chrono::milliseconds(500);
        options.max_output_bytes = 64 * 1024;
        const core::CommandResult result = core::run_capture(
            {"curl", "-fsSL", "--connect-timeout", "30", "-o", dest_path, url}, options);
        if (!result.succeeded()) {
            error = "download failed for " + url + ": " +
                    core::command_failure_detail(result, "curl failure");
            return false;
        }
        return true;
    };
}

VoiceExtractor default_voice_extractor() {
    return [](const std::string& archive_path, const std::string& dest_dir,
              std::string& error) {
        core::CommandOptions options;
        options.deadline = std::chrono::seconds(600);
        options.max_output_bytes = 64 * 1024;
        const core::CommandResult result =
            core::run_capture({"tar", "-xf", archive_path, "-C", dest_dir}, options);
        if (!result.succeeded()) {
            error = "extract failed for " + archive_path + ": " +
                    core::command_failure_detail(result, "tar failure");
            return false;
        }
        return true;
    };
}

bool wake_model_ready(const std::filesystem::path& models_dir) {
    const std::filesystem::path dir = models_dir / kWakeDirName;
    return dir_has_suffix_file(dir, ".onnx") &&
           std::filesystem::exists(dir / "tokens.txt") &&
           std::filesystem::exists(dir / "keywords.txt");
}

VoiceSetupResult pull_wake_model(const std::filesystem::path& models_dir,
                                 VoiceFetcher fetcher, VoiceExtractor extractor) {
    if (!fetcher) {
        fetcher = default_voice_fetcher();
    }
    if (!extractor) {
        extractor = default_voice_extractor();
    }
    if (wake_model_ready(models_dir)) {
        return setup_ok("wake", "sherpa-onnx KWS model already present",
                        models_dir / kWakeDirName);
    }
    const std::filesystem::path archive = models_dir / "wake-model.tar.bz2";
    std::string error;
    if (!fetch_verified(kWakeUrl, archive, kWakeSha256, 64ull * 1024 * 1024, 600, fetcher,
                        error)) {
        return setup_error("wake", error);
    }
    std::error_code ec;
    std::filesystem::create_directories(models_dir, ec);
    if (!extractor(archive.string(), models_dir.string(), error)) {
        return setup_error("wake", error);
    }
    std::filesystem::remove(archive, ec);
    if (!wake_model_ready(models_dir)) {
        return setup_error("wake",
                           "extracted archive does not contain the expected KWS model files");
    }
    return setup_ok("wake", "sherpa-onnx KWS model installed (16.8 MB, sha256 verified)",
                    models_dir / kWakeDirName);
}

VoiceSetupResult pull_stt_stack(const std::filesystem::path& models_dir,
                                VoiceFetcher fetcher, VoiceExtractor extractor) {
    if (!fetcher) {
        fetcher = default_voice_fetcher();
    }
    if (!extractor) {
        extractor = default_voice_extractor();
    }
    const std::filesystem::path runtime_dir = models_dir / "stt-runtime";
    const std::filesystem::path model_path = models_dir / kSttModelName;
    std::string error;

    std::optional<std::filesystem::path> binary = find_named_file(runtime_dir, "transcribe-cli");
    if (!binary.has_value()) {
        const std::string arch = host_arch();
        const char* url = arch.rfind("aarch64", 0) == 0 ? kSttRuntimeUrlArm : kSttRuntimeUrlX64;
        const std::filesystem::path archive = models_dir / "stt-runtime.tar.gz";
        if (!fetch_verified(url, archive, "", 256ull * 1024 * 1024, 900, fetcher, error)) {
            return setup_error("stt", error);
        }
        std::error_code ec;
        std::filesystem::create_directories(runtime_dir, ec);
        if (!extractor(archive.string(), runtime_dir.string(), error)) {
            return setup_error("stt", error);
        }
        std::filesystem::remove(archive, ec);
        binary = find_named_file(runtime_dir, "transcribe-cli");
        if (!binary.has_value()) {
            return setup_error("stt",
                               "extracted runtime does not contain transcribe-cli");
        }
    }
    if (!std::filesystem::exists(model_path) ||
        std::filesystem::file_size(model_path) == 0) {
        if (!fetch_verified(kSttModelUrl, model_path, "", 512ull * 1024 * 1024, 3600, fetcher,
                            error)) {
            return setup_error("stt", error);
        }
    }
    return setup_ok("stt",
                    "parakeet runtime + 110M GGUF ready (transcribe-cli: " +
                        binary->string() + ")",
                    *binary);
}

VoiceSetupResult probe_linnet_tts(const VoiceEngineConfig& config) {
    // Conventional install locations, in priority order. The configured
    // model path (adapter script) wins when set.
    std::vector<std::filesystem::path> candidates;
    if (!config.local_model_path.empty()) {
        candidates.emplace_back(config.local_model_path); // configured path is authoritative
    } else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        candidates.emplace_back(std::filesystem::path(home) /
                                ".local/share/linnet-tts/hermes_adapter.py");
    }
    for (const auto& adapter : candidates) {
        const std::filesystem::path base = adapter.parent_path();
        const std::filesystem::path models = base / "models";
        const bool adapter_ok = std::filesystem::exists(adapter);
        const bool model_ok = dir_has_suffix_file(models, ".safetensors");
        const bool tokenizer_ok = std::filesystem::exists(models / "tokenizer.model");
        if (adapter_ok && model_ok && tokenizer_ok) {
            return setup_ok("tts", "linnet install complete", adapter);
        }
        if (adapter_ok || model_ok || tokenizer_ok) {
            return setup_error(
                "tts", "linnet install incomplete under " + base.string() +
                           ": adapter=" + std::string(adapter_ok ? "ok" : "missing") +
                           " model=" + std::string(model_ok ? "ok" : "missing") +
                           " tokenizer=" + std::string(tokenizer_ok ? "ok" : "missing"));
        }
    }
    return setup_error("tts",
                       "linnet not found (expected ~/.local/share/linnet-tts with "
                       "hermes_adapter.py + models/); install linnet-en-35m there, or "
                       "switch the TTS engine to a cloud endpoint");
}

VoiceSetupResult setup_engine(VoiceEngineKind kind, const VoiceConfig& config,
                              VoiceFetcher fetcher, VoiceExtractor extractor) {
    switch (kind) {
        case VoiceEngineKind::Wake:
            return pull_wake_model(companion_voice_models_dir(VoiceEngineKind::Wake),
                                   std::move(fetcher), std::move(extractor));
        case VoiceEngineKind::Stt:
            return pull_stt_stack(companion_voice_models_dir(VoiceEngineKind::Stt),
                                  std::move(fetcher), std::move(extractor));
        case VoiceEngineKind::Tts:
            return probe_linnet_tts(config.for_kind(VoiceEngineKind::Tts));
    }
    return setup_error("tts", "unknown voice engine");
}

bool stt_binary_ready(const std::string& command_template) {
    if (command_template.empty()) {
        return false;
    }
    std::istringstream tokens(command_template);
    std::string program;
    tokens >> program;
    if (program.empty()) {
        return false;
    }
    if (program.find('/') != std::string::npos) {
        return std::filesystem::exists(program);
    }
    return core::find_in_path(program).has_value();
}

} // namespace realmheart::services::companion
