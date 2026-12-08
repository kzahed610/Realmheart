#include "services/companion/VoiceSetup.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

int checks = 0;
int failures = 0;

void require(bool condition, const std::string& label) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << label << '\n';
    }
}

using namespace realmheart::services::companion;
namespace fs = std::filesystem;

void touch(const fs::path& path, const std::string& content = "x") {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << content;
}

VoiceFetcher writing_fetcher(const std::string& bytes, bool succeed = true) {
    return [bytes, succeed](const std::string&, const std::string& dest, int, std::uintmax_t,
                            std::string& error) {
        if (!succeed) {
            error = "network unreachable (fake)";
            return false;
        }
        std::ofstream out(dest, std::ios::binary);
        out << bytes;
        return static_cast<bool>(out);
    };
}

void touch_executable(const fs::path& path) {
    touch(path);
    std::error_code ec;
    fs::permissions(path,
                    fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
                    fs::perm_options::add, ec);
}

} // namespace

int main() {
    const fs::path root = "/tmp/realmheart-voice-setup-test";
    std::error_code ec;
    fs::remove_all(root, ec);

    // Wake: already-installed model short-circuits.
    {
        const fs::path models = root / "wake";
        const fs::path dir =
            models / "sherpa-onnx-kws-zipformer-gigaspeech-3.3M-2024-01-01";
        touch(dir / "encoder-epoch-12-avg-2-chunk-16-left-64.int8.onnx",
              std::string(2 * 1024 * 1024, 'e'));
        touch(dir / "decoder-epoch-12-avg-2-chunk-16-left-64.int8.onnx",
              std::string(128 * 1024, 'd'));
        touch(dir / "joiner-epoch-12-avg-2-chunk-16-left-64.int8.onnx",
              std::string(128 * 1024, 'j'));
        touch(dir / "bpe.model", std::string(4096, 'b'));
        touch(dir / "tokens.txt", "tokens-list-here");
        touch(dir / "keywords.txt", "keywords-list");
        require(wake_model_ready(models), "wake ready probe true");
        const auto result = pull_wake_model(models, writing_fetcher("unused"), {});
        require(result.ok, "wake pull short-circuits when present");
    }
    // Wake: fetcher failure is a structured error, no partial archive kept.
    {
        const fs::path models = root / "wake-fail";
        const auto result = pull_wake_model(models, writing_fetcher("", false), {});
        require(!result.ok && result.error.find("network unreachable") != std::string::npos,
                "wake fetch failure structured");
        require(!fs::exists(models / "wake-model.tar.bz2.part"), "wake failure cleans part file");
    }
    // Wake: digest mismatch rejected.
    {
        const fs::path models = root / "wake-bad";
        const auto result = pull_wake_model(models, writing_fetcher("garbage-bytes"), {});
        require(!result.ok && result.error.find("sha256 mismatch") != std::string::npos,
                "wake digest mismatch rejected: " + result.error);
    }
    // STT: unverified runtime bytes are rejected (digest pinning).
    {
        const fs::path models = root / "stt-bad-runtime";
        const auto result =
            pull_stt_stack(models, writing_fetcher("garbage-bytes"), {});
        require(!result.ok && result.error.find("sha256 mismatch") != std::string::npos,
                "stt runtime digest mismatch rejected: " + result.error);
    }
    // STT: runtime present but model fetch fails -> structured error.
    {
        const fs::path models = root / "stt-model-fail";
        touch_executable(models / "stt-runtime/parakeet-v0.5.0-bin/parakeet-cli");
        const auto result = pull_stt_stack(models, writing_fetcher("", false), {});
        require(!result.ok && result.error.find("network unreachable") != std::string::npos,
                "stt model failure structured: " + result.error);
    }
    // STT: wrong-bytes existing GGUF is NOT accepted on size alone.
    {
        const fs::path models = root / "stt-wrong-model";
        touch_executable(models / "stt-runtime/parakeet-v0.5.0-bin/parakeet-cli");
        touch(models / "tdt_ctc-110m-q8_0.gguf", "not the real weights");
        const auto result =
            pull_stt_stack(models, writing_fetcher("also-wrong"), {});
        require(!result.ok, "stt wrong model bytes rejected");
    }
    // STT: cancelled setup aborts cleanly.
    {
        const fs::path models = root / "stt-cancelled";
        std::atomic<bool> cancelled{true};
        const auto result =
            pull_stt_stack(models, writing_fetcher("x"), {}, &cancelled);
        require(!result.ok && result.error.find("cancelled") != std::string::npos,
                "stt cancelled setup structured");
    }
    // STT binary finder: executable bit required.
    {
        const fs::path models = root / "stt-finder";
        touch(models / "stt-runtime/bin/parakeet-cli"); // no exec bit
        require(!find_stt_binary(models).has_value(), "finder rejects non-executable");
        touch_executable(models / "stt-runtime/bin/parakeet-cli");
        require(find_stt_binary(models).has_value(), "finder accepts executable");
    }
    // Linnet probe: complete install ok, missing reported precisely.
    {
        VoiceEngineConfig config;
        const fs::path base = root / "linnet";
        touch(base / "hermes_adapter.py", "adapter-script-content");
        touch(base / "models/linnet-en-35m.fp16.safetensors", std::string(2 * 1024 * 1024, 'm'));
        touch(base / "models/tokenizer.model", "tokenizer-content");
        config.local_model_path = (base / "hermes_adapter.py").string();
        const auto ok_result = probe_linnet_tts(config);
        require(ok_result.ok, "linnet complete probe ok: " + ok_result.error);

        VoiceEngineConfig missing;
        missing.local_model_path = (root / "linnet-absent/hermes_adapter.py").string();
        const auto bad_result = probe_linnet_tts(missing);
        require(!bad_result.ok &&
                    bad_result.error.find("linnet not found") != std::string::npos,
                "linnet missing reported plainly");
    }
    // setup_engine dispatch for tts uses probe.
    {
        const VoiceConfig config;
        const auto result = setup_engine(VoiceEngineKind::Tts, config, {}, {});
        require(result.engine == "tts", "setup dispatch tts");
    }

    fs::remove_all(root, ec);
    std::cout << "VoiceSetup tests passed (" << checks << " checks)\n";
    return failures == 0 ? 0 : 1;
}
