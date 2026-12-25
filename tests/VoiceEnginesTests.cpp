#include "services/companion/VoiceEngines.hpp"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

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
using realmheart::core::CommandResult;
using realmheart::core::CommandStatus;

CommandResult fake_ok(std::string output) {
    CommandResult result;
    result.status = CommandStatus::Exited;
    result.exit_code = 0;
    result.output = std::move(output);
    return result;
}

} // namespace

int main() {
    // Template rendering.
    {
        const auto argv = render_command_template(
            "transcribe-cli -m {model} {wav}",
            {{"model", "/m/model.gguf"}, {"wav", "/tmp/a.wav"}});
        require(argv.has_value() && argv->size() == 4, "template renders full substitution");
        require((*argv)[0] == "transcribe-cli" && (*argv)[2] == "/m/model.gguf" &&
                    (*argv)[3] == "/tmp/a.wav",
                "template substitutes values");
        const auto empty_value = render_command_template(
            "transcribe-cli -m {model} {wav}",
            {{"model", ""}, {"wav", "/tmp/a.wav"}});
        require(!empty_value.has_value(), "template rejects empty substitution");
        const auto unknown = render_command_template(
            "transcribe-cli {bogus} {wav}", {{"wav", "/tmp/a.wav"}});
        require(!unknown.has_value(), "template rejects unknown placeholder");
        const auto home = render_command_template("run {model}", {{"model", "~/x.gguf"}});
        require(home.has_value() && home->size() == 2 &&
                    (*home)[1].find("/x.gguf") != std::string::npos &&
                    (*home)[1].rfind("~", 0) != 0,
                "template expands leading ~/");
    }
    // Command STT happy path + argv shape.
    {
        VoiceEngineConfig config;
        config.local_command = "transcribe-cli -m {model} {wav}";
        config.local_model_path = "/models/p.gguf";
        std::vector<std::string> seen;
        auto engine = make_stt_engine(
            config,
            [&](const std::vector<std::string>& argv) {
                seen = argv;
                return fake_ok("  hello brave\nnew world \n");
            },
            {});
        const EngineResult result = engine->transcribe("/tmp/in.wav");
        require(result.ok, "command stt ok");
        require(result.text == "new world", "command stt takes last non-empty line");
        require(seen.size() == 4 && seen[2] == "/models/p.gguf" && seen[3] == "/tmp/in.wav",
                "command stt argv substituted");
    }
    // Command STT failure surfaces structured detail.
    {
        VoiceEngineConfig config;
        config.local_command = "transcribe-cli {wav}";
        auto engine = make_stt_engine(
            config,
            [](const std::vector<std::string>&) {
                CommandResult result;
                result.status = CommandStatus::Exited;
                result.exit_code = 2;
                result.standard_error = "bad wav";
                return result;
            },
            {});
        const EngineResult result = engine->transcribe("/tmp/in.wav");
        require(!result.ok && result.error.find("local engine failed") != std::string::npos,
                "command stt failure is structured");
    }
    // Command TTS writes audio via template (Pocket 18.2M shape:
    // --text={text} carries the prose as one argv token).
    {
        VoiceEngineConfig config;
        config.local_command =
            "pocket-tts generate --language english_18m_2026-10 --voice {voice} "
            "--text={text} --output-path {wav_out} -q";
        config.voice = "alba";
        const std::string wav_out = "/tmp/realmheart-tts-test.wav";
        std::remove(wav_out.c_str());
        auto engine = make_tts_engine(
            config,
            [&](const std::vector<std::string>& argv) {
                std::string out;
                bool saw_text = false;
                bool saw_language = false;
                for (std::size_t i = 0; i + 1 < argv.size(); ++i) {
                    if (argv[i] == "--output-path") {
                        out = argv[i + 1];
                    }
                }
                for (const std::string& arg : argv) {
                    if (arg == "--text=say this") {
                        saw_text = true;
                    }
                    if (arg == "english_18m_2026-10") {
                        saw_language = true;
                    }
                }
                require(!out.empty(), "tts argv carries --output-path");
                require(saw_text, "tts argv carries --text={text} expanded");
                require(saw_language, "tts argv carries the 18m language");
                std::ofstream wav(out, std::ios::binary);
                wav << "RIFFfake";
                return fake_ok("");
            },
            {});
        const EngineResult result = engine->synthesize("say this", wav_out);
        require(result.ok, "command tts ok");
        require(std::filesystem::exists(wav_out), "command tts produced wav");
        std::remove(wav_out.c_str());
    }
    // Cloud STT multipart shaping + response parse.
    {
        const std::string wav_path = "/tmp/realmheart-stt-test.wav";
        { std::ofstream wav(wav_path, std::ios::binary); wav << "WAVBYTES"; }
        VoiceEngineConfig config;
        config.backend = VoiceBackend::Cloud;
        config.cloud_endpoint = "https://example.invalid/v1/audio/transcriptions";
        config.cloud_model = "whisper-1";
        std::string seen_body;
        std::vector<std::pair<std::string, std::string>> seen_headers;
        auto engine = make_stt_engine(
            config, {},
            [&](const std::string&, const std::vector<std::pair<std::string, std::string>>& h,
                const std::string& body, int, std::string&) -> std::optional<std::string> {
                seen_headers = h;
                seen_body = body;
                return std::string(R"({"text":"cloud hello"})");
            });
        const EngineResult result = engine->transcribe(wav_path);
        require(result.ok && result.text == "cloud hello", "cloud stt parses text");
        require(seen_body.find("whisper-1") != std::string::npos, "multipart carries model");
        require(seen_body.find("WAVBYTES") != std::string::npos, "multipart carries wav bytes");
        require(seen_body.find("audio.wav") != std::string::npos, "multipart carries filename");
        bool auth_seen = false;
        for (const auto& [name, value] : seen_headers) {
            if (name == "Content-Type") {
                require(value.find("multipart/form-data") != std::string::npos,
                        "cloud stt content type");
            }
            if (name == "Authorization") {
                auth_seen = true;
            }
        }
        require(!auth_seen, "no auth header without configured key env");
        std::remove(wav_path.c_str());
    }
    // Cloud STT missing key env fails before any request.
    {
        const std::string wav_path = "/tmp/realmheart-stt-test2.wav";
        { std::ofstream wav(wav_path, std::ios::binary); wav << "WAV"; }
        VoiceEngineConfig config;
        config.backend = VoiceBackend::Cloud;
        config.cloud_endpoint = "https://example.invalid/stt";
        config.cloud_api_key_env = "REALMHEART_TEST_UNSET_KEY_XYZ";
        bool posted = false;
        auto engine = make_stt_engine(
            config, {},
            [&](const std::string&, const std::vector<std::pair<std::string, std::string>>&,
                const std::string&, int, std::string&) -> std::optional<std::string> {
                posted = true;
                return std::string("{}");
            });
        const EngineResult result = engine->transcribe(wav_path);
        require(!result.ok && result.error.find("not set") != std::string::npos,
                "cloud stt missing key env errors");
        require(!posted, "cloud stt does not post without key");
        std::remove(wav_path.c_str());
    }
    // Cloud TTS body + audio write.
    {
        VoiceEngineConfig config;
        config.backend = VoiceBackend::Cloud;
        config.cloud_endpoint = "https://example.invalid/v1/audio/speech";
        config.cloud_model = "tts-1";
        config.voice = "alloy";
        std::string seen_body;
        auto engine = make_tts_engine(
            config, {},
            [&](const std::string&, const std::vector<std::pair<std::string, std::string>>&,
                const std::string& body, int, std::string&) -> std::optional<std::string> {
                seen_body = body;
                return std::string("AUDIODATA");
            });
        const std::string wav_out = "/tmp/realmheart-cloud-tts.wav";
        std::remove(wav_out.c_str());
        const EngineResult result = engine->synthesize("hello", wav_out);
        require(result.ok, "cloud tts ok");
        require(seen_body.find("\"model\":\"tts-1\"") != std::string::npos, "tts body model");
        require(seen_body.find("\"input\":\"hello\"") != std::string::npos, "tts body input");
        require(seen_body.find("\"voice\":\"alloy\"") != std::string::npos, "tts body voice");
        require(std::filesystem::exists(wav_out), "cloud tts wrote audio");
        std::remove(wav_out.c_str());
    }
    // Response text extraction shapes.
    {
        require(extract_stt_text(R"({"text":"a"})").value_or("?") == "a", "extract text key");
        require(extract_stt_text(R"({"transcript":"b"})").value_or("?") == "b",
                "extract transcript key");
        require(extract_stt_text(R"({"choices":[{"text":"c"}]})").value_or("?") == "c",
                "extract choices");
        require(!extract_stt_text("not json").has_value(), "extract junk is nullopt");
        require(!extract_stt_text(R"({"error":"nope"})").has_value(),
                "extract error-shaped is nullopt");
    }
    // Cloud engine without endpoint errors plainly.
    {
        VoiceEngineConfig config;
        config.backend = VoiceBackend::Cloud;
        auto engine = make_stt_engine(config, {}, {});
        const EngineResult result = engine->transcribe("/tmp/whatever.wav");
        require(!result.ok && result.error.find("not configured") != std::string::npos,
                "cloud stt unconfigured endpoint errors");
    }
    // Speak chunker.
    {
        const auto chunks = voice_speak_chunks("Hello world. How are you? Fine, thanks!");
        require(chunks.size() == 3, "chunker splits sentences");
        require(!chunks.empty() && chunks[0] == "Hello world.", "chunker first sentence");
        require(voice_speak_chunks("").empty(), "chunker empty input");
        require(voice_speak_chunks("no punctuation at all").size() == 1,
                "chunker single fragment");
        const auto md = voice_speak_chunks("**bold** and [link](http://x). Next one.");
        require(md.size() == 2 && md[0] == "bold and link.", "chunker strips light markdown");
        std::string long_text;
        for (int i = 0; i < 40; ++i) {
            long_text += "word" + std::to_string(i) + ", ";
        }
        long_text += "end.";
        const auto long_chunks = voice_speak_chunks(long_text);
        bool all_capped = !long_chunks.empty();
        for (const auto& chunk : long_chunks) {
            if (chunk.size() > 200) {
                all_capped = false;
            }
        }
        require(all_capped, "chunker caps long sentences at 200 chars");
        require(long_chunks.size() >= 2, "chunker splits long text");
    }
    // L-10: plaintext-http warning predicate + host control rejection.
    {
        VoiceEngineConfig cloud;
        cloud.backend = VoiceBackend::Cloud;
        cloud.cloud_endpoint = "http://api.example.com/v1/audio";
        require(cloud_endpoint_plaintext_warning(cloud),
                "plaintext http to a public host warns");
        cloud.cloud_endpoint = "http://localhost:8080/v1";
        require(!cloud_endpoint_plaintext_warning(cloud), "loopback http exempt");
        cloud.cloud_endpoint = "http://127.0.0.1:9000/v1";
        require(!cloud_endpoint_plaintext_warning(cloud), "127.0.0.1 exempt");
        cloud.cloud_endpoint = "https://api.example.com/v1/audio";
        require(!cloud_endpoint_plaintext_warning(cloud), "https never warns");
        cloud.backend = VoiceBackend::Local;
        cloud.cloud_endpoint = "http://api.example.com/v1";
        require(!cloud_endpoint_plaintext_warning(cloud), "local backend never warns");
        require(!voice_endpoint_valid("http://exa%0dmple.com/v1"),
                "percent-encoded control in host rejected");
        require(!voice_endpoint_valid("http://exam ple.com/v1"),
                "space in host rejected");
        require(voice_endpoint_valid("https://api.example.com/v1"),
                "ordinary https endpoint still valid");
    }

    std::cout << "VoiceEngines tests passed (" << checks << " checks)\n";
    return failures == 0 ? 0 : 1;
}
