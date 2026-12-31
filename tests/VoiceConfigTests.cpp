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
        require(config.wake.phrase == "Hey Hermes", "default wake phrase (M-23)");
        // M-14 (supersedes L-27): wake default model is the dedicated
        // sherpa KWS dir the hybrid spotter streams (setup pulls it).
        require(config.wake.local_model_path.find(kWakeKwsModelDirName) !=
                    std::string::npos,
                "wake default model is the KWS model dir (M-14)");
        require(config.stt.local_command.find("parakeet-cli transcribe") != std::string::npos,
                "default stt command targets parakeet-cli");
        require(config.tts.voice == "alba", "default tts voice is pocket alba");
        require(config.tts.local_command.find("english_18m_2026-10") != std::string::npos,
                "default tts command selects pocket 18.2M english model");
        require(config.tts.local_command.find("--text={text}") != std::string::npos,
                "default tts command passes text via --text=");
        require(config.tts.local_command.find("--max-tokens 500") != std::string::npos,
                "default tts command lifts the 50-token truncation cap");
        require(config.tts.local_model_path.find("pocket-tts-runtime") != std::string::npos,
                "default tts model path is the managed pocket runtime");
        require(pocket_tts_voices().size() == 27, "pocket catalog has 27 voices");
        require(pocket_tts_is_catalog_voice(config.tts.voice),
                "default voice is in the pocket catalog");
        require(std::string(kPocketTtsLanguage) == "english_18m_2026-10",
                "pocket language constant is english 18m");
        require(pocket_tts_binary_path() ==
                    companion_voice_models_dir(VoiceEngineKind::Tts) /
                        "pocket-tts-runtime/pocket-tts-3.3.0-x86_64-unknown-linux-gnu/pocket-tts" ||
                pocket_tts_binary_path().filename() == "pocket-tts",
                "pocket binary path ends at the pinned binary");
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
        require(legacy.migrated_legacy_enabled,
                "legacy migration flagged for the one-time notice (H-03)");
        require(!parsed.migrated_legacy_enabled,
                "explicit enabled field needs no legacy notice");
        VoiceConfig bad = VoiceConfig::suggested_defaults();
        require(!bad.from_json(R"({"enabled":"yes"})", error),
                "non-boolean enabled rejected");
    }
    // Legacy Linnet local TTS migrates to the Pocket 18.2M defaults;
    // a custom local command without Linnet markers is preserved.
    {
        VoiceConfig parsed;
        std::string error;
        require(parsed.from_json(
                    R"({"tts":{"backend":"local","command":"/home/u/.local/share/linnet-tts/venv/bin/python {adapter} --input {text_file} --output {wav_out} --voice {voice}","model":"/home/u/.local/share/linnet-tts/hermes_adapter.py","voice":"linnet-en-f1"}})",
                    error),
                "legacy linnet JSON parses: " + error);
        require(parsed.tts.voice == "alba", "linnet voice migrated to pocket alba");
        require(parsed.tts.local_command.find("english_18m_2026-10") != std::string::npos,
                "linnet command migrated to pocket command");
        require(parsed.tts.local_model_path.find("linnet") == std::string::npos,
                "linnet model path migrated away");

        VoiceConfig custom;
        require(custom.from_json(
                    R"({"tts":{"backend":"local","command":"my-tts --voice {voice}","model":"/opt/tts/bin","voice":"custom-voice"}})",
                    error),
                "custom local JSON parses: " + error);
        require(custom.tts.voice == "custom-voice", "custom tts voice preserved");
        require(custom.tts.local_command == "my-tts --voice {voice}",
                "custom tts command preserved");

        // Pre-existing pocket commands gain --max-tokens (truncation fix).
        VoiceConfig pocket;
        require(pocket.from_json(
                    R"({"tts":{"backend":"local","command":"pocket-tts generate --language english_18m_2026-10 --voice {voice} --text={text} --output-path {wav_out} -q","voice":"alba"}})",
                    error),
                "legacy pocket JSON parses: " + error);
        require(pocket.tts.local_command.find("--max-tokens 500") != std::string::npos,
                "legacy pocket command gains --max-tokens 500");

        VoiceConfig cloud;
        require(cloud.from_json(
                    R"({"tts":{"backend":"cloud","voice":"linnet-en-f1","endpoint":"https://example.invalid/tts"}})",
                    error),
                "cloud JSON parses: " + error);
        require(cloud.tts.voice == "linnet-en-f1", "cloud tts untouched by migration");

        // Custom Gemini endpoint roundtrips (installer-set).
        VoiceConfig live_ep;
        require(live_ep.from_json(
                    R"({"live":{"mode":"live","model":"gemini-4-live","endpoint":"https://proxy.example.test"}})",
                    error),
                "live endpoint JSON parses: " + error);
        require(live_ep.live_endpoint == "https://proxy.example.test",
                "live endpoint preserved");
        require(live_ep.to_json().find("proxy.example.test") != std::string::npos,
                "live endpoint serializes when set");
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
