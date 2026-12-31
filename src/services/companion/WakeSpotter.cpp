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
    // NM-9: bumped at every stop/start boundary; async callbacks from
    // a previous helper generation check it and go inert.
    std::uint64_t generation = 0;
    void* pending_stop = nullptr; // StopJob* (cpp-local), while winding down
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
    std::uint64_t generation = 0;
};

void on_line(GObject* source, GAsyncResult* result, gpointer data) {
    auto* holder = static_cast<LineHolder*>(data);
    std::shared_ptr<WakeSpotter::State> state = holder->state;
    const std::uint64_t generation = holder->generation;
    delete holder;
    if (generation != state->generation || !state->running) {
        return; // stale helper (async stop/restart overlap): inert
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
    auto* holder = new LineHolder{state, state->generation};
    g_data_input_stream_read_line_async(G_DATA_INPUT_STREAM(state->input),
                                        G_PRIORITY_DEFAULT, state->cancellable,
                                        &on_line, holder);
}

struct WriteHolder {
    std::shared_ptr<WakeSpotter::State> state;
    GBytes* bytes = nullptr; // owned until the write completes
    std::uint64_t generation = 0;
};

void pump_writes(const std::shared_ptr<WakeSpotter::State>& state);

void on_written(GObject* source, GAsyncResult* result, gpointer data) {
    auto* holder = static_cast<WriteHolder*>(data);
    std::shared_ptr<WakeSpotter::State> state = holder->state;
    GBytes* bytes = holder->bytes;
    const std::uint64_t generation = holder->generation;
    delete holder;
    if (generation != state->generation) {
        // Stale write from the previous helper: just release the bytes;
        // the new generation owns write_in_flight/pump state.
        if (bytes != nullptr) {
            g_bytes_unref(bytes);
        }
        GError* ignored = nullptr;
        (void)g_output_stream_write_finish(G_OUTPUT_STREAM(source), result, &ignored);
        if (ignored != nullptr) {
            g_error_free(ignored);
        }
        return;
    }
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
    auto* holder = new WriteHolder{state, bytes, state->generation};
    gsize size = 0;
    const gconstpointer data = g_bytes_get_data(bytes, &size);
    g_output_stream_write_async(G_OUTPUT_STREAM(state->output),
                                const_cast<gpointer>(data), size,
                                G_PRIORITY_DEFAULT, state->cancellable, &on_written,
                                holder);
}

// NM-9: shared graceful-stop escalation (stdin close -> 5s SIGTERM ->
// 7s force-exit) driven entirely by main-context callbacks. The job
// owns the old process/input/cancellable refs; state_ fields are
// cleared at begin so a fresh start() can spawn immediately.
struct StopJob {
    std::shared_ptr<WakeSpotter::State> state;
    GSubprocess* process = nullptr;
    GDataInputStream* input = nullptr;
    GCancellable* cancellable = nullptr;
    guint term_source = 0;
    guint kill_source = 0;
    GMainLoop* loop = nullptr; // blocking stop() only
};

void finish_stop_job(StopJob* job) {
    const auto state = job->state;
    if (job->term_source != 0) {
        g_source_remove(job->term_source);
    }
    if (job->kill_source != 0) {
        g_source_remove(job->kill_source);
    }
    if (state->pending_stop == job) {
        state->pending_stop = nullptr;
        if (state->process == nullptr) {
            state->stopping = false;
        }
    }
    if (job->input != nullptr) {
        g_object_unref(job->input);
    }
    if (job->cancellable != nullptr) {
        g_object_unref(job->cancellable);
    }
    if (job->process != nullptr) {
        g_object_unref(job->process);
    }
    if (job->loop != nullptr) {
        g_main_loop_quit(job->loop);
    }
    delete job;
}

void on_stop_wait_done(GObject* source, GAsyncResult* result, gpointer data) {
    auto* job = static_cast<StopJob*>(data);
    GError* error = nullptr;
    (void)g_subprocess_wait_finish(G_SUBPROCESS(source), result, &error);
    if (error != nullptr) {
        g_error_free(error);
    }
    finish_stop_job(job);
}

gboolean escalate_term(gpointer data) {
    auto* job = static_cast<StopJob*>(data);
    job->term_source = 0;
    g_subprocess_send_signal(job->process, SIGTERM);
    return G_SOURCE_REMOVE;
}

gboolean escalate_kill(gpointer data) {
    auto* job = static_cast<StopJob*>(data);
    job->kill_source = 0;
    g_subprocess_force_exit(job->process);
    return G_SOURCE_REMOVE;
}

// Begin (or return the in-flight) graceful stop. H-07 rationale kept:
// closing stdin lets the helper exit + reap its server grandchild;
// SIGTERM (helper turns it into clean SystemExit) only after grace,
// force-exit last. Returns nullptr when nothing is running.
StopJob* begin_stop(const std::shared_ptr<WakeSpotter::State>& state) {
    if (state->pending_stop != nullptr) {
        return static_cast<StopJob*>(state->pending_stop);
    }
    if (state->process == nullptr) {
        return nullptr;
    }
    state->stopping = true;
    state->running = false;
    state->ready = false;
    ++state->generation; // stale line/write callbacks go inert
    if (state->cancellable != nullptr) {
        g_cancellable_cancel(state->cancellable);
    }
    while (!state->write_queue.empty()) {
        g_bytes_unref(state->write_queue.front());
        state->write_queue.pop_front();
    }
    auto* job = new StopJob{state, state->process, state->input,
                            state->cancellable};
    state->pending_stop = job;
    state->process = nullptr;
    state->input = nullptr;
    state->output = nullptr; // owned by the process object; job cleanup unrefs it
    state->cancellable = nullptr;
    state->write_in_flight = false;
    if (GOutputStream* out = g_subprocess_get_stdin_pipe(job->process);
        out != nullptr) {
        g_output_stream_close(out, nullptr, nullptr);
    }
    g_subprocess_wait_async(job->process, nullptr, &on_stop_wait_done, job);
    job->term_source = g_timeout_add(5000, &escalate_term, job);
    job->kill_source = g_timeout_add(7000, &escalate_kill, job);
    return job;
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
                        const std::filesystem::path& kws_model_dir,
                        WakeCallback on_wake, ReadyCallback on_ready, ErrorCallback on_error,
                        const std::filesystem::path& helper_override) {
    stop_async(); // NM-9: never block the caller on the old helper
    ++state_->generation;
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
    const std::string kws_arg = kws_model_dir.string();
    GError* error = nullptr;
    GSubprocess* process = nullptr;
    if (kws_arg.empty()) {
        process = g_subprocess_new(
            static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDIN_PIPE |
                                          G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                          G_SUBPROCESS_FLAGS_STDERR_SILENCE),
            &error, python, helper_arg.c_str(), "--server-bin", server_arg.c_str(),
            "--stt-model", model_arg.c_str(), "--phrase", phrase.c_str(), nullptr);
    } else {
        process = g_subprocess_new(
            static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDIN_PIPE |
                                          G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                          G_SUBPROCESS_FLAGS_STDERR_SILENCE),
            &error, python, helper_arg.c_str(), "--server-bin", server_arg.c_str(),
            "--stt-model", model_arg.c_str(), "--phrase", phrase.c_str(),
            "--kws-model-dir", kws_arg.c_str(), nullptr);
    }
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

void WakeSpotter::stop_async() {
    if (state_ == nullptr) {
        return;
    }
    (void)begin_stop(state_);
}

void WakeSpotter::stop() {
    if (state_ == nullptr) {
        return;
    }
    StopJob* job = begin_stop(state_);
    if (job == nullptr) {
        state_->stopping = false;
        return;
    }
    // Blocking path (destructor/teardown only): pump until the shared
    // async escalation finishes the job (finish_stop_job quits us).
    job->loop = g_main_loop_new(nullptr, FALSE);
    GMainLoop* loop = job->loop;
    g_main_loop_run(loop);
    g_main_loop_unref(loop);
}

bool WakeSpotter::ready() const {
    return state_ != nullptr && state_->ready;
}

bool WakeSpotter::running() const {
    return state_ != nullptr && state_->running;
}

} // namespace realmheart::services::companion
