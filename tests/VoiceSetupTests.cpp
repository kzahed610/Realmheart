#include "services/companion/VoiceSetup.hpp"

#include <glib.h>

#include <cstdio>
#include <cstdlib>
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

    // Wake spotter readiness: STT model file + executable parakeet-server
    // under the (env-remapped) XDG STT models dir.
    {
        VoiceConfig config;
        const fs::path xdg = root / "xdg";
        const fs::path stt_dir = xdg / "realmheart/companion/voice-models/stt";
        const fs::path gguf = stt_dir / "tdt_ctc-110m-q8_0.gguf";
        touch(gguf, std::string(2 * 1024 * 1024, 'g'));
        config.stt.local_model_path = gguf.string();
        ::setenv("XDG_STATE_HOME", xdg.c_str(), 1);
        require(!spotter_server(config).has_value(), "spotter missing without server binary");
        const fs::path server = stt_dir / "stt-runtime/bin/parakeet-server";
        touch(server, "not executable yet");
        require(!spotter_server(config).has_value(), "spotter missing without exec bit");
        touch_executable(server);
        require(spotter_server(config).has_value(), "spotter ready with server + model");
        ::unsetenv("XDG_STATE_HOME");
    }
    // Wake setup delegates to the STT stack pull; fetch failure is structured.
    {
        const fs::path models = root / "wake-fail";
        const auto result = pull_stt_stack(models, writing_fetcher("", false), {});
        require(!result.ok && result.error.find("network unreachable") != std::string::npos,
                "wake/stt fetch failure structured");
        require(!fs::exists(models / "stt-runtime.tar.gz.part"),
                "fetch failure cleans part file");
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
    // L-11: a legacy runtime tree (executable present, NO manifest) is
    // distrusted — setup re-fetches the runtime archive instead of
    // silently reusing unverified bytes.
    {
        const fs::path models = root / "stt-legacy";
        touch_executable(models / "stt-runtime/parakeet-v0.5.0-bin/parakeet-cli");
        auto urls = std::make_shared<std::vector<std::string>>();
        VoiceFetcher recording = [urls](const std::string& url, const std::string&,
                                        int, std::uintmax_t, std::string& error) {
            urls->push_back(url);
            error = "network unreachable (fake)";
            return false;
        };
        const auto result = pull_stt_stack(models, recording, {});
        require(!result.ok, "L-11 legacy tree distrusted: setup fails closed");
        bool fetched_archive = false;
        for (const auto& u : *urls) {
            if (u.find(".tar.gz") != std::string::npos) {
                fetched_archive = true;
            }
        }
        require(fetched_archive,
                "L-11 legacy tree distrusted: runtime archive fetched first");
    }
    // L-11: wake setup reports the requested engine, not delegated "stt".
    {
        const fs::path xdg = root / "xdg-wake-label";
        ::setenv("XDG_STATE_HOME", xdg.c_str(), 1);
        VoiceConfig config;
        const auto result =
            setup_engine(VoiceEngineKind::Wake, config, writing_fetcher("", false), {});
        require(result.engine == "wake", "L-11 wake setup reports wake engine");
        ::unsetenv("XDG_STATE_HOME");
    }
    // Pocket TTS probe: configured binary executable ok, missing plain.
    {
        VoiceEngineConfig config;
        config.local_command =
            "{model} generate --language english_18m_2026-10 --voice {voice} "
            "--text={text} --output-path {wav_out} -q";
        const fs::path bin = root / "pocket-custom/pocket-tts";
        touch_executable(bin);
        config.local_model_path = bin.string();
        const auto ok_result = probe_pocket_tts(config);
        require(ok_result.ok, "pocket complete probe ok: " + ok_result.error);

        VoiceEngineConfig missing = config;
        missing.local_model_path = (root / "pocket-absent/pocket-tts").string();
        const auto bad_result = probe_pocket_tts(missing);
        require(!bad_result.ok &&
                    bad_result.error.find("pocket-tts runtime missing") != std::string::npos,
                "pocket missing reported plainly");

        const auto digest_of = [](const std::string& content) {
            GChecksum* sum = g_checksum_new(G_CHECKSUM_SHA256);
            g_checksum_update(sum,
                              reinterpret_cast<const guchar*>(content.data()),
                              content.size());
            const char* d = g_checksum_get_string(sum);
            std::string out = d != nullptr ? d : "";
            g_checksum_free(sum);
            return out;
        };
        const auto make_exec = [](const fs::path& path, const std::string& content) {
            touch(path, content);
            std::error_code ec2;
            fs::permissions(path,
                            fs::perms::owner_exec | fs::perms::group_exec |
                                fs::perms::others_exec,
                            fs::perm_options::add, ec2);
        };
        const std::string warm_script =
            "#!/bin/sh\n"
            "out=\"\"\nprev=\"\"\n"
            "for a in \"$@\"; do\n"
            "  if [ \"$prev\" = \"--output-path\" ]; then out=\"$a\"; fi\n"
            "  prev=\"$a\"\n"
            "done\n"
            "printf 'RIFFfake-warmup-audio-pad-pad-pad-pad-pad-pad-pad-pad-pad-pad-pad' > \"$out\"\n";
        const std::string rel_bin =
            "pocket-tts-3.3.0-x86_64-unknown-linux-gnu/pocket-tts";

        // Reuse + pre-warm: a manifest-verified runtime tree (manifest
        // format replicated; binary is a fake script) skips the fetch
        // entirely and the warm-up synthesis writes the marker.
        {
            const fs::path models = root / "pocket-install";
            const fs::path runtime = models / "pocket-tts-runtime";
            const fs::path fake_bin = runtime / rel_bin;
            make_exec(fake_bin, warm_script);
            touch(runtime / ".manifest.sha256", digest_of(warm_script) + "  " + rel_bin + "\n");
            const auto installed = pull_pocket_tts(models, writing_fetcher("", false), {});
            require(installed.ok, "pocket reuse+warm ok: " + installed.error);
            require(fs::exists(models / ".pocket-weights-warmed"),
                    "pocket warm marker written");
            require(!fs::exists(models / ".pocket-warmup.wav"),
                    "pocket warm wav cleaned up");

            VoiceEngineConfig managed = config;
            managed.local_model_path = fake_bin.string();
            require(probe_pocket_tts(managed).ok, "pocket managed probe ok");
            touch(fake_bin, warm_script + "tamper");
            const auto tampered = probe_pocket_tts(managed);
            require(!tampered.ok &&
                        tampered.error.find("manifest") != std::string::npos,
                    "pocket tampered managed runtime rejected");
        }
        // Pre-warm failure is structured and leaves no marker.
        {
            const std::string fail_script = "#!/bin/sh\nexit 3\n";
            const fs::path models = root / "pocket-warm-fail";
            const fs::path runtime = models / "pocket-tts-runtime";
            make_exec(runtime / rel_bin, fail_script);
            touch(runtime / ".manifest.sha256",
                  digest_of(fail_script) + "  " + rel_bin + "\n");
            const auto failed = pull_pocket_tts(models, writing_fetcher("", false), {});
            require(!failed.ok &&
                        failed.error.find("pre-warm") != std::string::npos,
                    "pocket warm-up failure structured: " + failed.error);
            require(!fs::exists(models / ".pocket-weights-warmed"),
                    "pocket warm-up failure leaves no marker");
        }
        // Fresh pull: unverified runtime bytes rejected by the pin.
        {
            const fs::path models = root / "pocket-bad-runtime";
            const auto result = pull_pocket_tts(models, writing_fetcher("garbage-bytes"), {});
            require(!result.ok && result.error.find("sha256 mismatch") != std::string::npos,
                    "pocket runtime digest mismatch rejected: " + result.error);
        }
        // H-06 regression: ~/ model paths expand against HOME in the probe.
        const char* saved_home = std::getenv("HOME");
        const std::string saved_home_value = saved_home != nullptr ? saved_home : "";
        setenv("HOME", root.string().c_str(), 1);
        touch_executable(root / "pocket-home/pocket-tts");
        VoiceEngineConfig tilde = config;
        tilde.local_model_path = "~/pocket-home/pocket-tts";
        const auto tilde_result = probe_pocket_tts(tilde);
        require(tilde_result.ok, "pocket tilde-path probe ok: " + tilde_result.error);
        if (saved_home != nullptr) {
            setenv("HOME", saved_home_value.c_str(), 1);
        } else {
            unsetenv("HOME");
        }
    }
    // setup_engine dispatch for tts pulls the pocket stack (fake
    // failing fetcher: structured error, no network).
    {
        const VoiceConfig config;
        ::setenv("XDG_STATE_HOME", (root / "xdg-tts-dispatch").c_str(), 1);
        const auto result =
            setup_engine(VoiceEngineKind::Tts, config, writing_fetcher("", false), {});
        require(result.engine == "tts", "setup dispatch tts");
        require(!result.ok, "tts dispatch failure structured");
        ::unsetenv("XDG_STATE_HOME");
    }
    // H-04: disclosed download caps are the fetcher maxima used above.
    {
        const auto caps = voice_size_caps();
        require(caps.stt_runtime_max_bytes == 256ull * 1024 * 1024,
                "stt runtime cap disclosed");
        require(caps.stt_model_max_bytes == 512ull * 1024 * 1024,
                "stt model cap disclosed");
        require(caps.tts_runtime_max_bytes == 32ull * 1024 * 1024,
                "tts runtime cap disclosed");
        require(caps.tts_model_max_bytes == 256ull * 1024 * 1024,
                "tts weights cap disclosed");
    }

    fs::remove_all(root, ec);
    std::cout << "VoiceSetup tests passed (" << checks << " checks)\n";
    return failures == 0 ? 0 : 1;
}
