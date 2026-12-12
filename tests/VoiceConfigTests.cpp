#include "services/companion/VoiceConfig.hpp"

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

} // namespace

int main() {
    // Suggested defaults: local everywhere.
    {
        const VoiceConfig config = VoiceConfig::suggested_defaults();
        require(config.wake.backend == VoiceBackend::Local, "default wake is local");
        require(config.stt.backend == VoiceBackend::Local, "default stt is local");
        require(config.tts.backend == VoiceBackend::Local, "default tts is local");
        require(config.wake.phrase == "Hey Assistant", "default wake phrase");
        // L-27: dead sherpa KWS default repurposed to the STT stack
        // the windowed spotter actually probes (phrase unchanged).
        require(config.wake.local_model_path == config.stt.local_model_path,
                "wake default model is the spotter STT stack (L-27)");
        require(config.wake.local_model_path.find("sherpa") == std::string::npos,
                "no dead sherpa default wake path (L-27)");
        require(config.stt.local_command.find("parakeet-cli transcribe") != std::string::npos,
                "default stt command targets parakeet-cli");
        require(config.tts.voice == "linnet-en-f1", "default tts voice is linnet f1");
        require(!config.enabled, "fresh defaults start voice-disabled (H-03)");
    }
    // JSON roundtrip.
    {
        VoiceConfig config = VoiceConfig::suggested_defaults();
        config.stt.backend = VoiceBackend::Cloud;
        config.stt.cloud_endpoint = "https://example.invalid/stt";
        config.stt.cloud_model = "whisper-1";
        config.stt.cloud_api_key_env = "TEST_STT_KEY";
        config.wake.phrase = "Hey Computer";
        const std::string json = config.to_json();
        VoiceConfig parsed;
        std::string error;
        require(parsed.from_json(json, error), "roundtrip parses: " + error);
        require(parsed.stt.backend == VoiceBackend::Cloud, "roundtrip keeps cloud backend");
        require(parsed.stt.cloud_endpoint == "https://example.invalid/stt",
                "roundtrip keeps endpoint");
        require(parsed.stt.cloud_api_key_env == "TEST_STT_KEY", "roundtrip keeps env name");
        require(parsed.wake.phrase == "Hey Computer", "roundtrip keeps phrase");
        require(parsed.tts.backend == VoiceBackend::Local, "roundtrip keeps tts local");
        require(!parsed.enabled, "roundtrip keeps enabled=false");
    }
    // H-03: enabled=true roundtrips; legacy JSON without the field migrates on.
    {
        VoiceConfig config = VoiceConfig::suggested_defaults();
        config.enabled = true;
        VoiceConfig parsed;
        std::string error;
        require(parsed.from_json(config.to_json(), error), "enabled roundtrip parses: " + error);
        require(parsed.enabled, "roundtrip keeps enabled=true");
        VoiceConfig legacy = VoiceConfig::suggested_defaults();
        require(legacy.from_json(R"({"tts":{"backend":"cloud"}})", error),
                "legacy JSON parses: " + error);
        require(legacy.enabled, "legacy voice.json without enabled migrates to enabled");
        VoiceConfig bad = VoiceConfig::suggested_defaults();
        require(!bad.from_json(R"({"enabled":"yes"})", error),
                "non-boolean enabled rejected");
    }
    // Bad backend rejected, original untouched.
    {
        VoiceConfig config = VoiceConfig::suggested_defaults();
        std::string error;
        require(!config.from_json(R"({"stt":{"backend":"carrier-pigeon"}})", error),
                "invalid backend rejected");
        require(config.stt.backend == VoiceBackend::Local, "reject leaves config untouched");
    }
    // Non-string field types rejected (never silently cleared).
    {
        VoiceConfig config = VoiceConfig::suggested_defaults();
        config.stt.local_command = "keep-me";
        std::string error;
        require(!config.from_json(R"({"stt":{"command":123}})", error),
                "non-string field rejected");
        require(config.stt.local_command == "keep-me", "type reject leaves config untouched");
    }
    // Absent fields keep seeded defaults.
    {
        VoiceConfig config;
        std::string error;
        require(config.from_json(R"({"tts":{"backend":"cloud"}})", error),
                "partial section parses");
        require(config.tts.backend == VoiceBackend::Cloud, "partial section applies backend");
        require(config.stt.backend == VoiceBackend::Local, "absent section keeps defaults");
    }
    // Missing file loads suggested defaults successfully.
    {
        VoiceConfig config;
        config.stt.backend = VoiceBackend::Cloud; // prove load overwrites with defaults
        std::string error;
        require(config.load_from("/tmp/realmheart-voice-missing-xyz.json", error),
                "missing file loads defaults");
        require(config.stt.backend == VoiceBackend::Local, "missing file yields local defaults");
    }
    // Save/load through a real temp file.
    {
        const std::filesystem::path path = "/tmp/realmheart-voice-test.json";
        std::remove(path.c_str());
        VoiceConfig config = VoiceConfig::suggested_defaults();
        config.tts.backend = VoiceBackend::Cloud;
        config.tts.cloud_endpoint = "https://example.invalid/tts";
        std::string error;
        require(config.save_to(path, error), "save works: " + error);
        VoiceConfig loaded;
        require(loaded.load_from(path, error), "load works: " + error);
        require(loaded.tts.backend == VoiceBackend::Cloud, "persisted backend survives");
        require(loaded.tts.cloud_endpoint == "https://example.invalid/tts",
                "persisted endpoint survives");
        std::remove(path.c_str());
    }
    // Name roundtrips.
    {
        VoiceBackend backend = VoiceBackend::Cloud;
        require(parse_voice_backend("local", backend) && backend == VoiceBackend::Local,
                "parse local");
        require(parse_voice_backend("cloud", backend) && backend == VoiceBackend::Cloud,
                "parse cloud");
        require(!parse_voice_backend("carrier-pigeon", backend), "parse rejects junk");
        VoiceEngineKind kind = VoiceEngineKind::Wake;
        require(parse_voice_engine("stt", kind) && kind == VoiceEngineKind::Stt, "parse stt");
        require(std::string(voice_engine_name(VoiceEngineKind::Tts)) == "tts", "tts name");
    }

    std::cout << "VoiceConfig tests passed (" << checks << " checks)\n";
    return failures == 0 ? 0 : 1;
}
