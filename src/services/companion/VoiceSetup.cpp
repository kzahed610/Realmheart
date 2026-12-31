#include "services/companion/VoiceSetup.hpp"

#include <gio/gio.h>
#include <unistd.h>

#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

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
// M-14 spike winner (2026-12-30): sherpa-onnx KWS zipformer-gigaspeech
// 3.3M tarball (GitHub kws-models release), SHA-256 pinned from the
// measured download. Contains float + int8 encoder/decoder/joiner.
constexpr const char* kWakeKwsUrl =
    "https://github.com/k2-fsa/sherpa-onnx/releases/download/kws-models/"
    "sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01.tar.bz2";
constexpr const char* kWakeKwsSha256 =
    "f170013b4716e41b62b9bfd809687c207cef798ef9bc6534d524e17af9b6561a";
constexpr const char* kWakeKwsEncoderInt8 =
    "encoder-epoch-12-avg-2-chunk-16-left-64.int8.onnx";
constexpr const char* kWakeKwsEncoderFloat =
    "encoder-epoch-12-avg-2-chunk-16-left-64.onnx";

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

// L-11: runtime-tree manifest. Extraction lands in a staging dir; we
// hash every regular file into .manifest.sha256 there, then rename
// into place. Reuse verifies the manifest (like the GGUF pin) — a
// legacy/partial/tampered tree without a valid manifest is distrusted
// and re-pulled, never silently executed.
constexpr const char* kRuntimeManifestName = ".manifest.sha256";

bool write_runtime_manifest(const std::filesystem::path& root, std::string& error) {
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) {
        if (entry.is_regular_file(ec) &&
            entry.path().filename() != kRuntimeManifestName) {
            files.push_back(entry.path());
        }
    }
    if (ec) {
        error = "runtime manifest: cannot list extracted files";
        return false;
    }
    std::sort(files.begin(), files.end());
    std::ofstream out(root / kRuntimeManifestName, std::ios::binary | std::ios::trunc);
    if (!out) {
        error = "runtime manifest: cannot write manifest";
        return false;
    }
    for (const std::filesystem::path& file : files) {
        const std::string digest = sha256_file(file);
        if (digest.empty()) {
            error = "runtime manifest: cannot hash " + file.filename().string();
            return false;
        }
        const std::string rel =
            std::filesystem::relative(file, root, ec).generic_string();
        if (ec) {
            error = "runtime manifest: cannot relativize path";
            return false;
        }
        out << digest << "  " << rel << "\n";
    }
    return static_cast<bool>(out);
}

[[nodiscard]] bool verify_runtime_manifest(const std::filesystem::path& root) {
    std::ifstream in(root / kRuntimeManifestName, std::ios::binary);
    if (!in) {
        return false;
    }
    std::string line;
    bool any = false;
    while (std::getline(in, line)) {
        if (line.size() < 66) {
            return false;
        }
        const std::string expected = line.substr(0, 64);
        const std::string rel = line.substr(66);
        const std::filesystem::path rel_path(rel);
        // Manifest paths must stay inside the runtime tree.
        if (rel_path.is_absolute()) {
            return false;
        }
        for (const auto& part : rel_path) {
            if (part == "..") {
                return false;
            }
        }
        if (sha256_file(root / rel_path) != expected) {
            return false;
        }
        any = true;
    }
    return any;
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
    return VoiceSizeCaps{256ull * 1024 * 1024, 512ull * 1024 * 1024,
                         32ull * 1024 * 1024, 256ull * 1024 * 1024,
                         64ull * 1024 * 1024};
}

namespace {

[[nodiscard]] bool wake_kws_dir_ready(const std::filesystem::path& dir) {
    std::error_code ec;
    return std::filesystem::is_regular_file(dir / "tokens.txt", ec) &&
           (std::filesystem::is_regular_file(dir / kWakeKwsEncoderInt8, ec) ||
            std::filesystem::is_regular_file(dir / kWakeKwsEncoderFloat, ec));
}

// Best-effort KWS python runtime (sherpa-onnx + sentencepiece in a
// venv beside the model). Provisioned by REAL wake setups (installer
// CLI / widget setup thread, i.e. no injected test fetcher) unless
// REALMHEART_KWS_VENV=0; unit tests pass fake fetchers and skip pip.
// Failures degrade to Parakeet-only spotting, never a setup failure.
[[nodiscard]] std::string ensure_wake_kws_venv(const std::filesystem::path& wake_models_dir,
                                               const std::atomic<bool>* cancelled,
                                               bool allow_provision) {
    const char* gate = std::getenv("REALMHEART_KWS_VENV");
    if (!allow_provision || (gate != nullptr && std::string(gate) == "0")) {
        return "KWS venv not provisioned (Parakeet-only spotting remains; "
               "rerun wake setup with REALMHEART_KWS_VENV=1 to install "
               "the sherpa-onnx runtime)";
    }
    const std::filesystem::path venv = wake_models_dir / "venv";
    const std::filesystem::path venv_python = venv / "bin" / "python";
    core::CommandOptions options;
    options.max_output_bytes = 256 * 1024;
    options.deadline = std::chrono::seconds(900);
    if (cancelled != nullptr) {
        options.cancelled = [cancelled]() { return cancelled->load(); };
    }
    if (std::filesystem::is_regular_file(venv_python)) {
        const core::CommandResult probe = core::run_capture(
            {venv_python.string(), "-c",
             "import sherpa_onnx, sentencepiece"},
            options);
        if (probe.succeeded()) {
            return "KWS venv ready";
        }
    } else {
        const core::CommandResult made =
            core::run_capture({"python3", "-m", "venv", venv.string()}, options);
        if (!made.succeeded()) {
            return "KWS venv creation failed (Parakeet-only spotting remains)";
        }
    }
    const core::CommandResult pip = core::run_capture(
        {venv_python.string(), "-m", "pip", "install", "--quiet",
         "sherpa-onnx==2.0.4", "sentencepiece"},
        options);
    if (!pip.succeeded()) {
        return "KWS venv pip install failed (Parakeet-only spotting remains)";
    }
    return "KWS venv ready";
}

} // namespace

VoiceSetupResult pull_wake_kws_model(const std::filesystem::path& models_dir,
                                     VoiceFetcher fetcher, VoiceExtractor extractor,
                                     const std::atomic<bool>* cancelled) {
    const std::filesystem::path dest = models_dir / kWakeKwsModelDirName;
    if (wake_kws_dir_ready(dest)) {
        return setup_ok("wake",
                        "wake KWS model ready (" + dest.string() + ")",
                        dest);
    }
    if (cancelled_now(cancelled)) {
        return setup_cancelled("wake");
    }
    if (!fetcher) {
        fetcher = default_voice_fetcher(cancelled);
    }
    if (!extractor) {
        extractor = default_voice_extractor(cancelled);
    }
    const std::filesystem::path archive =
        models_dir / (std::string(kWakeKwsModelDirName) + ".tar.bz2");
    std::string error;
    if (!fetch_verified(kWakeKwsUrl, archive, kWakeKwsSha256,
                        voice_size_caps().wake_kws_max_bytes, 900, fetcher,
                        cancelled, error)) {
        return setup_error("wake", error);
    }
    if (!extractor(archive.string(), models_dir.string(), error)) {
        return setup_error("wake", "extract failed for " + archive.string() + ": " + error);
    }
    if (!wake_kws_dir_ready(dest)) {
        return setup_error("wake", "extracted KWS model incomplete: " + dest.string());
    }
    return setup_ok("wake", "wake KWS model ready (" + dest.string() + ")", dest);
}

std::optional<std::filesystem::path> wake_kws_model_dir(const VoiceConfig& config) {
    const VoiceEngineConfig& wake = config.for_kind(VoiceEngineKind::Wake);
    const std::filesystem::path dir(expand_home_path(wake.local_model_path));
    if (wake_kws_dir_ready(dir)) {
        return dir;
    }
    return std::nullopt;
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
    // L-11: reuse is hash-verified like the GGUF. A tree without a
    // valid manifest (legacy pre-manifest install, partial extraction
    // from a cancelled old run, or tampered bytes) is distrusted and
    // re-pulled through staging below — never silently executed.
    if (binary.has_value() && !verify_runtime_manifest(runtime_dir)) {
        binary.reset();
    }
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
        // L-11: extract into a staging sibling, manifest-hash it, then
        // rename into place. A partial/cancelled extraction can never
        // satisfy find_named_executable at the final path mid-flight,
        // and the installed tree is exactly what the manifest proves.
        const std::string stamp = std::to_string(g_get_real_time());
        const std::filesystem::path staging_dir =
            models_dir / ("stt-runtime.staging-" + stamp);
        std::error_code ec;
        std::filesystem::create_directories(staging_dir, ec);
        if (ec) {
            std::filesystem::remove(archive, ec);
            return setup_error("stt", "cannot create stt runtime staging dir");
        }
        if (!extractor(archive.string(), staging_dir.string(), error)) {
            std::filesystem::remove(archive, ec);
            std::filesystem::remove_all(staging_dir, ec);
            return setup_error("stt", error);
        }
        std::filesystem::remove(archive, ec);
        if (!find_named_executable(staging_dir, kSttBinaryName).has_value()) {
            std::filesystem::remove_all(staging_dir, ec);
            return setup_error("stt", "extracted runtime does not contain an executable " +
                                          std::string(kSttBinaryName));
        }
        std::string manifest_error;
        if (!write_runtime_manifest(staging_dir, manifest_error)) {
            std::filesystem::remove_all(staging_dir, ec);
            return setup_error("stt", manifest_error);
        }
        const std::filesystem::path old_dir = models_dir / ("stt-runtime.old-" + stamp);
        bool had_old = false;
        if (std::filesystem::exists(runtime_dir, ec)) {
            std::filesystem::rename(runtime_dir, old_dir, ec);
            if (ec) {
                std::filesystem::remove_all(staging_dir, ec);
                return setup_error("stt", "cannot replace existing stt runtime dir");
            }
            had_old = true;
        }
        std::filesystem::rename(staging_dir, runtime_dir, ec);
        if (ec) {
            if (had_old) {
                std::error_code ec2;
                std::filesystem::rename(old_dir, runtime_dir, ec2);
            }
            std::filesystem::remove_all(staging_dir, ec);
            return setup_error("stt", "cannot install extracted stt runtime");
        }
        if (had_old) {
            std::filesystem::remove_all(old_dir, ec);
        }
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

// Pocket TTS (Kyutai) english_18m_2026-10 — 18.2M params (15.6M flow LM
// + 2.6M decoder). Setup pulls the pinned standalone Rust binary from the
// v4.0.1 GitHub release (assets keep the 3.3.0 file naming upstream),
// extracts it manifest-verified like the STT runtime, then pre-warms the
// Hugging Face weight cache with one tiny synthesis so a "ready" report
// means the widget can speak offline afterwards. No Python/PyTorch.
constexpr const char* kPocketRuntimeUrlX64 =
    "https://github.com/kyutai-labs/pocket-tts/releases/download/v4.0.1/"
    "pocket-tts-3.3.0-x86_64-unknown-linux-gnu.tar.gz";
constexpr const char* kPocketRuntimeSha256X64 =
    "9abff0aa138a804e44052952d8c3bdaae247fb267ca8f4b83fe178897d1a0559";
constexpr const char* kPocketRuntimeUrlArm =
    "https://github.com/kyutai-labs/pocket-tts/releases/download/v4.0.1/"
    "pocket-tts-3.3.0-aarch64-unknown-linux-gnu.tar.gz";
constexpr const char* kPocketRuntimeSha256Arm =
    "2b9a727bffd86ea6d73370d675cbd91a7db118f11b7f5a60343c2d5da12b187a";
constexpr const char* kPocketBinaryName = "pocket-tts";
constexpr const char* kPocketRuntimeDirName = "pocket-tts-runtime";
constexpr const char* kPocketWeightsMarker = ".pocket-weights-warmed";

[[nodiscard]] bool executable_file(const std::filesystem::path& path) {
    return probe_file(path, 1) && ::access(path.c_str(), X_OK) == 0;
}

VoiceSetupResult probe_pocket_tts(const VoiceEngineConfig& config) {
    // Judge the CONFIGURED command: render the program token ({model}
    // expands to the configured binary path, the suggested default).
    std::string program;
    {
        std::istringstream tokens(config.local_command);
        tokens >> program;
    }
    const std::string model = expand_home_path(config.local_model_path);
    std::string resolved;
    if (const std::size_t at = program.find("{model}"); at != std::string::npos) {
        resolved = program.substr(0, at) + model + program.substr(at + 7);
    } else {
        resolved = expand_home_path(program);
    }
    std::filesystem::path binary;
    bool ready = false;
    if (!resolved.empty() && resolved.find('/') != std::string::npos) {
        binary = resolved;
        ready = executable_file(binary);
    } else if (!resolved.empty()) {
        if (const auto found = core::find_in_path(resolved); found.has_value()) {
            binary = *found;
            ready = true;
        }
    }
    if (!ready) {
        return setup_error(
            "tts",
            "pocket-tts runtime missing (expected the pinned binary under " +
                (companion_voice_models_dir(VoiceEngineKind::Tts) /
                 kPocketRuntimeDirName)
                    .string() +
                "); run voice setup for tts");
    }
    // A managed install must carry a valid manifest (L-11 trust model,
    // same as the STT runtime); a user-managed binary elsewhere is
    // judged on executability alone.
    for (std::filesystem::path dir = binary.parent_path(); !dir.empty() && dir != dir.parent_path();
         dir = dir.parent_path()) {
        if (dir.filename() == kPocketRuntimeDirName) {
            if (!verify_runtime_manifest(dir)) {
                return setup_error(
                    "tts", "pocket-tts runtime under " + dir.string() +
                               " failed manifest verification; "
                               "re-run voice setup for tts");
            }
            break;
        }
    }
    return setup_ok("tts", "pocket-tts English 18.2M runtime ready", binary);
}

VoiceSetupResult pull_pocket_tts(const std::filesystem::path& models_dir,
                                 VoiceFetcher fetcher, VoiceExtractor extractor,
                                 const std::atomic<bool>* cancelled) {
    if (!fetcher) {
        fetcher = default_voice_fetcher(cancelled);
    }
    if (!extractor) {
        extractor = default_voice_extractor(cancelled);
    }
    const std::filesystem::path runtime_dir = models_dir / kPocketRuntimeDirName;
    std::string error;

    std::optional<std::filesystem::path> binary =
        find_named_executable(runtime_dir, kPocketBinaryName);
    if (binary.has_value() && !verify_runtime_manifest(runtime_dir)) {
        binary.reset();
    }
    if (!binary.has_value()) {
        if (cancelled_now(cancelled)) {
            return setup_cancelled("tts");
        }
        const std::string arch = host_arch();
        const bool is_x64 = arch == "x86_64" || arch == "amd64";
        const bool is_arm = arch == "aarch64" || arch == "arm64";
        if (!is_x64 && !is_arm) {
            return setup_error("tts", "unsupported architecture for pocket-tts runtime: " +
                                          (arch.empty() ? std::string("<unknown>") : arch));
        }
        const char* url = is_arm ? kPocketRuntimeUrlArm : kPocketRuntimeUrlX64;
        const char* digest = is_arm ? kPocketRuntimeSha256Arm : kPocketRuntimeSha256X64;
        const std::filesystem::path archive = models_dir / "pocket-tts-runtime.tar.gz";
        if (!fetch_verified(url, archive, digest, voice_size_caps().tts_runtime_max_bytes,
                            300, fetcher, cancelled, error)) {
            return setup_error("tts", error);
        }
        if (cancelled_now(cancelled)) {
            std::error_code ec;
            std::filesystem::remove(archive, ec);
            return setup_cancelled("tts");
        }
        const std::string stamp = std::to_string(g_get_real_time());
        const std::filesystem::path staging_dir =
            models_dir / ("pocket-tts-runtime.staging-" + stamp);
        std::error_code ec;
        std::filesystem::create_directories(staging_dir, ec);
        if (ec) {
            std::filesystem::remove(archive, ec);
            return setup_error("tts", "cannot create pocket-tts runtime staging dir");
        }
        if (!extractor(archive.string(), staging_dir.string(), error)) {
            std::filesystem::remove(archive, ec);
            std::filesystem::remove_all(staging_dir, ec);
            return setup_error("tts", error);
        }
        std::filesystem::remove(archive, ec);
        if (!find_named_executable(staging_dir, kPocketBinaryName).has_value()) {
            std::filesystem::remove_all(staging_dir, ec);
            return setup_error("tts", "extracted runtime does not contain an executable " +
                                          std::string(kPocketBinaryName));
        }
        std::string manifest_error;
        if (!write_runtime_manifest(staging_dir, manifest_error)) {
            std::filesystem::remove_all(staging_dir, ec);
            return setup_error("tts", manifest_error);
        }
        const std::filesystem::path old_dir =
            models_dir / ("pocket-tts-runtime.old-" + stamp);
        bool had_old = false;
        if (std::filesystem::exists(runtime_dir, ec)) {
            std::filesystem::rename(runtime_dir, old_dir, ec);
            if (ec) {
                std::filesystem::remove_all(staging_dir, ec);
                return setup_error("tts", "cannot replace existing pocket-tts runtime dir");
            }
            had_old = true;
        }
        std::filesystem::rename(staging_dir, runtime_dir, ec);
        if (ec) {
            if (had_old) {
                std::error_code ec2;
                std::filesystem::rename(old_dir, runtime_dir, ec2);
            }
            std::filesystem::remove_all(staging_dir, ec);
            return setup_error("tts", "cannot install extracted pocket-tts runtime");
        }
        if (had_old) {
            std::filesystem::remove_all(old_dir, ec);
        }
        binary = find_named_executable(runtime_dir, kPocketBinaryName);
        if (!binary.has_value()) {
            return setup_error("tts", "extracted runtime does not contain an executable " +
                                          std::string(kPocketBinaryName));
        }
        // A freshly swapped runtime must re-warm under the new binary.
        std::filesystem::remove(models_dir / kPocketWeightsMarker, ec);
    }
    if (cancelled_now(cancelled)) {
        return setup_cancelled("tts");
    }
    // Pre-warm: one tiny synthesis pulls the 18.2M weights/tokenizer and
    // the default voice embedding into the HF cache, so the first real
    // reply never blocks on a ~115MB download. The marker records that
    // a completed warm-up exists for the installed runtime; the fresh
    // -install swap above removes it so a replaced binary re-warms.
    const std::filesystem::path marker = models_dir / kPocketWeightsMarker;
    if (!probe_file(marker, 1)) {
        const std::filesystem::path warm_wav = models_dir / ".pocket-warmup.wav";
        std::error_code ec;
        std::filesystem::remove(warm_wav, ec);
        core::CommandOptions options;
        options.deadline = std::chrono::seconds(900);
        options.terminate_grace = std::chrono::milliseconds(500);
        options.max_output_bytes = 64 * 1024;
        options.separate_stderr = true;
        if (cancelled != nullptr) {
            options.cancelled = [cancelled]() { return cancelled->load(); };
        }
        const core::CommandResult warm = core::run_capture(
            {binary->string(), "generate", "-q", "--language",
             kPocketTtsLanguage, "--voice", kPocketTtsDefaultVoice,
             "--text=Hello.", "--output-path", warm_wav.string()},
            options);
        if (!warm.succeeded()) {
            std::filesystem::remove(warm_wav, ec);
            return setup_error("tts", "pocket-tts weight pre-warm failed: " +
                                          core::command_failure_detail(
                                              warm, "warm-up synthesis failure"));
        }
        if (!probe_file(warm_wav, 64)) {
            std::filesystem::remove(warm_wav, ec);
            return setup_error("tts", "pocket-tts weight pre-warm produced no audio");
        }
        std::filesystem::remove(warm_wav, ec);
        std::filesystem::create_directories(models_dir, ec);
        std::ofstream marker_out(marker, std::ios::binary | std::ios::trunc);
        if (!marker_out) {
            return setup_error("tts", "cannot write pocket-tts warm-up marker");
        }
        marker_out << "english_18m_2026-10\n";
    }
    return setup_ok("tts",
                    "pocket-tts English 18.2M runtime + weights ready (binary: " +
                        binary->string() + ")",
                    *binary);
}

VoiceSetupResult setup_engine(VoiceEngineKind kind, const VoiceConfig& config,
                              VoiceFetcher fetcher, VoiceExtractor extractor,
                              const std::atomic<bool>* cancelled) {
    switch (kind) {
        case VoiceEngineKind::Wake: {
            // M-14 hybrid spotter: KWS model (primary) + Parakeet stack
            // (confirm/fallback). Wake setup ensures BOTH; the Parakeet
            // stack result still gates success, KWS absence degrades
            // to Parakeet-only spotting with an honest detail note.
            const VoiceEngineConfig& stt = config.for_kind(VoiceEngineKind::Stt);
            const bool live_fetch = !fetcher; // real CLI/widget setup vs tests
            VoiceFetcher wake_fetcher = fetcher;
            VoiceExtractor wake_extractor = extractor;
            VoiceSetupResult result = pull_stt_stack(
                companion_voice_models_dir(VoiceEngineKind::Stt),
                std::move(fetcher), std::move(extractor), cancelled,
                stt.local_model_path);
            // L-11: report the engine the user asked for — last_setup
            // and rewire keying read "wake" for a wake setup, not the
            // delegated stack's "stt" results.
            result.engine = "wake";
            if (!result.ok) {
                return result;
            }
            const std::filesystem::path wake_models =
                companion_voice_models_dir(VoiceEngineKind::Wake);
            const VoiceSetupResult kws = pull_wake_kws_model(
                wake_models, std::move(wake_fetcher), std::move(wake_extractor),
                cancelled);
            if (kws.ok) {
                const std::string venv_note =
                    ensure_wake_kws_venv(wake_models, cancelled, live_fetch);
                result.detail += "; wake KWS ready (" + kws.installed_path + "; " +
                                 venv_note + ")";
                result.installed_path = kws.installed_path;
            } else {
                result.detail += "; wake KWS unavailable (" + kws.error +
                                 ") — Parakeet window spotting only";
            }
            return result;
        }
        case VoiceEngineKind::Stt: {
            const VoiceEngineConfig& stt = config.for_kind(VoiceEngineKind::Stt);
            return pull_stt_stack(companion_voice_models_dir(VoiceEngineKind::Stt),
                                  std::move(fetcher), std::move(extractor), cancelled,
                                  stt.local_model_path);
        }
        case VoiceEngineKind::Tts:
            return pull_pocket_tts(companion_voice_models_dir(VoiceEngineKind::Tts),
                                   std::move(fetcher), std::move(extractor), cancelled);
    }
    return setup_error("tts", "unknown voice engine");
}

std::optional<std::filesystem::path> find_stt_binary(const std::filesystem::path& models_dir) {
    return find_named_executable(models_dir / "stt-runtime", kSttBinaryName);
}

std::optional<std::filesystem::path> find_tts_binary(const std::filesystem::path& models_dir) {
    return find_named_executable(models_dir / kPocketRuntimeDirName, kPocketBinaryName);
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
