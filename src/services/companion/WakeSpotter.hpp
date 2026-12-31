#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

namespace realmheart::services::companion {

// Wake-phrase spotter backed by the bundled python helper
// (assets/companion/wake_spotter.py: sherpa KWS primary when a KWS
// model dir is configured, Parakeet sliding-window ASR verification;
// see wake_spotter.py header for the hybrid contract).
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

    // kws_model_dir may be empty (Parakeet-only mode). server_bin /
    // stt_model_path may be empty when a KWS model is present (the
    // helper then spots KWS-only and trusts hits unconfirmed).
    [[nodiscard]] bool start(const std::filesystem::path& stt_model_path,
                             const std::filesystem::path& server_bin,
                             const std::string& phrase,
                             const std::filesystem::path& kws_model_dir,
                             WakeCallback on_wake,
                             ReadyCallback on_ready, ErrorCallback on_error,
                             const std::filesystem::path& helper_override = {});
    void feed(const std::int16_t* samples, std::size_t count);
    // Blocking stop (destructor/teardown): graceful stdin-close ->
    // SIGTERM -> force-exit escalation, pumped on a nested loop.
    void stop();
    // Async stop (NM-9): same escalation, but returns immediately —
    // UI call sites (disable/rewire) must never freeze on the helper.
    // A fresh start() may spawn the replacement while the old helper
    // winds down; generation guards keep its callbacks inert.
    void stop_async();

    [[nodiscard]] bool ready() const;
    [[nodiscard]] bool running() const;

    struct State;

private:
    std::shared_ptr<State> state_;
};

} // namespace realmheart::services::companion
