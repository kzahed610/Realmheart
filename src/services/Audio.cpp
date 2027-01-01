#include "services/Audio.hpp"

#include "core/Command.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cmath>
#include <optional>
#include <sstream>
#include <string_view>

namespace realmheart::services {
namespace {

constexpr std::string_view kDefaultSink = "@DEFAULT_AUDIO_SINK@";
constexpr std::string_view kDefaultSource = "@DEFAULT_AUDIO_SOURCE@";

std::optional<AudioState> read_sink(
    std::string_view target,
    const realmheart::core::CommandOptions& options
) {
    const auto result = realmheart::core::run_capture(
        {"wpctl", "get-volume", std::string(target)},
        options
    );
    if (!result.succeeded() || result.truncated) return std::nullopt;

    std::istringstream fields(result.output);
    std::string label;
    double volume = 0.0;
    if (!(fields >> label >> volume) || label != "Volume:" || !std::isfinite(volume)) {
        return std::nullopt;
    }

    AudioState state;
    state.raw_status = result.output;
    state.volume = volume;
    state.muted = result.output.find("[MUTED]") != std::string::npos;
    return state;
}

std::optional<std::string> sink_id_from_status(
    const realmheart::core::CommandOptions& options
) {
    auto status = realmheart::core::run_capture(
        {"wpctl", "status", "-n"},
        options
    );
    if (!status.succeeded()) {
        status = realmheart::core::run_capture({"wpctl", "status"}, options);
    }
    if (!status.succeeded() || status.truncated || status.output.empty()) {
        return std::nullopt;
    }

    bool in_sinks = false;
    std::optional<std::string> first_sink;
    std::optional<std::string> preferred_hardware_sink;
    std::stringstream lines(status.output);
    std::string line;
    while (std::getline(lines, line)) {
        if (!in_sinks) {
            if (line.find("Sinks:") != std::string::npos) in_sinks = true;
            continue;
        }

        if (line.find("Sources:") != std::string::npos ||
            line.find("Filters:") != std::string::npos ||
            line.find("Streams:") != std::string::npos ||
            line.find("Settings") != std::string::npos ||
            line.find("Video") != std::string::npos) {
            break;
        }

        const auto digit = line.find_first_of("0123456789");
        if (digit == std::string::npos) continue;
        const auto end = line.find_first_not_of("0123456789", digit);
        if (end == std::string::npos || line[end] != '.') continue;

        const std::string id = line.substr(digit, end - digit);
        int parsed = 0;
        const auto [parsed_end, error] = std::from_chars(
            id.data(), id.data() + id.size(), parsed
        );
        if (error != std::errc{} || parsed_end != id.data() + id.size() || parsed <= 0) {
            continue;
        }

        if (!first_sink) first_sink = id;
        if (line.find('*') != std::string::npos) return id;
        if (!preferred_hardware_sink &&
            (line.find("Built-in") != std::string::npos ||
             line.find("Speaker") != std::string::npos ||
             line.find("Analog Stereo") != std::string::npos)) {
            preferred_hardware_sink = id;
        }
    }
    return preferred_hardware_sink ? preferred_hardware_sink : first_sink;
}

// Slider/OSD targeting (owner 2026-12-29 revert): volume controls
// ALWAYS target the system-default sink/source — the devices the
// user actually hears/speaks through. The env pins
// (REALMHEART_LIVE_SINK / REALMHEART_VOICE_SOURCE) route companion
// playback/capture only; pinning the sliders to them (2026-12-28)
// made the sidebar adjust inaudible hardware while the real output
// stayed put (owner-hit). Fallbacks: status-enumerated hardware
// sink/source when the default token is unavailable.
//
// Opt-in dual-write (REALMHEART_SLIDER_PINNED=1, user-local setups
// only — NOT the default for other users): split-routing setups
// (e.g. BT mic capture + laptop-speaker replies while media uses
// the BT default) ALSO read/write the pinned device (by NAME via
// pactl; wpctl rejects names) so the one slider moves everything
// the user actually hears. Off by default; the 2026-12-29 contract
// above remains the generic behavior.

[[nodiscard]] bool slider_pinned_enabled() {
    const char* env = std::getenv("REALMHEART_SLIDER_PINNED");
    return env != nullptr && std::string_view(env) == "1";
}

[[nodiscard]] std::string pinned_sink_name() {
    const char* env = std::getenv("REALMHEART_LIVE_SINK");
    return env != nullptr ? env : "";
}

[[nodiscard]] std::string pinned_source_name() {
    const char* env = std::getenv("REALMHEART_VOICE_SOURCE");
    return env != nullptr ? env : "";
}

// Pinned-device volume by NAME via pactl (wpctl only accepts numeric
// PipeWire IDs / @DEFAULT_*@ tokens). Returns nullopt when pactl is
// unavailable or the device name does not resolve.
[[nodiscard]] std::optional<AudioState> read_pinned_state(
    bool sink, const std::string& name,
    const realmheart::core::CommandOptions& options
) {
    if (name.empty()) {
        return std::nullopt;
    }
    const auto vol = realmheart::core::run_capture(
        {"pactl", sink ? "get-sink-volume" : "get-source-volume", name},
        options);
    if (!vol.succeeded() || vol.truncated) {
        return std::nullopt;
    }
    AudioState state;
    bool have_volume = false;
    std::istringstream stream(vol.output);
    std::string token;
    while (stream >> token) {
        if (!token.empty() && token.back() == '%') {
            char* end = nullptr;
            const double pct = std::strtod(token.c_str(), &end);
            if (end != token.c_str() && *end == '%') {
                state.volume = pct / 100.0;
                have_volume = true;
                break;
            }
        }
    }
    if (!have_volume) {
        return std::nullopt;
    }
    const auto mute = realmheart::core::run_capture(
        {"pactl", sink ? "get-sink-mute" : "get-source-mute", name},
        options);
    state.muted = mute.succeeded() && mute.output.find("yes") != std::string::npos;
    return state;
}

bool write_pinned_volume(
    bool sink, const std::string& name, double volume,
    const realmheart::core::CommandOptions& options
) {
    if (name.empty()) {
        return false;
    }
    const double requested = std::clamp(volume, 0.0, 1.0);
    if (requested > 0.0) {
        (void)realmheart::core::run_capture(
            {"pactl", sink ? "set-sink-mute" : "set-source-mute", name, "0"},
            options);
    }
    const std::string pct = std::to_string(
        static_cast<long long>(std::llround(requested * 100.0))) + "%";
    const auto write = realmheart::core::run_capture(
        {"pactl", sink ? "set-sink-volume" : "set-source-volume", name, pct},
        options);
    return write.succeeded();
}

std::optional<std::string> writable_sink_target(
    const realmheart::core::CommandOptions& options
) {
    if (read_sink(kDefaultSink, options)) return std::string(kDefaultSink);
    return sink_id_from_status(options);
}

std::optional<std::string> source_id_from_status(
    const realmheart::core::CommandOptions& options
) {
    auto status = realmheart::core::run_capture(
        {"wpctl", "status", "-n"},
        options
    );
    if (!status.succeeded()) {
        status = realmheart::core::run_capture({"wpctl", "status"}, options);
    }
    if (!status.succeeded() || status.truncated || status.output.empty()) {
        return std::nullopt;
    }

    bool in_sources = false;
    std::optional<std::string> first_source;
    std::stringstream lines(status.output);
    std::string line;
    while (std::getline(lines, line)) {
        if (!in_sources) {
            if (line.find("Sources:") != std::string::npos) in_sources = true;
            continue;
        }
        if (line.find("Filters:") != std::string::npos ||
            line.find("Streams:") != std::string::npos ||
            line.find("Settings") != std::string::npos ||
            line.find("Sinks:") != std::string::npos) {
            break;
        }

        const auto digit = line.find_first_of("0123456789");
        if (digit == std::string::npos) continue;
        const auto end = line.find_first_not_of("0123456789", digit);
        if (end == std::string::npos || line[end] != '.') continue;

        const std::string id = line.substr(digit, end - digit);
        int parsed = 0;
        const auto [parsed_end, error] = std::from_chars(
            id.data(), id.data() + id.size(), parsed
        );
        if (error != std::errc{} || parsed_end != id.data() + id.size() || parsed <= 0) {
            continue;
        }

        if (!first_source) first_source = id;
        if (line.find('*') != std::string::npos) return id;
    }
    return first_source;
}

std::optional<std::string> writable_source_target(
    const realmheart::core::CommandOptions& options
) {
    if (read_sink(kDefaultSource, options)) return std::string(kDefaultSource);
    return source_id_from_status(options);
}

AudioMutationResult set_volume_on_target(
    const std::string& target,
    double volume,
    const realmheart::core::CommandOptions& options
) {
    AudioMutationResult mutation;
    const double requested = std::clamp(volume, 0.0, 1.0);
    if (requested > 0.0) {
        // Raising the slider must be audible: wpctl set-volume does
        // not clear mute (owner-hit: slider "did nothing" on a muted
        // BT sink). Best-effort unmute before the write.
        (void)realmheart::core::run_capture(
            {"wpctl", "set-mute", target, "0"},
            options
        );
    }
    const auto write = realmheart::core::run_capture(
        {"wpctl", "set-volume", target, std::to_string(requested)},
        options
    );
    if (!write.succeeded()) {
        mutation.error = realmheart::core::command_failure_detail(write, "wpctl set-volume failed");
        return mutation;
    }

    const auto readback = read_sink(target, options);
    if (!readback) {
        mutation.error = "Audio state unavailable after mutation";
        return mutation;
    }

    mutation.state = *readback;
    mutation.success = std::abs(mutation.state.volume - requested) <= 0.005;
    if (!mutation.success) mutation.error = "Audio readback did not match requested volume";
    return mutation;
}

} // namespace

std::optional<AudioState> Audio::read_default_sink(
    const realmheart::core::CommandOptions& options
) {
    if (!realmheart::core::command_exists("wpctl")) return std::nullopt;
    if (slider_pinned_enabled()) {
        if (const auto pinned = read_pinned_state(true, pinned_sink_name(), options)) {
            return pinned;
        }
    }
    if (const auto direct = read_sink(kDefaultSink, options)) return direct;
    const auto fallback = sink_id_from_status(options);
    return fallback ? read_sink(*fallback, options) : std::nullopt;
}

AudioMutationResult Audio::set_default_sink_volume(
    double volume,
    const realmheart::core::CommandOptions& options
) {
    AudioMutationResult mutation;
    if (!realmheart::core::command_exists("wpctl")) {
        mutation.error = "wpctl not found";
        return mutation;
    }

    const auto target = writable_sink_target(options);
    if (!target) {
        mutation.error = "No usable audio sink found";
        return mutation;
    }

    AudioMutationResult result = set_volume_on_target(*target, volume, options);
    if (result.success && slider_pinned_enabled()) {
        const std::string pinned = pinned_sink_name();
        // Best-effort: primary (default) write already succeeded.
        (void)write_pinned_volume(true, pinned, volume, options);
    }
    return result;
}

std::optional<AudioState> Audio::read_default_source(
    const realmheart::core::CommandOptions& options
) {
    if (!realmheart::core::command_exists("wpctl")) return std::nullopt;
    if (slider_pinned_enabled()) {
        if (const auto pinned = read_pinned_state(false, pinned_source_name(), options)) {
            return pinned;
        }
    }
    if (const auto direct = read_sink(kDefaultSource, options)) return direct;
    const auto fallback = source_id_from_status(options);
    return fallback ? read_sink(*fallback, options) : std::nullopt;
}

AudioMutationResult Audio::set_default_source_volume(
    double volume,
    const realmheart::core::CommandOptions& options
) {
    AudioMutationResult mutation;
    if (!realmheart::core::command_exists("wpctl")) {
        mutation.error = "wpctl not found";
        return mutation;
    }

    const auto target = writable_source_target(options);
    if (!target) {
        mutation.error = "No usable audio source found";
        return mutation;
    }

    AudioMutationResult result = set_volume_on_target(*target, volume, options);
    if (result.success && slider_pinned_enabled()) {
        const std::string pinned = pinned_source_name();
        (void)write_pinned_volume(false, pinned, volume, options);
    }
    return result;
}

} // namespace realmheart::services
