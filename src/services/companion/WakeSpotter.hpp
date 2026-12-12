#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace realmheart::services::companion {

// Wake-phrase spotter backed by the bundled python helper
// (assets/companion/wake_spotter.py: sliding-window Parakeet ASR
// verification against parakeet-server; L-27 — not sherpa KWS).
// PCM frames are written to the helper's stdin; READY/WAKE/ERROR
// lines come back on stdout. All callbacks run on the caller's
// GLib main context.
class WakeSpotter {
public:
    using WakeCallback = std::function<void()>;
    using ReadyCallback = std::function<void()>;
    using ErrorCallback = std::function<void(const std::string& error)>;

    WakeSpotter();
    ~WakeSpotter();

    WakeSpotter(const WakeSpotter&) = delete;
    WakeSpotter& operator=(const WakeSpotter&) = delete;

    // Resolve the helper script: $REALMHEART_COMPANION_SPOTTER, then
    // exe-relative installed/dev layouts. Empty when not found.
    [[nodiscard]] static std::filesystem::path resolve_helper_path();

    [[nodiscard]] bool start(const std::filesystem::path& stt_model_path,
                             const std::filesystem::path& server_bin,
                             const std::string& phrase, WakeCallback on_wake,
                             ReadyCallback on_ready, ErrorCallback on_error,
                             const std::filesystem::path& helper_override = {});
    void feed(const std::int16_t* samples, std::size_t count);
    void stop();

    [[nodiscard]] bool ready() const;
    [[nodiscard]] bool running() const;

    struct State;

private:
    std::shared_ptr<State> state_;
};

} // namespace realmheart::services::companion
