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
    return [bytes, succeed](const std::string&, const std::string& dest, int, std::string& error) {
        if (!succeed) {
            error = "network unreachable (fake)";
            return false;
        }
        std::ofstream out(dest, std::ios::binary);
        out << bytes;
        return static_cast<bool>(out);
    };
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
        touch(dir / "encoder.int8.onnx");
        touch(dir / "tokens.txt");
        touch(dir / "keywords.txt");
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
    // STT: fake stack installs runtime binary + model file.
    {
        const fs::path models = root / "stt";
        bool runtime_fetch = false;
        VoiceFetcher fetcher = [&](const std::string& url, const std::string& dest, int,
                                   std::string& error) {
            (void)error;
            std::ofstream out(dest, std::ios::binary);
            if (url.find("transcribe") != std::string::npos) {
                runtime_fetch = true;
                out << "fake-runtime-archive";
            } else {
                out << "fake-gguf";
            }
            return static_cast<bool>(out);
        };
        VoiceExtractor extractor = [](const std::string&, const std::string& dest_dir,
                                      std::string&) {
            const fs::path bin_dir = fs::path(dest_dir) / "transcribe-native/bin";
            fs::create_directories(bin_dir);
            touch(bin_dir / "transcribe-cli");
            return true;
        };
        const auto result = pull_stt_stack(models, fetcher, extractor);
        require(result.ok, "stt stack installs: " + result.error);
        require(runtime_fetch, "stt runtime fetched");
        require(result.installed_path.find("transcribe-cli") != std::string::npos,
                "stt reports binary path");
        require(fs::exists(models / "parakeet-tdt_ctc-110m-Q8_0.gguf"), "stt model landed");
        // Idempotent second run: no fetch needed for runtime.
        const auto again = pull_stt_stack(models, writing_fetcher("", false), extractor);
        require(again.ok, "stt stack idempotent");
    }
    // STT: model fetch failure surfaces error.
    {
        const fs::path models = root / "stt-fail";
        VoiceExtractor extractor = [](const std::string&, const std::string& dest_dir,
                                      std::string&) {
            const fs::path bin_dir = fs::path(dest_dir) / "bin";
            fs::create_directories(bin_dir);
            touch(bin_dir / "transcribe-cli");
            return true;
        };
        int calls = 0;
        VoiceFetcher fetcher = [&](const std::string&, const std::string& dest, int,
                                   std::string& error) {
            ++calls;
            if (calls == 1) {
                std::ofstream out(dest, std::ios::binary);
                out << "fake-runtime-archive";
                return true;
            }
            error = "connection reset (fake)";
            return false;
        };
        const auto result = pull_stt_stack(models, fetcher, extractor);
        require(!result.ok && result.error.find("connection reset") != std::string::npos,
                "stt model failure structured: " + result.error);
    }
    // Linnet probe: complete install ok, missing reported precisely.
    {
        VoiceEngineConfig config;
        const fs::path base = root / "linnet";
        touch(base / "hermes_adapter.py");
        touch(base / "models/linnet-en-35m.fp16.safetensors");
        touch(base / "models/tokenizer.model");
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
