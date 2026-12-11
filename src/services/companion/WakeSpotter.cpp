#include "services/companion/WakeSpotter.hpp"

#include <gio/gio.h>
#include <unistd.h>

#include <csignal>
#include <deque>
#include <utility>

namespace realmheart::services::companion {

struct WakeSpotter::State {
    GSubprocess* process = nullptr;
    GDataInputStream* input = nullptr;
    GOutputStream* output = nullptr;
    GCancellable* cancellable = nullptr;
    WakeCallback on_wake;
    ReadyCallback on_ready;
    ErrorCallback on_error;
    std::deque<GBytes*> write_queue;
    bool write_in_flight = false;
    bool ready = false;
    bool running = false;
    bool stopping = false;
};

namespace {

void finish_with_error(const std::shared_ptr<WakeSpotter::State>& state,
                       const std::string& message) {
    if (!state->running || state->stopping) {
        return;
    }
    state->running = false;
    state->ready = false;
    if (state->on_error) {
        state->on_error(message);
    }
}

void read_line_more(const std::shared_ptr<WakeSpotter::State>& state);

struct LineHolder {
    std::shared_ptr<WakeSpotter::State> state;
};

void on_line(GObject* source, GAsyncResult* result, gpointer data) {
    auto* holder = static_cast<LineHolder*>(data);
    std::shared_ptr<WakeSpotter::State> state = holder->state;
    delete holder;
    if (!state->running) {
        return;
    }
    GError* error = nullptr;
    gchar* line = g_data_input_stream_read_line_finish(
        G_DATA_INPUT_STREAM(source), result, nullptr, &error);
    if (line == nullptr) {
        const std::string message =
            error != nullptr ? error->message : "wake spotter ended";
        if (error != nullptr) {
            g_error_free(error);
        }
        finish_with_error(state, message);
        return;
    }
    const std::string text = line;
    g_free(line);
    if (text == "READY") {
        state->ready = true;
        if (state->on_ready) {
            state->on_ready();
        }
    } else if (text == "WAKE") {
        if (state->on_wake) {
            state->on_wake();
        }
    } else if (text.rfind("ERROR", 0) == 0) {
        finish_with_error(state, text);
        return;
    }
    if (state->running) {
        read_line_more(state);
    }
}

void read_line_more(const std::shared_ptr<WakeSpotter::State>& state) {
    if (!state->running || state->input == nullptr) {
        return;
    }
    auto* holder = new LineHolder{state};
    g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(state->input),
                                        G_PRIORITY_DEFAULT, state->cancellable,
                                        &on_line, holder);
}

struct WriteHolder {
    std::shared_ptr<WakeSpotter::State> state;
    GBytes* bytes = nullptr; // owned until the write completes
};

void pump_writes(const std::shared_ptr<WakeSpotter::State>& state);

void on_written(GObject* source, GAsyncResult* result, gpointer data) {
    auto* holder = static_cast<WriteHolder*>(data);
    std::shared_ptr<WakeSpotter::State> state = holder->state;
    GBytes* bytes = holder->bytes;
    delete holder;
    state->write_in_flight = false;
    GError* error = nullptr;
    (void)g_output_stream_write_finish(G_OUTPUT_STREAM(source), result, &error);
    if (bytes != nullptr) {
        g_bytes_unref(bytes);
    }
    if (error != nullptr) {
        const std::string message = error->message;
        g_error_free(error);
        finish_with_error(state, message);
        return;
    }
    pump_writes(state);
}

void pump_writes(const std::shared_ptr<WakeSpotter::State>& state) {
    if (!state->running || state->write_in_flight || state->write_queue.empty() ||
        state->output == nullptr) {
        return;
    }
    GBytes* bytes = state->write_queue.front();
    state->write_queue.pop_front();
    state->write_in_flight = true;
    auto* holder = new WriteHolder{state, bytes};
    gsize size = 0;
    const gconstpointer data = g_bytes_get_data(bytes, &size);
    g_output_stream_write_async(G_OUTPUT_STREAM(state->output),
                                const_cast<gpointer>(data), size,
                                G_PRIORITY_DEFAULT, state->cancellable, &on_written,
                                holder);
}

[[nodiscard]] std::filesystem::path exe_dir() {
    char buffer[4096];
    const ssize_t len = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (len <= 0) {
        return {};
    }
    buffer[len] = '\0';
    return std::filesystem::path(buffer).parent_path();
}

} // namespace

WakeSpotter::WakeSpotter() : state_(std::make_shared<State>()) {}

WakeSpotter::~WakeSpotter() {
    stop();
}

std::filesystem::path WakeSpotter::resolve_helper_path() {
    if (const char* env = std::getenv("REALMHEART_COMPANION_SPOTTER");
        env != nullptr && env[0] != '\0') {
        return std::filesystem::path(env);
    }
    const std::filesystem::path dir = exe_dir();
    if (dir.empty()) {
        return {};
    }
    // Installed layout (<prefix>/bin/realmheart) and dev layout
    // (<repo>/build-hybrid/realmheart).
    const std::filesystem::path candidates[] = {
        dir / ".." / "share" / "realmheart" / "assets" / "companion" / "wake_spotter.py",
        dir / ".." / "assets" / "companion" / "wake_spotter.py",
        dir / "assets" / "companion" / "wake_spotter.py",
    };
    for (const auto& candidate : candidates) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(candidate, ec)) {
            return candidate;
        }
    }
    return {};
}

bool WakeSpotter::start(const std::filesystem::path& stt_model_path,
                        const std::filesystem::path& server_bin, const std::string& phrase,
                        WakeCallback on_wake, ReadyCallback on_ready, ErrorCallback on_error,
                        const std::filesystem::path& helper_override) {
    stop();
    state_->on_wake = std::move(on_wake);
    state_->on_ready = std::move(on_ready);
    state_->on_error = std::move(on_error);
    state_->stopping = false;
    state_->ready = false;

    const std::filesystem::path helper =
        helper_override.empty() ? resolve_helper_path() : helper_override;
    if (helper.empty() || !std::filesystem::is_regular_file(helper)) {
        if (state_->on_error) {
            state_->on_error("wake spotter helper not found");
        }
        return false;
    }
    gchar* python = g_find_program_in_path("python3");
    if (python == nullptr) {
        if (state_->on_error) {
            state_->on_error("python3 not found in PATH");
        }
        return false;
    }
    const std::string model_arg = stt_model_path.string();
    const std::string server_arg = server_bin.string();
    const std::string helper_arg = helper.string();
    GError* error = nullptr;
    GSubprocess* process = g_subprocess_new(
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDIN_PIPE |
                                      G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                      G_SUBPROCESS_FLAGS_STDERR_SILENCE),
        &error, python, helper_arg.c_str(), "--server-bin", server_arg.c_str(),
        "--stt-model", model_arg.c_str(), "--phrase", phrase.c_str(), nullptr);
    g_free(python);
    if (process == nullptr) {
        const std::string message =
            error != nullptr ? error->message : "wake spotter spawn failed";
        if (error != nullptr) {
            g_error_free(error);
        }
        if (state_->on_error) {
            state_->on_error(message);
        }
        return false;
    }
    state_->process = process;
    state_->input =
        G_DATA_INPUT_STREAM(g_data_input_stream_new(g_subprocess_get_stdout_pipe(process)));
    g_data_input_stream_set_newline_type(state_->input, G_DATA_STREAM_NEWLINE_TYPE_LF);
    state_->output = g_subprocess_get_stdin_pipe(process);
    state_->cancellable = g_cancellable_new();
    state_->running = true;
    read_line_more(state_);
    return true;
}

void WakeSpotter::feed(const std::int16_t* samples, std::size_t count) {
    if (!running() || samples == nullptr || count == 0) {
        return;
    }
    // Bound the queue: spotter input is lossy-tolerant, memory is not.
    // Generous bound: the helper drains on a reader thread, so backlog
    // here only absorbs transcribe stalls without tearing phrases.
    if (state_->write_queue.size() > 512) {
        g_bytes_unref(state_->write_queue.front());
        state_->write_queue.pop_front();
    }
    state_->write_queue.push_back(
        g_bytes_new(samples, count * sizeof(std::int16_t)));
    pump_writes(state_);
}

void WakeSpotter::stop() {
    if (state_ == nullptr) {
        return;
    }
    state_->stopping = true;
    state_->running = false;
    state_->ready = false;
    if (state_->cancellable != nullptr) {
        g_cancellable_cancel(state_->cancellable);
    }
    while (!state_->write_queue.empty()) {
        g_bytes_unref(state_->write_queue.front());
        state_->write_queue.pop_front();
    }
    if (state_->process != nullptr) {
        // H-07: graceful stop first. SIGKILL (the old force_exit path)
        // skips the helper's finally, orphaning the parakeet-server
        // grandchild on every stop. Closing stdin gives the helper EOF:
        // its main loop exits and its finally reaps the server. Escalate
        // SIGTERM (helper turns it into a clean SystemExit) only after a
        // grace window, and force-exit only as the last resort.
        if (state_->output != nullptr) {
            g_output_stream_close(state_->output, nullptr, nullptr);
        }
        struct ExitWait {
            GMainLoop* loop = nullptr;
            bool exited = false;
        };
        ExitWait wait{g_main_loop_new(nullptr, FALSE), false};
        const auto on_wait_done = [](GObject* source, GAsyncResult* result,
                                     gpointer data) {
            auto* ctx = static_cast<ExitWait*>(data);
            GError* error = nullptr;
            (void)g_subprocess_wait_finish(G_SUBPROCESS(source), result, &error);
            if (error != nullptr) {
                g_error_free(error);
            }
            ctx->exited = true;
            g_main_loop_quit(ctx->loop);
        };
        const auto on_timeout = [](gpointer data) {
            g_main_loop_quit(static_cast<GMainLoop*>(data));
            return G_SOURCE_REMOVE;
        };
        g_subprocess_wait_async(state_->process, nullptr, on_wait_done, &wait);
        const auto run_for = [&wait, &on_timeout](guint timeout_ms) {
            const guint source_id = g_timeout_add(timeout_ms, on_timeout, wait.loop);
            g_main_loop_run(wait.loop);
            // If the wait completed first, the timeout is still armed:
            // remove it. If the timeout fired, it self-removed (G_SOURCE_REMOVE).
            if (wait.exited) {
                g_source_remove(source_id);
            }
        };
        run_for(5000); // stdin-close grace: helper exits, reaps its server
        if (!wait.exited) {
            g_subprocess_send_signal(state_->process, SIGTERM);
            run_for(2000);
        }
        if (!wait.exited) {
            g_subprocess_force_exit(state_->process);
            // Exit is now guaranteed; run without a timeout to reap.
            g_main_loop_run(wait.loop);
        }
        g_main_loop_unref(wait.loop);
        g_object_unref(state_->process);
        state_->process = nullptr;
    }
    if (state_->input != nullptr) {
        g_object_unref(state_->input);
        state_->input = nullptr;
    }
    state_->output = nullptr; // owned by the process object
    if (state_->cancellable != nullptr) {
        g_object_unref(state_->cancellable);
        state_->cancellable = nullptr;
    }
    state_->write_in_flight = false;
    state_->stopping = false;
}

bool WakeSpotter::ready() const {
    return state_ != nullptr && state_->ready;
}

bool WakeSpotter::running() const {
    return state_ != nullptr && state_->running;
}

} // namespace realmheart::services::companion
