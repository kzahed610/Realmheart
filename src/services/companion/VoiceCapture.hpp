#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace realmheart::services::companion {

// Microphone capture via a `parec` subprocess streaming raw s16le PCM.
// Frames (20 ms = 320 samples @16kHz) arrive on the caller's GLib main
// context. One owner at a time; no silent device fallback — spawn/read
// failures surface through the error callback.
class VoiceCapture {
public:
    using FrameCallback = std::function<void(const std::int16_t* samples, std::size_t count)>;
    using ErrorCallback = std::function<void(const std::string& error)>;

    static constexpr std::size_t kFrameSamples = 320;

    VoiceCapture();
    ~VoiceCapture();

    VoiceCapture(const VoiceCapture&) = delete;
    VoiceCapture& operator=(const VoiceCapture&) = delete;

    [[nodiscard]] bool start(FrameCallback on_frame, ErrorCallback on_error);
    void stop();
    [[nodiscard]] bool running() const;

    struct State;

private:
    std::shared_ptr<State> state_;
};

} // namespace realmheart::services::companion
