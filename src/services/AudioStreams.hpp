#pragma once

#include "core/Command.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace realmheart::services {

struct AudioStreamInfo {
    std::uint32_t index = 0;
    bool is_input = false; // source-output (microphone capture) vs sink-input (playback)
    std::string app_name;
    std::string app_binary;
    std::string media_name;
    std::string icon_name;
    double volume_percent = 0.0; // clamped to >= 0 for display; may exceed 100
    bool muted = false;
};

struct AudioStreamList {
    std::vector<AudioStreamInfo> outputs;
    std::vector<AudioStreamInfo> inputs;
    bool outputs_available = false;
    bool inputs_available = false;
};

// Pure JSON -> structs conversion for `pactl -f json list {sink-inputs,
// source-outputs}` output. Malformed input yields an empty list.
std::vector<AudioStreamInfo> parse_audio_streams_json(
    std::string_view json_text,
    bool is_input
);

AudioStreamList list_audio_streams(
    const realmheart::core::CommandOptions& options = {}
);

bool set_audio_stream_volume(
    bool is_input,
    std::uint32_t index,
    double volume_percent,
    const realmheart::core::CommandOptions& options = {}
);

bool set_audio_stream_muted(
    bool is_input,
    std::uint32_t index,
    bool muted,
    const realmheart::core::CommandOptions& options = {}
);

} // namespace realmheart::services
