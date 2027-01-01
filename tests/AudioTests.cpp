#include "services/Audio.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

class TemporaryFakeWpctl {
public:
    TemporaryFakeWpctl() {
        char pattern[] = "/tmp/realmheart-audio-tests-XXXXXX";
        const char* created = ::mkdtemp(pattern);
        if (created == nullptr) throw std::runtime_error("mkdtemp failed");
        directory_ = created;
        state_file_ = directory_ / "volume.state";
        std::ofstream(state_file_) << "0.40";
        source_state_file_ = directory_ / "source-volume.state";
        std::ofstream(source_state_file_) << "0.80";

        const auto executable = directory_ / "wpctl";
        std::ofstream script(executable);
        script << "#!/bin/sh\n"
               << "[ -n \"$REALMHEART_AUDIO_TEST_LOG\" ] && printf '%s\\n' \"$*\" >> \"$REALMHEART_AUDIO_TEST_LOG\"\n"
               << "case \"$1\" in\n"
               << "  set-mute) exit 0 ;;\n"
               << "  get-volume) if [ \"$2\" = '@DEFAULT_AUDIO_SOURCE@' ] || [ \"$2\" = '62' ] || [ \"$2\" = '82' ]; then if [ \"$2\" = '@DEFAULT_AUDIO_SOURCE@' ] && [ \"$REALMHEART_AUDIO_SOURCE_DEFAULT_MISSING\" = 1 ]; then exit 2; fi; IFS= read -r value < \"$REALMHEART_AUDIO_TEST_SOURCE_STATE\"; printf 'Volume: %s\\n' \"$value\"; exit 0; fi; if [ \"$2\" = '@DEFAULT_AUDIO_SINK@' ] && [ \"$REALMHEART_AUDIO_DEFAULT_MISSING\" = 1 ]; then exit 2; fi; IFS= read -r value < \"$REALMHEART_AUDIO_TEST_STATE\"; printf 'Volume: %s\\n' \"$value\" ;;\n"
               << "  set-volume) if [ \"$2\" = '@DEFAULT_AUDIO_SOURCE@' ] || [ \"$2\" = '62' ] || [ \"$2\" = '82' ]; then if [ \"$2\" = '@DEFAULT_AUDIO_SOURCE@' ] && [ \"$REALMHEART_AUDIO_SOURCE_DEFAULT_MISSING\" = 1 ]; then exit 2; fi; if [ \"$REALMHEART_AUDIO_IGNORE_WRITES\" != 1 ]; then printf '%s' \"$3\" > \"$REALMHEART_AUDIO_TEST_SOURCE_STATE\"; fi; exit 0; fi; if [ \"$2\" = '@DEFAULT_AUDIO_SINK@' ] && [ \"$REALMHEART_AUDIO_DEFAULT_MISSING\" = 1 ]; then exit 2; fi; if [ \"$REALMHEART_AUDIO_IGNORE_WRITES\" != 1 ]; then printf '%s' \"$3\" > \"$REALMHEART_AUDIO_TEST_STATE\"; fi ;;\n"
               << "  status) [ \"$2\" = '-n' ] || exit 64; printf 'Audio\\n  Sinks:\\n   * 51. Built-in Audio Analog Stereo [vol: 0.50]\\n  Sources:\\n   * 62. Digital Microphone [vol: 1.00]\\n' ;;\n"
               << "  *) printf 'unexpected arguments: %s\\n' \"$*\"; exit 64 ;;\n"
               << "esac\n";
        script.close();
        ::chmod(executable.c_str(), 0700);

        // Fake pactl for the opt-in pinned dual-write path: pinned
        // devices are addressed BY NAME (state files hold percents).
        pinned_sink_state_ = directory_ / "pinned-sink.state";
        std::ofstream(pinned_sink_state_) << "54";
        pinned_source_state_ = directory_ / "pinned-source.state";
        std::ofstream(pinned_source_state_) << "30";
        const auto pactl_exe = directory_ / "pactl";
        std::ofstream pactl_script(pactl_exe);
        pactl_script << "#!/bin/sh\n"
                     << "[ -n \"$REALMHEART_AUDIO_TEST_LOG\" ] && printf '%s\\n' \"$*\" >> \"$REALMHEART_AUDIO_TEST_LOG\"\n"
                     << "case \"$1\" in\n"
                     << "  get-sink-volume) IFS= read -r v < \"$REALMHEART_AUDIO_TEST_PINNED_SINK_STATE\"; printf 'Volume: front-left: 35300 / %s%% / -16.00 dB\\n' \"$v\" ;;\n"
                     << "  get-source-volume) IFS= read -r v < \"$REALMHEART_AUDIO_TEST_PINNED_SOURCE_STATE\"; printf 'Volume: mono: 19660 / %s%% / -10.00 dB\\n' \"$v\" ;;\n"
                     << "  get-sink-mute|get-source-mute) printf 'Mute: no\\n' ;;\n"
                     << "  set-sink-volume) printf '%s' \"${3%%}\" > \"$REALMHEART_AUDIO_TEST_PINNED_SINK_STATE\" ;;\n"
                     << "  set-source-volume) printf '%s' \"${3%%}\" > \"$REALMHEART_AUDIO_TEST_PINNED_SOURCE_STATE\" ;;\n"
                     << "  set-sink-mute|set-source-mute) : ;;\n"
                     << "  *) exit 64 ;;\n"
                     << "esac\n";
        pactl_script.close();
        ::chmod(pactl_exe.c_str(), 0700);

        const char* old_path = std::getenv("PATH");
        old_path_ = old_path != nullptr ? old_path : "";
        ::setenv("PATH", directory_.c_str(), 1);
        ::setenv("REALMHEART_AUDIO_TEST_STATE", state_file_.c_str(), 1);
        ::setenv("REALMHEART_AUDIO_TEST_SOURCE_STATE", source_state_file_.c_str(), 1);
        ::setenv("REALMHEART_AUDIO_TEST_PINNED_SINK_STATE", pinned_sink_state_.c_str(), 1);
        ::setenv("REALMHEART_AUDIO_TEST_PINNED_SOURCE_STATE", pinned_source_state_.c_str(), 1);
        ::setenv("REALMHEART_AUDIO_TEST_LOG", (directory_ / "wpctl.log").c_str(), 1);
        ::unsetenv("REALMHEART_AUDIO_IGNORE_WRITES");
        ::unsetenv("REALMHEART_AUDIO_DEFAULT_MISSING");
        ::unsetenv("REALMHEART_AUDIO_SOURCE_DEFAULT_MISSING");
        // Isolate from any user-shell exports (systemd drop-ins leak
        // REALMHEART_SLIDER_PINNED/LIVE_SINK/VOICE_SOURCE into the
        // test process env; the dual-write block sets its own).
        ::unsetenv("REALMHEART_SLIDER_PINNED");
        ::unsetenv("REALMHEART_LIVE_SINK");
        ::unsetenv("REALMHEART_VOICE_SOURCE");
    }

    ~TemporaryFakeWpctl() {
        ::setenv("PATH", old_path_.c_str(), 1);
        ::unsetenv("REALMHEART_AUDIO_TEST_LOG");
        ::unsetenv("REALMHEART_LIVE_SINK");
        ::unsetenv("REALMHEART_VOICE_SOURCE");
        ::unsetenv("REALMHEART_AUDIO_TEST_STATE");
        ::unsetenv("REALMHEART_AUDIO_IGNORE_WRITES");
        ::unsetenv("REALMHEART_AUDIO_DEFAULT_MISSING");
        std::error_code error;
        std::filesystem::remove_all(directory_, error);
    }

    void ignore_writes() {
        ::setenv("REALMHEART_AUDIO_IGNORE_WRITES", "1", 1);
    }

    void drop_default_sink() {
        ::setenv("REALMHEART_AUDIO_DEFAULT_MISSING", "1", 1);
    }

    void drop_default_source() {
        ::setenv("REALMHEART_AUDIO_SOURCE_DEFAULT_MISSING", "1", 1);
    }

private:
    std::filesystem::path directory_;
    std::filesystem::path state_file_;
    std::filesystem::path source_state_file_;
    std::string old_path_;
    std::filesystem::path pinned_sink_state_;
    std::filesystem::path pinned_source_state_;
};

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

bool near(double left, double right) {
    return std::abs(left - right) < 0.001;
}

} // namespace

int main() {
    try {
        TemporaryFakeWpctl fake;

        const auto initial = realmheart::services::Audio::read_default_sink();
        require(initial.has_value(), "audio state should be readable");
        require(near(initial->volume, 0.40), "parsed volume should match wpctl output");
        require(!initial->muted, "unmarked audio should not be muted");

        const auto changed = realmheart::services::Audio::set_default_sink_volume(0.65);
        require(changed.success, "volume write should pass matching readback");
        require(near(changed.state.volume, 0.65), "volume readback should match requested value");

        const auto clamped = realmheart::services::Audio::set_default_sink_volume(2.0);
        require(clamped.success, "clamped volume write should succeed");
        require(near(clamped.state.volume, 1.0), "volume should clamp to the 100% ceiling");

        const auto mic_initial = realmheart::services::Audio::read_default_source();
        require(mic_initial.has_value(), "microphone state should be readable");
        require(near(mic_initial->volume, 0.80), "parsed microphone volume should match wpctl output");
        require(!mic_initial->muted, "unmarked microphone should not be muted");

        const auto mic_changed = realmheart::services::Audio::set_default_source_volume(0.70);
        require(mic_changed.success, "microphone write should pass matching readback");
        require(near(mic_changed.state.volume, 0.70), "microphone readback should match requested value");

        const auto mic_clamped = realmheart::services::Audio::set_default_source_volume(2.0);
        require(mic_clamped.success, "clamped microphone write should succeed");
        require(near(mic_clamped.state.volume, 1.0), "microphone should clamp to the 100% ceiling");

        fake.drop_default_source();
        const auto mic_fallback = realmheart::services::Audio::read_default_source();
        require(mic_fallback.has_value(), "microphone should fall back to an available source");
        require(near(mic_fallback->volume, 1.0), "fallback microphone volume should be readable");

        const auto mic_fallback_changed = realmheart::services::Audio::set_default_source_volume(0.60);
        require(mic_fallback_changed.success, "fallback microphone source should remain writable");
        require(near(mic_fallback_changed.state.volume, 0.60),
                "fallback microphone readback should match");

        fake.drop_default_sink();
        const auto fallback = realmheart::services::Audio::read_default_sink();
        require(fallback.has_value(), "audio should fall back to an available hardware sink");
        require(near(fallback->volume, 1.0), "fallback sink volume should be readable");

        const auto fallback_changed = realmheart::services::Audio::set_default_sink_volume(0.55);
        require(fallback_changed.success, "fallback hardware sink should remain writable");
        require(near(fallback_changed.state.volume, 0.55), "fallback sink readback should match");

        // Env pins must NOT retarget the sliders (owner revert
        // 2026-12-29): with REALMHEART_LIVE_SINK / REALMHEART_VOICE_SOURCE
        // set, reads/writes still hit the system defaults (here the
        // status fallbacks 51/62, defaults dropped above) and NEVER
        // the pinned ids 84/82 — the pins route companion playback/
        // capture only, sliders are master volume.
        ::setenv("REALMHEART_LIVE_SINK", "fake-speaker", 1);
        ::setenv("REALMHEART_VOICE_SOURCE", "fake-bt-mic", 1);
        const auto env_read = realmheart::services::Audio::read_default_sink();
        require(env_read.has_value(), "sink readable with env pins set");
        require(near(env_read->volume, 0.55),
                "sink read ignores env pin (default/fallback state)");
        const auto env_changed = realmheart::services::Audio::set_default_sink_volume(0.30);
        require(env_changed.success, "sink write with env pins set should succeed");
        const auto env_mic_changed = realmheart::services::Audio::set_default_source_volume(0.45);
        require(env_mic_changed.success, "mic write with env pins set should succeed");
        ::unsetenv("REALMHEART_LIVE_SINK");
        ::unsetenv("REALMHEART_VOICE_SOURCE");

        // Opt-in dual-write (REALMHEART_SLIDER_PINNED=1, user-local
        // split-routing setups): reads prefer the pinned device and
        // writes hit BOTH the default and the pinned device (by name
        // via pactl), so one slider moves everything audible.
        ::setenv("REALMHEART_LIVE_SINK", "fake-speaker", 1);
        ::setenv("REALMHEART_VOICE_SOURCE", "fake-bt-mic", 1);
        ::setenv("REALMHEART_SLIDER_PINNED", "1", 1);
        const auto pinned_read = realmheart::services::Audio::read_default_sink();
        require(pinned_read.has_value(), "pinned sink readable");
        require(near(pinned_read->volume, 0.54), "slider read prefers pinned sink");
        const auto pinned_mic_read = realmheart::services::Audio::read_default_source();
        require(pinned_mic_read.has_value(), "pinned source readable");
        require(near(pinned_mic_read->volume, 0.30), "slider read prefers pinned source");
        const auto dual_sink = realmheart::services::Audio::set_default_sink_volume(0.70);
        require(dual_sink.success, "dual-write sink succeeds");
        const auto dual_mic = realmheart::services::Audio::set_default_source_volume(0.65);
        require(dual_mic.success, "dual-write mic succeeds");
        const auto pinned_after = realmheart::services::Audio::read_default_sink();
        require(pinned_after.has_value() && near(pinned_after->volume, 0.70),
                "pinned sink volume followed the slider");
        ::unsetenv("REALMHEART_SLIDER_PINNED");
        ::unsetenv("REALMHEART_LIVE_SINK");
        ::unsetenv("REALMHEART_VOICE_SOURCE");
        {
            std::ifstream log(std::getenv("REALMHEART_AUDIO_TEST_LOG"));
            const std::string text{std::istreambuf_iterator<char>(log),
                                   std::istreambuf_iterator<char>()};
            require(text.find("set-volume 84") == std::string::npos,
                    "sink slider must NOT target env-pinned id 84");
            require(text.find("set-volume 82") == std::string::npos,
                    "mic slider must NOT target env-pinned id 82");
            require(text.find("set-mute 51 0") != std::string::npos,
                    "raise unmutes before setting volume");
            require(text.find("set-sink-volume fake-speaker 70%") != std::string::npos,
                    "dual-write also sets the pinned sink by name");
            require(text.find("set-source-volume fake-bt-mic 65%") != std::string::npos,
                    "dual-write also sets the pinned source by name");
        }

        fake.ignore_writes();
        const auto mismatch = realmheart::services::Audio::set_default_sink_volume(0.20);
        require(!mismatch.success, "volume readback mismatch must fail");
        // Last successful sink write was the dual-write 0.70 above.
        require(near(mismatch.state.volume, 0.70), "failed mutation should expose actual volume");

        const auto mic_mismatch = realmheart::services::Audio::set_default_source_volume(0.20);
        require(!mic_mismatch.success, "microphone readback mismatch must fail");
        require(near(mic_mismatch.state.volume, 0.65),
                "failed microphone mutation should expose actual volume");
    } catch (const std::exception& error) {
        std::cerr << "AudioTests failed: " << error.what() << '\n';
        return 1;
    }

    std::cout << "AudioTests passed\n";
    return 0;
}
