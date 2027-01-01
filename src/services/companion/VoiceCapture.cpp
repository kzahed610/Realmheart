#include "services/companion/VoiceCapture.hpp"

#include "core/Command.hpp"

#include <gio/gio.h>

#include <array>
#include <sstream>
#include <utility>
#include <vector>

namespace realmheart::services::companion {

struct VoiceCapture::State {
    GSubprocess* process = nullptr;
    GInputStream* input = nullptr;
    GCancellable* cancellable = nullptr;
    FrameCallback on_frame;
    ErrorCallback on_error;
    std::vector<std::uint8_t> pending;
    bool running = false;
    bool stopping = false;
    std::string device;     // device passed to the live parec
    std::string pin_device; // REALMHEART_VOICE_SOURCE pin (empty = none)
    guint watch_source = 0;
    struct WatchHolder;
    WatchHolder* watch_holder = nullptr;
};

struct VoiceCapture::State::WatchHolder {
    std::shared_ptr<VoiceCapture::State> state;
};

namespace {

void finish_with_error(const std::shared_ptr<VoiceCapture::State>& state,
                       const std::string& message) {
    if (!state->running || state->stopping) {
        return;
    }
    state->running = false;
    if (state->on_error) {
        state->on_error(message);
    }
}

void read_more(const std::shared_ptr<VoiceCapture::State>& state);

struct ReadHolder {
    std::shared_ptr<VoiceCapture::State> state;
    std::array<std::uint8_t, 8192> buffer{};
};

void on_read(GObject* source, GAsyncResult* result, gpointer data) {
    auto* holder = static_cast<ReadHolder*>(data);
    std::shared_ptr<VoiceCapture::State> state = holder->state;
    GError* error = nullptr;
    const gssize read =
        g_input_stream_read_finish(G_INPUT_STREAM(source), result, &error);
    if (!state->running) {
        delete holder;
        return;
    }
    if (read < 0) {
        const std::string message =
            error != nullptr ? error->message : "microphone read failed";
        if (error != nullptr) {
            g_error_free(error);
        }
        delete holder;
        finish_with_error(state, message);
        return;
    }
    if (read == 0) {
        delete holder;
        finish_with_error(state, "microphone capture ended (parec exited)");
        return;
    }
    state->pending.insert(state->pending.end(), holder->buffer.begin(),
                          holder->buffer.begin() + read);
    delete holder;
    constexpr std::size_t kFrameBytes = VoiceCapture::kFrameSamples * 2;
    while (state->pending.size() >= kFrameBytes) {
        if (state->on_frame) {
            state->on_frame(
                reinterpret_cast<const std::int16_t*>(state->pending.data()),
                VoiceCapture::kFrameSamples);
        }
        state->pending.erase(state->pending.begin(),
                             state->pending.begin() +
                                 static_cast<std::ptrdiff_t>(kFrameBytes));
        if (!state->running) {
            return;
        }
    }
    read_more(state);
}

void read_more(const std::shared_ptr<VoiceCapture::State>& state) {
    if (!state->running || state->input == nullptr) {
        return;
    }
    auto* holder = new ReadHolder{state, {}};
    g_input_stream_read_async(G_INPUT_STREAM(state->input), holder->buffer.data(),
                              holder->buffer.size(), G_PRIORITY_DEFAULT,
                              state->cancellable, &on_read, holder);
}

// Pinned-source presence via `pactl list sources short` (name = field
// 2). `pactl get-source-info <name>` fails for every source on this
// PipeWire build (owner-hit 2026-12-28) — see start() history.
bool pin_source_present(const std::string& device) {
    core::CommandOptions options;
    options.deadline = std::chrono::milliseconds(2000);
    const core::CommandResult check =
        core::run_capture({"pactl", "list", "sources", "short"}, options);
    if (!check.succeeded()) {
        return false;
    }
    std::istringstream lines(check.output);
    std::string line;
    while (std::getline(lines, line)) {
        const std::size_t tab = line.find('\t');
        if (tab == std::string::npos) {
            continue;
        }
        const std::size_t tab2 = line.find('\t', tab + 1);
        const std::string name =
            line.substr(tab + 1, tab2 == std::string::npos ? std::string::npos
                                                           : tab2 - tab - 1);
        if (name == device) {
            return true;
        }
    }
    return false;
}

bool spawn_parec(const std::shared_ptr<VoiceCapture::State>& state,
                 const std::string& device);
gboolean on_pin_watch(gpointer data);

void arm_pin_watch(const std::shared_ptr<VoiceCapture::State>& state) {
    if (state->pin_device.empty() || state->watch_source != 0) {
        return;
    }
    auto* holder = new VoiceCapture::State::WatchHolder{state};
    state->watch_holder = holder;
    state->watch_source = g_timeout_add_seconds(10, &on_pin_watch, holder);
}

// Re-pin watch (owner-hit 2027-01-01): capture latched the laptop-mic
// fallback at spawn when the BT headset was disconnected; connecting
// it later never re-pinned until restart. Poll presence every 10s
// while a pin is configured; respawn when the wanted device changes.
gboolean on_pin_watch(gpointer data) {
    auto* holder = static_cast<VoiceCapture::State::WatchHolder*>(data);
    std::shared_ptr<VoiceCapture::State> state = holder->state;
    state->watch_source = 0; // this dispatch is ending either way
    if (!state->running || state->pin_device.empty()) {
        state->watch_holder = nullptr;
        delete holder;
        return G_SOURCE_REMOVE;
    }

    const bool present = pin_source_present(state->pin_device);
    const std::string wanted =
        present ? state->pin_device : std::string("@DEFAULT_SOURCE@");
    if (wanted == state->device) {
        // Re-arm replaces this dispatch: MUST return REMOVE below, or
        // the continuing source plus the new one double every 10s
        // (timer multiplication -> main-thread saturation. owner-hit).
        state->watch_source = g_timeout_add_seconds(10, &on_pin_watch, holder);
        return G_SOURCE_REMOVE;
    }
    g_message("voice capture: re-pinning source %s -> %s", state->device.c_str(),
              wanted.c_str());
    // Respawn in place: stop() would remove this very watch source
    // (already detached above) and delete the holder — hand ownership
    // off first so stop() skips it, then respawn re-arms a fresh watch.
    state->watch_holder = nullptr;
    delete holder;
    const VoiceCapture::FrameCallback on_frame = state->on_frame;
    const VoiceCapture::ErrorCallback on_error = state->on_error;
    state->running = false;
    if (state->cancellable != nullptr) {
        g_cancellable_cancel(state->cancellable);
    }
    if (state->process != nullptr) {
        g_subprocess_force_exit(state->process);
        g_subprocess_wait(state->process, nullptr, nullptr);
        g_object_unref(state->process);
        state->process = nullptr;
    }
    state->input = nullptr;
    if (state->cancellable != nullptr) {
        g_object_unref(state->cancellable);
        state->cancellable = nullptr;
    }
    state->pending.clear();
    state->on_frame = on_frame;
    state->on_error = on_error;
    spawn_parec(state, wanted);
    return G_SOURCE_REMOVE;
}

bool spawn_parec(const std::shared_ptr<VoiceCapture::State>& state,
                 const std::string& device) {
    gchar* parec = g_find_program_in_path("parec");
    if (parec == nullptr) {
        if (state->on_error) {
            state->on_error("parec not found in PATH");
        }
        return false;
    }
    const std::string device_arg = std::string("--device=") + device;
    GError* error = nullptr;
    GSubprocess* process = g_subprocess_new(
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                      G_SUBPROCESS_FLAGS_STDERR_SILENCE),
        &error, parec, "--raw", "--format=s16le", "--rate=16000", "--channels=1",
        device_arg.c_str(), "--latency-msec=50", nullptr);
    g_free(parec);
    if (process == nullptr) {
        const std::string message =
            error != nullptr ? error->message : "parec spawn failed";
        if (error != nullptr) {
            g_error_free(error);
        }
        if (state->on_error) {
            state->on_error(message);
        }
        return false;
    }
    state->process = process;
    state->input = g_subprocess_get_stdout_pipe(process);
    state->cancellable = g_cancellable_new();
    state->device = device;
    state->running = true;
    read_more(state);
    arm_pin_watch(state);
    return true;
}

} // namespace

VoiceCapture::VoiceCapture() : state_(std::make_shared<State>()) {}

VoiceCapture::~VoiceCapture() {
    stop();
}

bool VoiceCapture::start(FrameCallback on_frame, ErrorCallback on_error) {
    stop();
    state_->on_frame = std::move(on_frame);
    state_->on_error = std::move(on_error);
    state_->pending.clear();
    state_->stopping = false;

    // REALMHEART_VOICE_SOURCE overrides the capture device (diagnostic
    // hook: point at a virtual sink monitor to exercise the wake/STT
    // pipeline without a microphone). Unset = server default source.
    // A pinned-but-GONE device (e.g. Bluetooth headset disconnected)
    // makes parec stream pure silence forever — a deaf session with no
    // error anywhere (owner-hit). Verify existence and fall back to the
    // system default for this session when the pin is dead.
    const char* source_env = std::getenv("REALMHEART_VOICE_SOURCE");
    state_->pin_device =
        source_env != nullptr && source_env[0] != '\0' ? source_env : "";
    std::string device = "@DEFAULT_SOURCE@";
    if (!state_->pin_device.empty()) {
        if (pin_source_present(state_->pin_device)) {
            device = state_->pin_device;
        } else {
            g_warning("voice capture: pinned source '%s' unavailable; using default source",
                      state_->pin_device.c_str());
        }
    }
    return spawn_parec(state_, device);
}

void VoiceCapture::stop() {
    if (state_ == nullptr) {
        return;
    }
    state_->stopping = true;
    if (state_->watch_source != 0) {
        g_source_remove(state_->watch_source);
        state_->watch_source = 0;
    }
    if (state_->watch_holder != nullptr) {
        delete state_->watch_holder;
        state_->watch_holder = nullptr;
    }
    const bool was_running = state_->running;
    state_->running = false;
    if (state_->cancellable != nullptr) {
        g_cancellable_cancel(state_->cancellable);
    }
    if (state_->process != nullptr) {
        g_subprocess_force_exit(state_->process);
        g_subprocess_wait(state_->process, nullptr, nullptr);
        g_object_unref(state_->process);
        state_->process = nullptr;
    }
    state_->input = nullptr; // owned by the process object
    if (state_->cancellable != nullptr) {
        g_object_unref(state_->cancellable);
        state_->cancellable = nullptr;
    }
    state_->pending.clear();
    state_->stopping = false;
    (void)was_running;
}

bool VoiceCapture::running() const {
    return state_ != nullptr && state_->running;
}

} // namespace realmheart::services::companion
