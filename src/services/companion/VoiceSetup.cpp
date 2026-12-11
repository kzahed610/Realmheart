#include "services/companion/VoiceSetup.hpp"

#include <gio/gio.h>
#include <unistd.h>

#include <fstream>
#include <sstream>

namespace realmheart::services::companion {
namespace {

// parakeet.cpp v0.5.0 release binaries (mudler/parakeet.cpp) — the runtime
// paired with the mudler GGUF conversions below. The same pulled stack
// serves STT (parakeet-cli) and wake spotting (parakeet-server windows).
constexpr const char* kSttRuntimeUrlX64 =
    "https://github.com/mudler/parakeet.cpp/releases/download/v0.5.0/"
    "parakeet-v0.5.0-bin-linux-vulkan-x64.tar.gz";
constexpr const char* kSttRuntimeSha256X64 =
    "36c8d4b93594ec18928c9c76b02e04b2d738e859deda8b5e3944bb34fc0646eb";
constexpr const char* kSttRuntimeUrlArm =
    "https://github.com/mudler/parakeet.cpp/releases/download/v0.5.0/"
    "parakeet-v0.5.0-bin-linux-vulkan-arm64.tar.gz";
constexpr const char* kSttRuntimeSha256Arm =
    "b95483070eb87ed144b9f39826a69fb67ea516c68aacc4fcf13a121a746ad7e4";
constexpr const char* kSttModelUrl =
    "https://huggingface.co/mudler/parakeet-cpp-gguf/resolve/main/tdt_ctc-110m-q8_0.gguf";
constexpr const char* kSttModelSha256 =
    "614feee3a990cf0e672b0314f4da0c80ae8da9094507f5ccb7c42e43b5fc5a12";
constexpr const char* kSttModelName = "tdt_ctc-110m-q8_0.gguf";
constexpr const char* kSttBinaryName = "parakeet-cli";

[[nodiscard]] bool cancelled_now(const std::atomic<bool>* cancelled) {
    return cancelled != nullptr && cancelled->load();
}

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

// Regular file, not a symlink/dir, at least min_bytes.
[[nodiscard]] bool probe_file(const std::filesystem::path& path, std::uintmax_t min_bytes) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec || !std::filesystem::is_regular_file(status)) {
        return false;
    }
    const auto size = std::filesystem::file_size(path, ec);
    return !ec && size >= min_bytes;
}

[[nodiscard]] bool dir_has_suffix_file(const std::filesystem::path& dir,
                                       const std::string& suffix,
                                       std::uintmax_t min_bytes = 1) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return false;
    }
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (probe_file(entry.path(), min_bytes) && name.size() >= suffix.size() &&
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

[[nodiscard]] VoiceSetupResult setup_cancelled(const char* engine) {
    return setup_error(engine, "setup cancelled");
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

// Download to dest (via .part + rename), enforce cap and REQUIRED digest.
[[nodiscard]] bool fetch_verified(const std::string& url, const std::filesystem::path& dest,
                                  const std::string& expected_sha256, std::uintmax_t max_bytes,
                                  int deadline_seconds, const VoiceFetcher& fetcher,
                                  const std::atomic<bool>* cancelled, std::string& error) {
    if (expected_sha256.empty()) {
        error = "refusing unpinned artifact download: " + url;
        return false;
    }
    if (cancelled_now(cancelled)) {
        error = "setup cancelled";
        return false;
    }
    std::error_code ec;
    if (!dest.parent_path().empty()) {
        std::filesystem::create_directories(dest.parent_path(), ec);
        if (ec) {
            error = "cannot create download dir: " + dest.parent_path().string();
            return false;
        }
    }
    const std::filesystem::path part = dest.string() + ".part";
    if (!fetcher(url, part.string(), deadline_seconds, max_bytes, error)) {
        std::filesystem::remove(part, ec);
        return false;
    }
    const auto size = std::filesystem::file_size(part, ec);
    if (ec || size == 0 || size > max_bytes) {
        error = "download size out of bounds for " + url;
        std::filesystem::remove(part, ec);
        return false;
    }
    if (sha256_file(part) != expected_sha256) {
        error = "sha256 mismatch for " + url;
        std::filesystem::remove(part, ec);
        return false;
    }
    std::filesystem::rename(part, dest, ec);
    if (ec) {
        error = "cannot install download to " + dest.string();
        std::filesystem::remove(part, ec);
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

[[nodiscard]] std::optional<std::filesystem::path> find_named_executable(
    const std::filesystem::path& root, const std::string& filename) {
    std::error_code ec;
    if (!std::filesystem::is_directory(root, ec)) {
        return std::nullopt;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) {
        if (entry.path().filename() != filename || !probe_file(entry.path(), 1)) {
            continue;
        }
        const auto perms = entry.status(ec).permissions();
        using Perms = std::filesystem::perms;
        if ((perms & (Perms::owner_exec | Perms::group_exec | Perms::others_exec)) !=
            Perms::none) {
            return entry.path();
        }
    }
    return std::nullopt;
}

} // namespace

VoiceFetcher default_voice_fetcher(const std::atomic<bool>* cancelled) {
    return [cancelled](const std::string& url, const std::string& dest_path,
                       int deadline_seconds, std::uintmax_t max_bytes, std::string& error) {
        core::CommandOptions options;
        options.deadline = std::chrono::seconds(deadline_seconds);
        options.terminate_grace = std::chrono::milliseconds(500);
        options.max_output_bytes = 64 * 1024;
        if (cancelled != nullptr) {
            options.cancelled = [cancelled]() { return cancelled->load(); };
        }
        const core::CommandResult result = core::run_capture(
            {"curl", "-fsSL", "--connect-timeout", "30", "--max-filesize",
             std::to_string(max_bytes), "-o", dest_path, url},
            options);
        if (!result.succeeded()) {
            error = "download failed for " + url + ": " +
                    core::command_failure_detail(result, "curl failure");
            return false;
        }
        return true;
    };
}

VoiceExtractor default_voice_extractor(const std::atomic<bool>* cancelled) {
    return [cancelled](const std::string& archive_path, const std::string& dest_dir,
                       std::string& error) {
        core::CommandOptions options;
        options.deadline = std::chrono::seconds(600);
        options.max_output_bytes = 64 * 1024;
        if (cancelled != nullptr) {
            options.cancelled = [cancelled]() { return cancelled->load(); };
        }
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

[[nodiscard]] std::string expand_home_path(const std::string& value) {
    if (value.rfind("~/", 0) == 0) {
        if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
            return std::string(home) + value.substr(1);
        }
    }
    return value;
}

std::optional<std::filesystem::path> spotter_server(const VoiceConfig& config) {
    const VoiceEngineConfig& stt = config.for_kind(VoiceEngineKind::Stt);
    const std::filesystem::path model(expand_home_path(stt.local_model_path));
    if (!probe_file(model, 1024 * 1024)) {
        return std::nullopt;
    }
    return find_named_executable(
        companion_voice_models_dir(VoiceEngineKind::Stt) / "stt-runtime", "parakeet-server");
}

VoiceSizeCaps voice_size_caps() {
    return VoiceSizeCaps{256ull * 1024 * 1024, 512ull * 1024 * 1024};
}

VoiceSetupResult pull_stt_stack(const std::filesystem::path& models_dir,
                                VoiceFetcher fetcher, VoiceExtractor extractor,
                                const std::atomic<bool>* cancelled,
                                const std::filesystem::path& model_dest_override) {
    if (!fetcher) {
        fetcher = default_voice_fetcher(cancelled);
    }
    if (!extractor) {
        extractor = default_voice_extractor(cancelled);
    }
    const std::filesystem::path runtime_dir = models_dir / "stt-runtime";
    const std::filesystem::path model_path =
        model_dest_override.empty()
            ? models_dir / kSttModelName
            : std::filesystem::path(expand_home_path(model_dest_override.string()));
    std::string error;

    std::optional<std::filesystem::path> binary =
        find_named_executable(runtime_dir, kSttBinaryName);
    if (!binary.has_value()) {
        if (cancelled_now(cancelled)) {
            return setup_cancelled("stt");
        }
        const std::string arch = host_arch();
        const bool is_x64 = arch == "x86_64" || arch == "amd64";
        const bool is_arm = arch == "aarch64" || arch == "arm64";
        if (!is_x64 && !is_arm) {
            return setup_error("stt", "unsupported architecture for parakeet runtime: " +
                                          (arch.empty() ? std::string("<unknown>") : arch));
        }
        const char* url = is_arm ? kSttRuntimeUrlArm : kSttRuntimeUrlX64;
        const char* digest = is_arm ? kSttRuntimeSha256Arm : kSttRuntimeSha256X64;
        const std::filesystem::path archive = models_dir / "stt-runtime.tar.gz";
        if (!fetch_verified(url, archive, digest, voice_size_caps().stt_runtime_max_bytes, 900, fetcher,
                            cancelled, error)) {
            return setup_error("stt", error);
        }
        if (cancelled_now(cancelled)) {
            std::error_code ec;
            std::filesystem::remove(archive, ec);
            return setup_cancelled("stt");
        }
        std::error_code ec;
        std::filesystem::create_directories(runtime_dir, ec);
        if (ec) {
            return setup_error("stt", "cannot create stt runtime dir");
        }
        if (!extractor(archive.string(), runtime_dir.string(), error)) {
            std::filesystem::remove(archive, ec);
            return setup_error("stt", error);
        }
        std::filesystem::remove(archive, ec);
        binary = find_named_executable(runtime_dir, kSttBinaryName);
        if (!binary.has_value()) {
            return setup_error("stt", "extracted runtime does not contain an executable " +
                                          std::string(kSttBinaryName));
        }
    }
    if (cancelled_now(cancelled)) {
        return setup_cancelled("stt");
    }
    const bool model_ok = probe_file(model_path, 1) && sha256_file(model_path) == kSttModelSha256;
    if (!model_ok) {
        if (!fetch_verified(kSttModelUrl, model_path, kSttModelSha256,
                            voice_size_caps().stt_model_max_bytes, 3600, fetcher, cancelled, error)) {
            return setup_error("stt", error);
        }
    }
    return setup_ok("stt",
                    "parakeet runtime + 110M GGUF ready (parakeet-cli: " + binary->string() +
                        ", model sha256 verified)",
                    *binary);
}

VoiceSetupResult probe_linnet_tts(const VoiceEngineConfig& config) {
    std::vector<std::filesystem::path> candidates;
    if (!config.local_model_path.empty()) {
        // Configured path is authoritative; expand a leading ~/ the same
        // way the template renderer and STT probe do (H-06).
        candidates.emplace_back(expand_home_path(config.local_model_path));
    } else if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
        candidates.emplace_back(std::filesystem::path(home) /
                                ".local/share/linnet-tts/hermes_adapter.py");
    }
    for (const auto& adapter : candidates) {
        const std::filesystem::path base = adapter.parent_path();
        const std::filesystem::path models = base / "models";
        const bool adapter_ok = probe_file(adapter, 16);
        const bool model_ok = dir_has_suffix_file(models, ".safetensors", 1024 * 1024);
        const bool tokenizer_ok = probe_file(models / "tokenizer.model", 16);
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
                              VoiceFetcher fetcher, VoiceExtractor extractor,
                              const std::atomic<bool>* cancelled) {
    switch (kind) {
        case VoiceEngineKind::Wake: {
            // The spotter verifies wake phrases with the Parakeet server
            // from the STT stack; wake setup therefore ensures that stack
            // (the KWS-model pull was evaluated and rejected on recall).
            const VoiceEngineConfig& stt = config.for_kind(VoiceEngineKind::Stt);
            return pull_stt_stack(companion_voice_models_dir(VoiceEngineKind::Stt),
                                  std::move(fetcher), std::move(extractor), cancelled,
                                  stt.local_model_path);
        }
        case VoiceEngineKind::Stt: {
            const VoiceEngineConfig& stt = config.for_kind(VoiceEngineKind::Stt);
            return pull_stt_stack(companion_voice_models_dir(VoiceEngineKind::Stt),
                                  std::move(fetcher), std::move(extractor), cancelled,
                                  stt.local_model_path);
        }
        case VoiceEngineKind::Tts:
            return probe_linnet_tts(config.for_kind(VoiceEngineKind::Tts));
    }
    return setup_error("tts", "unknown voice engine");
}

std::optional<std::filesystem::path> find_stt_binary(const std::filesystem::path& models_dir) {
    return find_named_executable(models_dir / "stt-runtime", kSttBinaryName);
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
        return probe_file(program, 1) && access(program.c_str(), X_OK) == 0;
    }
    return core::find_in_path(program).has_value();
}

} // namespace realmheart::services::companion
