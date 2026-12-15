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

        // Auto-install (owner review 12-13v): missing models are
        // pulled from the pinned upstream release, verified against
        // its SHA256SUMS; a pre-existing venv skips pip entirely.
        {
            const fs::path base = root / "linnet-install";
            touch(base / "hermes_adapter.py", "adapter-script-content");
            touch(base / "venv/bin/python", "stub-venv-python");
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
            const std::string fp16(1024 * 1024, 'm');
            const std::string tok(32, 't'); // probe floor is 16 bytes
            const std::string sums =
                digest_of(fp16) + "  linnet-en-35m.fp16.safetensors\n" +
                digest_of(tok) + "  tokenizer.model\n" +
                digest_of("voice-f") + "  linnet-en-f1.npy\n" +
                digest_of("voice-m") + "  linnet-en-m1.npy\n";
            VoiceFetcher dispatch =
                [sums, fp16, tok](const std::string& url, const std::string& dest,
                             int, std::uintmax_t, std::string&) {
                    std::string content;
                    if (url.find("SHA256SUMS") != std::string::npos) {
                        content = sums;
                    } else if (url.find("linnet-en-35m.fp16") != std::string::npos) {
                        content = fp16;
                    } else if (url.find("tokenizer") != std::string::npos) {
                        content = tok;
                    } else if (url.find("linnet-en-f1") != std::string::npos) {
                        content = "voice-f";
                    } else if (url.find("linnet-en-m1") != std::string::npos) {
                        content = "voice-m";
                    } else {
                        return false;
                    }
                    std::ofstream out(dest, std::ios::binary);
                    out << content;
                    return static_cast<bool>(out);
                };
            VoiceConfig cfg;
            cfg.tts.local_model_path = (base / "hermes_adapter.py").string();
            const auto installed = setup_engine(VoiceEngineKind::Tts, cfg, dispatch, {});
            require(installed.ok, "linnet auto-install ok: " + installed.error);
            require(fs::exists(base / "models/linnet-en-35m.fp16.safetensors"),
                    "linnet auto-install wrote weights");
            require(fs::exists(base / "models/voices/linnet-en-m1.npy"),
                    "linnet auto-install wrote voices");

            VoiceConfig fail_cfg;
            const fs::path fail_base = root / "linnet-install-fail";
            touch(fail_base / "hermes_adapter.py", "adapter-script-content");
            fail_cfg.tts.local_model_path =
                (fail_base / "hermes_adapter.py").string();
            const auto failed =
                setup_engine(VoiceEngineKind::Tts, fail_cfg,
                             writing_fetcher("", false), {});
            require(!failed.ok, "linnet install failure reported (probe path)");
        }

        // H-06 regression: the suggested default is a ~/ path; the probe
        // must expand it against HOME instead of probing a literal
        // CWD-relative "~/..." path that never exists.
        const char* saved_home = std::getenv("HOME");
        const std::string saved_home_value = saved_home != nullptr ? saved_home : "";
        setenv("HOME", root.string().c_str(), 1);
        VoiceEngineConfig tilde;
        tilde.local_model_path = "~/linnet/hermes_adapter.py";
        const auto tilde_result = probe_linnet_tts(tilde);
        require(tilde_result.ok,
                "linnet tilde-path probe ok: " + tilde_result.error);
        if (saved_home != nullptr) {
            setenv("HOME", saved_home_value.c_str(), 1);
        } else {
            unsetenv("HOME");
        }
    }
    // setup_engine dispatch for tts uses probe.
    {
        const VoiceConfig config;
        const auto result = setup_engine(VoiceEngineKind::Tts, config, {}, {});
        require(result.engine == "tts", "setup dispatch tts");
    }
    // H-04: disclosed download caps are the fetcher maxima used above.
    {
        const auto caps = voice_size_caps();
        require(caps.stt_runtime_max_bytes == 256ull * 1024 * 1024,
                "stt runtime cap disclosed");
        require(caps.stt_model_max_bytes == 512ull * 1024 * 1024,
                "stt model cap disclosed");
    }

    fs::remove_all(root, ec);
    std::cout << "VoiceSetup tests passed (" << checks << " checks)\n";
    return failures == 0 ? 0 : 1;
}
