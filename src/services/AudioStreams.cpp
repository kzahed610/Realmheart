#include "services/AudioStreams.hpp"

#include "core/Command.hpp"

#include <nlohmann_json/json.hpp>

#include <algorithm>
#include <cmath>

namespace realmheart::services {
namespace {

using json = nlohmann::json;

std::string json_string(const json& object, const char* key) {
    const auto found = object.find(key);
    if (found == object.end() || !found->is_string()) return {};
    return found->get<std::string>();
}

double stream_volume_percent(const json& entry) {
    const auto volume = entry.find("volume");
    if (volume == entry.end() || !volume->is_object() || volume->empty()) return 0.0;

    double total = 0.0;
    std::size_t channels = 0;
    for (const auto& [channel, values] : volume->items()) {
        (void)channel;
        if (!values.is_object()) continue;
        double percent = 0.0;
        if (const auto reported = values.find("value_percent");
            reported != values.end() && reported->is_string()) {
            const std::string text = reported->get<std::string>();
            try {
                percent = std::stod(text);
            } catch (...) {
                percent = 0.0;
            }
        } else if (const auto raw = values.find("value");
                   raw != values.end() && raw->is_number()) {
            // PipeWire pulse layer: 65536 == 100%.
            percent = raw->get<double>() * 100.0 / 65536.0;
        }
        if (std::isfinite(percent) && percent >= 0.0) {
            total += percent;
            ++channels;
        }
    }
    return channels == 0 ? 0.0 : total / static_cast<double>(channels);
}

std::optional<std::vector<AudioStreamInfo>> list_one_kind(
    const char* pactl_argument,
    bool is_input,
    const realmheart::core::CommandOptions& options
) {
    if (!realmheart::core::command_exists("pactl")) return std::nullopt;
    const auto result = realmheart::core::run_capture(
        {"pactl", "-f", "json", "list", pactl_argument},
        options
    );
    if (!result.succeeded() || result.truncated) return std::nullopt;
    return parse_audio_streams_json(result.output, is_input);
}

bool run_stream_command(
    const std::vector<std::string>& arguments,
    const realmheart::core::CommandOptions& options
) {
    if (!realmheart::core::command_exists("pactl")) return false;
    return realmheart::core::run_capture(arguments, options).succeeded();
}

} // namespace

std::vector<AudioStreamInfo> parse_audio_streams_json(
    std::string_view json_text,
    bool is_input
) {
    std::vector<AudioStreamInfo> streams;
    try {
        const auto parsed = json::parse(json_text, nullptr, /*allow_exceptions=*/false);
        if (!parsed.is_array()) return streams;

        for (const auto& entry : parsed) {
            if (!entry.is_object()) continue;
            AudioStreamInfo info;
            info.is_input = is_input;
            if (const auto index = entry.find("index");
                index != entry.end() && index->is_number_unsigned()) {
                info.index = static_cast<std::uint32_t>(index->get<std::uint64_t>());
            } else {
                continue;
            }
            if (info.index == 0) continue;

            if (const auto mute = entry.find("mute");
                mute != entry.end() && mute->is_boolean()) {
                info.muted = mute->get<bool>();
            }
            info.volume_percent = stream_volume_percent(entry);

            if (const auto properties = entry.find("properties");
                properties != entry.end() && properties->is_object()) {
                info.app_name = json_string(*properties, "application.name");
                info.app_binary = json_string(*properties, "application.process.binary");
                info.media_name = json_string(*properties, "media.name");
                info.icon_name = json_string(*properties, "application.icon_name");
            }
            if (info.app_name.empty()) info.app_name = "Unknown app";
            streams.push_back(std::move(info));
        }
    } catch (...) {
        return {};
    }
    return streams;
}

AudioStreamList list_audio_streams(const realmheart::core::CommandOptions& options) {
    AudioStreamList list;
    if (auto outputs = list_one_kind("sink-inputs", false, options)) {
        list.outputs = std::move(*outputs);
        list.outputs_available = true;
    }
    if (auto inputs = list_one_kind("source-outputs", true, options)) {
        list.inputs = std::move(*inputs);
        list.inputs_available = true;
    }
    return list;
}

bool set_audio_stream_volume(
    bool is_input,
    std::uint32_t index,
    double volume_percent,
    const realmheart::core::CommandOptions& options
) {
    if (index == 0 || !std::isfinite(volume_percent)) return false;
    const long long clamped = std::clamp<long long>(
        std::lround(volume_percent), 0LL, 100LL
    );
    const std::vector<std::string> arguments = {
        "pactl",
        is_input ? "set-source-output-volume" : "set-sink-input-volume",
        std::to_string(index),
        std::to_string(clamped) + "%",
    };
    return run_stream_command(arguments, options);
}

bool set_audio_stream_muted(
    bool is_input,
    std::uint32_t index,
    bool muted,
    const realmheart::core::CommandOptions& options
) {
    if (index == 0) return false;
    const std::vector<std::string> arguments = {
        "pactl",
        is_input ? "set-source-output-mute" : "set-sink-input-mute",
        std::to_string(index),
        muted ? "1" : "0",
    };
    return run_stream_command(arguments, options);
}

} // namespace realmheart::services
