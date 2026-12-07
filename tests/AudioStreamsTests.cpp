#include "services/AudioStreams.hpp"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

bool near(double left, double right) {
    return std::abs(left - right) < 0.01;
}

constexpr const char* kSinkInputsJson = R"JSON([
  {
    "index": 587,
    "sink": 57,
    "mute": false,
    "volume": {
      "front-left": {"value": 65536, "value_percent": "100%"},
      "front-right": {"value": 65536, "value_percent": "100%"}
    },
    "properties": {
      "application.name": "Brave",
      "application.process.binary": "brave",
      "application.icon_name": "brave-browser",
      "media.name": "Playback"
    }
  },
  {
    "index": 590,
    "sink": 57,
    "mute": true,
    "volume": {
      "front-left": {"value": 42598, "value_percent": "65%"},
      "front-right": {"value": 42598, "value_percent": "65%"}
    },
    "properties": {
      "application.name": "mpv",
      "media.name": "movie.mkv"
    }
  }
])JSON";

constexpr const char* kSourceOutputsJson = R"JSON([
  {
    "index": 601,
    "source": 57,
    "mute": false,
    "volume": {
      "front-left": {"value": 55706, "value_percent": "85%"},
      "front-right": {"value": 55706, "value_percent": "85%"}
    },
    "properties": {
      "application.name": "Discord",
      "application.process.binary": "discord",
      "application.icon_name": "discord",
      "media.name": "Voice capture"
    }
  }
])JSON";

void test_parse_sink_inputs() {
    const auto streams =
        realmheart::services::parse_audio_streams_json(kSinkInputsJson, false);
    require(streams.size() == 2, "both sink inputs should parse");

    const auto& brave = streams[0];
    require(brave.index == 587 && !brave.is_input, "first stream identity");
    require(brave.app_name == "Brave", "app name should survive parsing");
    require(brave.app_binary == "brave", "app binary should survive parsing");
    require(brave.icon_name == "brave-browser", "icon name should survive parsing");
    require(brave.media_name == "Playback", "media name should survive parsing");
    require(near(brave.volume_percent, 100.0), "stereo 100% should average to 100");
    require(!brave.muted, "unmuted stream should report false");

    const auto& mpv = streams[1];
    require(mpv.index == 590, "second stream index");
    require(mpv.app_name == "mpv", "second app name");
    require(near(mpv.volume_percent, 65.0), "second stream volume");
    require(mpv.muted, "muted stream should report true");
    require(mpv.icon_name.empty(), "missing icon name stays empty");
}

void test_parse_source_outputs_and_garbage() {
    const auto streams =
        realmheart::services::parse_audio_streams_json(kSourceOutputsJson, true);
    require(streams.size() == 1, "source output should parse");
    require(streams[0].is_input, "source outputs are inputs");
    require(streams[0].app_name == "Discord", "capture app name");
    require(near(streams[0].volume_percent, 85.0), "capture volume");

    require(realmheart::services::parse_audio_streams_json("not json", false).empty(),
            "garbage input must yield no streams");
    require(realmheart::services::parse_audio_streams_json("{}", false).empty(),
            "non-array JSON must yield no streams");
    require(realmheart::services::parse_audio_streams_json("[]", false).empty(),
            "empty array yields no streams");
}

class TemporaryFakePactl {
public:
    TemporaryFakePactl() {
        char pattern[] = "/tmp/realmheart-audio-streams-tests-XXXXXX";
        const char* created = ::mkdtemp(pattern);
        if (created == nullptr) throw std::runtime_error("mkdtemp failed");
        directory_ = created;

        sink_json_ = directory_ / "sink-inputs.json";
        std::ofstream(sink_json_) << kSinkInputsJson;
        source_json_ = directory_ / "source-outputs.json";
        std::ofstream(source_json_) << kSourceOutputsJson;
        log_file_ = directory_ / "pactl.log";
        std::ofstream(log_file_) << "";

        const auto executable = directory_ / "pactl";
        std::ofstream script(executable);
        script << "#!/bin/sh\n"
               << "if [ \"$1\" = '-f' ] && [ \"$3\" = 'list' ]; then\n"
               << "  case \"$4\" in\n"
               << "    sink-inputs) cat \"$REALMHEART_TEST_SINK_INPUTS_JSON\" ;;\n"
               << "    source-outputs) cat \"$REALMHEART_TEST_SOURCE_OUTPUTS_JSON\" ;;\n"
               << "    *) exit 64 ;;\n"
               << "  esac\n"
               << "  exit 0\n"
               << "fi\n"
               << "printf '%s\\n' \"$*\" >> \"$REALMHEART_TEST_LOG\"\n";
        script.close();
        ::chmod(executable.c_str(), 0700);

        const auto* old_path = std::getenv("PATH");
        old_path_ = old_path != nullptr ? old_path : "";
        // Prepend (not replace) so the fake script can still use coreutils.
        ::setenv("PATH", (directory_.string() + ":" + old_path_).c_str(), 1);
        ::setenv("REALMHEART_TEST_SINK_INPUTS_JSON", sink_json_.c_str(), 1);
        ::setenv("REALMHEART_TEST_SOURCE_OUTPUTS_JSON", source_json_.c_str(), 1);
        ::setenv("REALMHEART_TEST_LOG", log_file_.c_str(), 1);
    }

    ~TemporaryFakePactl() {
        ::setenv("PATH", old_path_.c_str(), 1);
        std::error_code error;
        std::filesystem::remove_all(directory_, error);
    }

    [[nodiscard]] std::string log_contents() const {
        std::ifstream input(log_file_);
        std::stringstream contents;
        contents << input.rdbuf();
        return contents.str();
    }

private:
    std::filesystem::path directory_;
    std::filesystem::path sink_json_;
    std::filesystem::path source_json_;
    std::filesystem::path log_file_;
    std::string old_path_;
};

void test_list_and_commands_through_pactl() {
    TemporaryFakePactl fake;

    realmheart::core::CommandOptions options;
    options.deadline = std::chrono::seconds(5);

    const auto list = realmheart::services::list_audio_streams(options);
    require(list.outputs_available, "sink-inputs listing should succeed");
    require(list.inputs_available, "source-outputs listing should succeed");
    require(list.outputs.size() == 2, "two playback streams expected");
    require(list.inputs.size() == 1, "one capture stream expected");
    require(list.inputs.front().app_name == "Discord", "capture stream app");

    require(realmheart::services::set_audio_stream_volume(false, 587, 42.4, options),
            "sink-input volume write should succeed");
    require(realmheart::services::set_audio_stream_volume(true, 601, 150.0, options),
            "source-output volume write should succeed (clamped)");
    require(realmheart::services::set_audio_stream_muted(true, 601, true, options),
            "source-output mute write should succeed");
    require(realmheart::services::set_audio_stream_muted(false, 590, false, options),
            "sink-input unmute write should succeed");
    require(!realmheart::services::set_audio_stream_volume(false, 0, 50.0, options),
            "index zero must be rejected");

    const std::string log = fake.log_contents();
    require(log.find("set-sink-input-volume 587 42%") != std::string::npos,
            "sink volume command should carry rounded percent");
    require(log.find("set-source-output-volume 601 100%") != std::string::npos,
            "source volume command should clamp to 100%");
    require(log.find("set-source-output-mute 601 1") != std::string::npos,
            "source mute command should carry explicit state");
    require(log.find("set-sink-input-mute 590 0") != std::string::npos,
            "sink unmute command should carry explicit state");
}

} // namespace

int main() {
    try {
        test_parse_sink_inputs();
        test_parse_source_outputs_and_garbage();
        test_list_and_commands_through_pactl();
    } catch (const std::exception& error) {
        std::cerr << "AudioStreamsTests failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "AudioStreamsTests passed\n";
    return 0;
}
