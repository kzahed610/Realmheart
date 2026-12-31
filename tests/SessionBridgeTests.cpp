#include "services/companion/SessionBridge.hpp"

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace realmheart::services::companion;

int g_checks = 0;

void require(bool condition, const std::string& message) {
    ++g_checks;
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

// --- Test byte stream over a plain fd ---

class FdByteStream final : public ByteStream {
public:
    explicit FdByteStream(int fd) : fd_(fd) {
        // Mirror production: non-blocking fd so poll+deadline governs writes
        // (a blocking send() larger than the socket buffer parks inside send).
        const int flags = ::fcntl(fd_, F_GETFL, 0);
        if (flags >= 0) {
            ::fcntl(fd_, F_SETFL, flags | O_NONBLOCK);
        }
    }
    ~FdByteStream() override { close(); }

    void set_write_timeout_ms(int timeout_ms) override { write_timeout_ms_ = timeout_ms; }

    bool write_all(const std::uint8_t* data, std::size_t len, std::string& error) override {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(write_timeout_ms_);
        std::size_t sent = 0;
        while (sent < len) {
            if (std::chrono::steady_clock::now() >= deadline) {
                error = "write timed out (test transport)";
                return false;
            }
            pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLOUT;
            const int ready = ::poll(&pfd, 1, 100);
            if (ready < 0 && errno != EINTR) {
                error = std::strerror(errno);
                return false;
            }
            if (ready == 0) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    error = "write timed out (test transport)";
                    return false;
                }
                continue;
            }
            const ssize_t n = ::send(fd_, data + sent, len - sent, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                error = std::strerror(errno);
                return false;
            }
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }

    std::optional<std::vector<std::uint8_t>> read_some(int timeout_ms) override {
        pollfd pfd{};
        pfd.fd = fd_;
        pfd.events = POLLIN;
        int ready = 0;
        do {
            ready = ::poll(&pfd, 1, timeout_ms);
        } while (ready < 0 && errno == EINTR);
        if (ready < 0) {
            return std::vector<std::uint8_t>{};
        }
        if (ready == 0) {
            return std::nullopt;
        }
        std::vector<std::uint8_t> buffer(65536);
        const ssize_t n = ::read(fd_, buffer.data(), buffer.size());
        if (n < 0) {
            return std::nullopt;
        }
        buffer.resize(static_cast<std::size_t>(n));
        return buffer;
    }

    void close() override {
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    int fd_ = -1;
    int write_timeout_ms_ = 10000;
};

bool write_all_fd(int fd, const std::string& data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            return false;
        }
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

std::string read_until(int fd, const std::string& marker) {
    std::string buffer;
    char chunk[4096];
    while (buffer.find(marker) == std::string::npos) {
        const ssize_t n = ::read(fd, chunk, sizeof(chunk));
        if (n <= 0) {
            break;
        }
        buffer.append(chunk, static_cast<std::size_t>(n));
    }
    return buffer;
}

std::string header_value(const std::string& headers, const std::string& name) {
    const std::string needle = name + ": ";
    const std::size_t pos = headers.find(needle);
    if (pos == std::string::npos) {
        return "";
    }
    const std::size_t begin = pos + needle.size();
    const std::size_t end = headers.find("\r\n", begin);
    return headers.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
}

struct RecordedRequest {
    std::string method;
    JsonValue params;
};

// Scripted fake gateway on the other end of a socketpair: performs the WS
// handshake for real (accept computed from the client's key), sends
// gateway.ready, then answers RPCs from a small script.
class FakeGateway {
public:
    explicit FakeGateway(int fd) : fd_(fd) {}
    ~FakeGateway() {
        stop_ = true;
        if (thread_.joinable()) {
            thread_.join();
        }
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    void start() { thread_ = std::thread([this]() { run(); }); }

    std::vector<RecordedRequest> requests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return requests_;
    }

    std::optional<RecordedRequest> find(const std::string& method) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& request : requests_) {
            if (request.method == method) {
                return request;
            }
        }
        return std::nullopt;
    }

    // Script knobs (set from the test thread before connect/submit).
    bool send_scripted_reply_on_submit = true;
    bool complete_before_submit_response = false;
    std::string late_completion_admission; // one-shot: stale completion sent before next submit response
    bool resume_omit_fences = false;
    bool omit_admission_on_submit = false;
    bool omit_accept_on_handshake = false;
    bool omit_create_fences = false;
    bool fail_resume = false;
    bool resume_row_ids = false; // M-01: resume rows carry row_id + hidden text
    std::string cancel_status = "started";
    std::string selected_subprotocol = "hermes-gateway-v1";
    int submit_count = 0;

    void inject_event(const std::string& type, const JsonValue& payload) { send_event(type, payload); }

private:
    std::function<void(FakeGateway&)> on_submit; // runs after the submit response is sent

    void send_text(const std::string& payload) {
        const auto frame = encode_ws_frame(true, kWsText, std::string_view(payload), std::nullopt);
        std::string error;
        const std::size_t len = frame.size();
        std::size_t sent = 0;
        while (sent < len) {
            const ssize_t n = ::send(fd_, frame.data() + sent, len - sent, MSG_NOSIGNAL);
            if (n <= 0) {
                return;
            }
            sent += static_cast<std::size_t>(n);
        }
        (void)error;
    }

    void send_event(const std::string& type, const JsonValue& payload) {
        JsonValue::Object params;
        params.emplace_back("type", JsonValue(type));
        params.emplace_back("payload", payload);
        params.emplace_back("session_id", JsonValue("local-fake-session-1"));
        params.emplace_back("seq", JsonValue(1));
        JsonValue::Object root;
        root.emplace_back("jsonrpc", JsonValue("2.0"));
        root.emplace_back("method", JsonValue("event"));
        root.emplace_back("params", JsonValue(std::move(params)));
        send_text(JsonValue(std::move(root)).dump());
    }

private:
    static JsonValue object_of(std::initializer_list<std::pair<std::string, JsonValue>> items) {
        JsonValue::Object object;
        for (auto& item : items) {
            object.push_back(std::move(item));
        }
        return JsonValue(std::move(object));
    }

    void respond(long long id, JsonValue result) {
        JsonValue::Object root;
        root.emplace_back("jsonrpc", JsonValue("2.0"));
        root.emplace_back("id", JsonValue(id));
        root.emplace_back("result", std::move(result));
        send_text(JsonValue(std::move(root)).dump());
    }

    void respond_error(long long id, long long code, const std::string& message) {
        JsonValue::Object root;
        root.emplace_back("jsonrpc", JsonValue("2.0"));
        root.emplace_back("id", JsonValue(id));
        root.emplace_back("error",
                          object_of({{"code", JsonValue(code)}, {"message", JsonValue(message)}}));
        send_text(JsonValue(std::move(root)).dump());
    }

    void run() {
        const std::string request = read_until(fd_, "\r\n\r\n");
        const std::string key = header_value(request, "Sec-WebSocket-Key");
        const std::string accept = websocket_accept_key(key);
        const std::string accept_line = omit_accept_on_handshake
                                            ? std::string()
                                            : "Sec-WebSocket-Accept: " + accept + "\r\n";
        const std::string response =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n" +
            accept_line + "Sec-WebSocket-Protocol: " + selected_subprotocol + "\r\n\r\n";
        if (!write_all_fd(fd_, response)) {
            return;
        }
        send_event("gateway.ready",
                   object_of({{"skin", JsonValue(JsonValue::Object{})},
                              {"change_events", JsonValue(true)},
                              {"heartbeat", JsonValue(true)},
                              {"replay_epoch", JsonValue("test-epoch")}}));

        WsDecoder decoder(true); // client frames arrive masked
        while (!stop_) {
            pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLIN;
            const int ready = ::poll(&pfd, 1, 100);
            if (ready <= 0) {
                continue;
            }
            char chunk[65536];
            const ssize_t n = ::read(fd_, chunk, sizeof(chunk));
            if (n <= 0) {
                return;
            }
            decoder.feed(reinterpret_cast<const std::uint8_t*>(chunk), static_cast<std::size_t>(n));
            while (auto frame = decoder.next_frame()) {
                if (frame->opcode == kWsPing) {
                    const auto pong = encode_ws_frame(true, kWsPong, frame->payload.data(),
                                                      frame->payload.size(), std::nullopt);
                    write_all_fd(fd_, std::string(pong.begin(), pong.end()));
                    continue;
                }
                if (frame->opcode != kWsText) {
                    continue;
                }
                const std::string text(frame->payload.begin(), frame->payload.end());
                const auto parsed = parse_rpc_message(text);
                if (!parsed.has_value() || parsed->is_response) {
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    requests_.push_back(RecordedRequest{parsed->method, parsed->params});
                }
                handle(parsed->method, parsed->id, parsed->params);
            }
        }
    }

    void handle(const std::string& method, long long id, const JsonValue& params) {
        (void)params;
        if (method == "ping") {
            respond(id, object_of({{"pong", JsonValue(true)}}));
        } else if (method == "session.create") {
            if (omit_create_fences) {
                respond(id, object_of({{"session_id", JsonValue("local-fake-session-1")}}));
            } else {
                respond(id, object_of({{"session_id", JsonValue("local-fake-session-1")},
                                       {"revision", JsonValue(0)},
                                       {"execution_generation", JsonValue(0)}}));
            }
        } else if (method == "prompt.submit") {
            ++submit_count;
            const std::string admission = "adm-" + std::to_string(submit_count);
            if (!late_completion_admission.empty()) {
                send_event("message.complete",
                           object_of({{"text", JsonValue("late")},
                                      {"status", JsonValue("complete")},
                                      {"admission_id", JsonValue(late_completion_admission)}}));
                late_completion_admission.clear();
            }
            if (complete_before_submit_response && !omit_admission_on_submit) {
                send_event("message.complete",
                           object_of({{"text", JsonValue("early-done")},
                                      {"status", JsonValue("complete")},
                                      {"admission_id", JsonValue(admission)}}));
            }
            if (omit_admission_on_submit) {
                respond(id, object_of({{"status", JsonValue("started")}}));
            } else {
                respond(id, object_of({{"admission_id", JsonValue(admission)},
                                       {"status", JsonValue("started")}}));
            }
            if (on_submit) {
                on_submit(*this);
            } else if (send_scripted_reply_on_submit) {
                send_event("message.delta", object_of({{"text", JsonValue("Hel")}}));
                send_event("message.delta", object_of({{"text", JsonValue("lo")}}));
                send_event("message.complete",
                           object_of({{"text", JsonValue("Hello")},
                                      {"status", JsonValue("complete")},
                                      {"admission_id", JsonValue(admission)}}));
            }
        } else if (method == "prompt.cancel") {
            respond(id, object_of({{"status", JsonValue(cancel_status)}}));
        } else if (method == "session.resume") {
            if (fail_resume) {
                respond_error(id, 4001, "resume refused (test)");
                return;
            }
            if (resume_omit_fences) {
                respond(id, object_of({{"session_id", JsonValue("local-fake-session-1")},
                                       {"running", JsonValue(false)}}));
                return;
            }
            if (resume_row_ids) {
                // M-01 rewind fixture: display rows with durable ids,
                // including the hidden turn row rewind must resolve.
                respond(id, object_of({{"session_id", JsonValue("local-fake-session-1")},
                                       {"revision", JsonValue(9)},
                                       {"execution_generation", JsonValue(4)},
                                       {"running", JsonValue(false)},
                                       {"messages", JsonValue(JsonValue::Array{
                                           object_of({{"role", JsonValue("user")},
                                                      {"text", JsonValue("earlier q")},
                                                      {"row_id", JsonValue(40)}}),
                                           object_of({{"role", JsonValue("user")},
                                                      {"text", JsonValue("hidden turn text")},
                                                      {"row_id", JsonValue(42)}}),
                                           object_of({{"role", JsonValue("assistant")},
                                                      {"text", JsonValue("partial reply")},
                                                      {"row_id", JsonValue(43)}})})}}));
                return;
            }
            respond(id, object_of({{"session_id", JsonValue("local-fake-session-1")},
                                   {"revision", JsonValue(7)},
                                   {"execution_generation", JsonValue(3)},
                                   {"running", JsonValue(false)},
                                   {"message_count", JsonValue(4)},
                                   {"messages", JsonValue(JsonValue::Array{
                                       object_of({{"role", JsonValue("user")},
                                                  {"text", JsonValue("earlier q")}}),
                                       object_of({{"role", JsonValue("assistant")},
                                                  {"text", JsonValue("earlier a")}}),
                                       object_of({{"role", JsonValue("tool")},
                                                  {"text", JsonValue("skip me")}}),
                                       object_of({{"role", JsonValue("assistant")},
                                                  {"content", JsonValue("content-shaped reply")}})})}}));
        } else if (method == "session.mutate") {
            respond(id, object_of({{"deleted_ids", JsonValue(JsonValue::Array{JsonValue("local-fake-session-1")})},
                                   {"operation", JsonValue("delete")}}));
        } else if (method == "approval.respond") {
            respond(id, object_of({{"status", JsonValue("resolved")},
                                   {"prompt_id", params.find("prompt_id") != nullptr
                                                     ? *params.find("prompt_id")
                                                     : JsonValue("")}}));
        } else if (method == "session.stats") {
            respond(id, object_of({{"compression_count", JsonValue(2)}, {"api_calls", JsonValue(5)}}));
        } else if (method == "image.attach_bytes") {
            respond(id, object_of({{"path", JsonValue("/fake/cache/images/upload.png")},
                                   {"mime", JsonValue("image/png")},
                                   {"attached", JsonValue(true)}}));
        } else {
            respond_error(id, 4001, "unknown_method");
        }
    }

    int fd_ = -1;
    std::atomic<bool> stop_ = false;
    std::thread thread_;
    std::mutex mutex_;
    std::vector<RecordedRequest> requests_;
};

struct Rig {
    int bridge_fd = -1;
    int server_fd = -1;
    std::string pin_path_;
    FakeGateway* gateway = nullptr;
    std::vector<BridgeEvent> events;
    SessionBridge bridge;

    Rig()
        : bridge(make_config(), [this](const BridgeEvent& event) { events.push_back(event); }) {
        int fds[2];
        require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair created");
        bridge_fd = fds[0];
        server_fd = fds[1];
        gateway = new FakeGateway(server_fd);
        server_fd = -1; // owned by the gateway now
        gateway->start();
    }

    ~Rig() {
        delete gateway;
        if (bridge_fd >= 0) {
            ::close(bridge_fd);
        }
        if (!pin_path_.empty()) {
            ::unlink(pin_path_.c_str());
            ::unlink((pin_path_ + ".tmp").c_str());
        }
    }

    BridgeConfig make_config() {
        BridgeConfig config;
        config.ws_url_override = "ws://127.0.0.1:9/api/ws";
        config.subprotocols_override = {"hermes-gateway-v1", "hermes-gateway-ticket.TEST"};
        config.rpc_timeout_ms = 5000;
        // Per-rig pin file so bind tests never touch the real state dir.
        pin_path_ = "/tmp/realmheart-session-pin-test-" +
                    std::to_string(static_cast<long long>(::getpid())) + "-" +
                    std::to_string(reinterpret_cast<std::uintptr_t>(this)) + ".json";
        config.pin_path = pin_path_;
        config.transport_factory = [this](const std::string&, int, std::string&) {
            const int fd = bridge_fd;
            bridge_fd = -1;
            return std::unique_ptr<ByteStream>(new FdByteStream(fd));
        };
        return config;
    }

    bool pump_until_completed(int max_pumps = 200) {
        for (int i = 0; i < max_pumps; ++i) {
            bridge.pump(50);
            for (const auto& event : events) {
                if (event.kind == BridgeEvent::Kind::ReplyCompleted) {
                    return true;
                }
            }
        }
        return false;
    }
};

void test_pinned_resume_skips_create() {
    Rig rig;
    // Pre-seed the pin the way a previous widget run would have.
    {
        std::ofstream out(rig.pin_path_);
        out << "{\"session_id\":\"stored-home-1\",\"live_session_id\":\"old-live\","
               "\"title\":\"HOME\",\"profile\":\"\"}\n";
    }
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind via pin resume: " + error);
    require(rig.bridge.session_id() == "local-fake-session-1", "resumed live id bound");
    require(rig.bridge.session_revision() == 7, "resume fences adopted");
    require(rig.gateway->find("session.resume").has_value(), "session.resume called");
    require(!rig.gateway->find("session.create").has_value(), "no fresh session created");
    // Pin rewritten with the new live id.
    std::ifstream in(rig.pin_path_);
    const std::string text{std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>()};
    require(text.find("local-fake-session-1") != std::string::npos, "pin updated with live id");
    const auto seeded = rig.bridge.take_seeded_transcript();
    require(seeded.size() == 3, "seed keeps user+assistant rows only");
    require(seeded[0].first == "earlier q" && seeded[0].second, "seed user row first");
    require(seeded[1].first == "earlier a" && !seeded[1].second, "seed assistant row second");
    require(seeded[2].first == "content-shaped reply" && !seeded[2].second,
            "seed reads content-shaped rows");
    require(rig.bridge.take_seeded_transcript().empty(), "seed drains once");
    require(rig.bridge.seeded_last_assistant_text() == "content-shaped reply",
            "seeded baseline tracks latest assistant text");
    require(rig.bridge.seeded_last_assistant_row_id() == 0,
            "seeded baseline row id absent on legacy rows");
}

void test_connect_and_bind() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect against fake gateway: " + error);
    require(rig.bridge.connected(), "bridge reports connected after ready frame");
    require(rig.bridge.bind_session(error), "bind pinned session: " + error);
    require(rig.bridge.session_id() == "local-fake-session-1", "session id stored");
    const auto create = rig.gateway->find("session.create");
    require(create.has_value(), "session.create recorded");
    require(create.has_value() && create->params.find("hidden") == nullptr,
            "session created visible (no hidden param)");
    require(create.has_value() && create->params.find("title") != nullptr &&
                create->params.find("title")->as_string() == "HOME",
            "session titled HOME");
}

void test_bind_new_session_numbering() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind HOME: " + error);
    require(rig.bridge.bind_new_session(error), "bind HOME-1: " + error);
    require(rig.bridge.bind_new_session(error), "bind HOME-2: " + error);
    // Collect create titles in order.
    std::vector<std::string> titles;
    for (const auto& req : rig.gateway->requests()) {
        if (req.method == "session.create") {
            titles.push_back(req.params.find("title")->as_string());
        }
    }
    require(titles.size() == 3, "three creates recorded");
    require(titles[0] == "HOME" && titles[1] == "HOME-1" && titles[2] == "HOME-2",
            "numbered HOME titles in order");
    // Pin persists the counter so restarts continue the sequence.
    std::ifstream in(rig.pin_path_);
    const std::string text{std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>()};
    require(text.find("\"counter\":2") != std::string::npos ||
                text.find("\"counter\": 2") != std::string::npos,
            "pin counter persisted at 2");
    require(rig.bridge.is_pinned_session(rig.bridge.session_id()),
            "bound session recognised as pinned");
    // M-03: pin file is owner-only (0600) after save.
    struct stat pin_st {};
    require(::stat(rig.pin_path_.c_str(), &pin_st) == 0, "pin file exists");
    require((pin_st.st_mode & 0777) == 0600, "pin file mode is 0600");
}

void test_submit_stream_and_complete() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind: " + error);

    const auto outcome = rig.bridge.submit_prompt("turn-1", "hello", "", false, {});
    require(outcome.ok, "submit accepted: " + outcome.error);
    require(outcome.admission_id == "adm-1", "admission id captured from receipt");

    require(rig.pump_until_completed(), "delta/complete events pumped");
    require(rig.events.size() == 3, "two deltas and one completion");
    require(rig.events[0].kind == BridgeEvent::Kind::ReplyDelta && rig.events[0].text == "Hel",
            "first delta mapped");
    require(rig.events[1].text == "lo", "second delta mapped");
    const BridgeEvent& done = rig.events[2];
    require(done.kind == BridgeEvent::Kind::ReplyCompleted && done.text == "Hello",
            "completion text mapped");
    require(done.status == "complete", "completion status mapped");
    require(done.core_token == "turn-1", "completion carries the core turn token");

    const auto submit = rig.gateway->find("prompt.submit");
    require(submit.has_value() && submit->params.find("submission_id") != nullptr &&
                submit->params.find("submission_id")->as_string().starts_with("turn-1#") &&
                submit->params.find("submission_id")->as_string().size() > 8,
            "core token sent as submission_id with per-instance suffix");
    require(submit.has_value() && submit->params.find("session_id") != nullptr &&
                submit->params.find("session_id")->as_string() == "local-fake-session-1",
            "submit targets the bound session");
}

void test_hidden_submit_shape() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind: " + error);
    const auto outcome =
        rig.bridge.submit_prompt("turn-9", "visible text", "hidden instructions", true, {});
    require(outcome.ok, "hidden submit accepted: " + outcome.error);
    const auto submit = rig.gateway->find("prompt.submit");
    require(submit.has_value() && submit->params.find("display_kind") != nullptr &&
                submit->params.find("display_kind")->as_string() == "hidden",
            "hidden display kind sent");
    require(submit.has_value() && submit->params.find("api_text") != nullptr &&
                submit->params.find("api_text")->as_string() == "hidden instructions",
            "api_text sent separately from text");
}

void test_cancel_and_stats_and_attach() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind: " + error);

    const auto outcome = rig.bridge.submit_prompt("turn-1", "hello", "", false, {});
    require(outcome.ok, "submit accepted");
    require(rig.bridge.cancel_prompt(outcome.admission_id, error), "cancel accepted: " + error);
    const auto cancel = rig.gateway->find("prompt.cancel");
    require(cancel.has_value() && cancel->params.find("admission_id") != nullptr &&
                cancel->params.find("admission_id")->as_string() == "adm-1",
            "cancel targets the admission");

    const auto path_mime = rig.bridge.attach_image_bytes("aGVsbG8=", "png", error);
    require(path_mime.first == "/fake/cache/images/upload.png" && path_mime.second == "image/png",
            "attach_bytes returns staged path/mime: " + error);

    const auto count = rig.bridge.session_compression_count(error);
    require(count.has_value() && *count == 2, "compression_count read from session.stats");

    require(rig.bridge.delete_session(error), "delete_session accepted: " + error);
    require(rig.bridge.session_id().empty(), "session cleared after delete");
    const auto mutate = rig.gateway->find("session.mutate");
    require(mutate.has_value() && mutate->params.find("operation") != nullptr &&
                mutate->params.find("operation")->as_string() == "delete",
            "delete sends session.mutate delete");
    require(mutate.has_value() && mutate->params.find("expected_revision") != nullptr &&
                mutate->params.find("expected_revision")->as_int() == 7,
            "delete refreshes stale bind-time fences via resume (7, not bind-time 0)");
}

void test_submit_before_bind_fails_cleanly() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    const auto outcome = rig.bridge.submit_prompt("turn-1", "hello", "", false, {});
    require(!outcome.ok && !outcome.error.empty(), "submit without bound session refused locally");
}

void test_connect_failure_is_honest() {
    BridgeConfig config;
    config.ws_url_override = "ws://127.0.0.1:9/api/ws";
    config.subprotocols_override = {"hermes-gateway-v1"};
    config.transport_factory = [](const std::string&, int, std::string& error) {
        error = "dial refused (test)";
        return std::unique_ptr<ByteStream>(nullptr);
    };
    SessionBridge bridge(std::move(config), [](const BridgeEvent&) {});
    std::string error;
    require(!bridge.connect(error), "connect fails when transport factory fails");
    require(!error.empty(), "connect failure carries a reason");
    require(!bridge.connected(), "bridge not connected after failure");
}

void test_submit_guards_and_cancel_retention() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind: " + error);
    rig.gateway->send_scripted_reply_on_submit = false;

    const auto empty_token = rig.bridge.submit_prompt("", "hi", "", false, {});
    require(!empty_token.ok, "empty core token refused");

    const auto first = rig.bridge.submit_prompt("turn-1", "hi", "", false, {});
    require(first.ok, "first submit accepted: " + first.error);

    const auto second = rig.bridge.submit_prompt("turn-2", "again", "", false, {});
    require(!second.ok, "submit while outstanding refused");

    require(rig.bridge.cancel_prompt(first.admission_id, error), "cancel accepted: " + error);
    const auto third = rig.bridge.submit_prompt("turn-2", "again", "", false, {});
    require(!third.ok, "cancel ack (started) retains outstanding until terminal complete");

    JsonValue::Object payload;
    payload.emplace_back("text", JsonValue("partial"));
    payload.emplace_back("status", JsonValue("interrupted"));
    rig.gateway->inject_event("message.complete", JsonValue(std::move(payload)));
    require(rig.pump_until_completed(), "interrupted completion delivered after cancel");
    const BridgeEvent& done = rig.events.back();
    require(done.core_token == "turn-1" && done.status == "interrupted",
            "terminal complete carries the cancelled turn token");

    const auto fourth = rig.bridge.submit_prompt("turn-2", "again", "", false, {});
    require(fourth.ok, "submit allowed once terminal complete lands: " + fourth.error);
}

void test_missing_admission_fails_submit() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind: " + error);
    rig.gateway->omit_admission_on_submit = true;
    rig.gateway->send_scripted_reply_on_submit = false;
    const auto outcome = rig.bridge.submit_prompt("turn-1", "hi", "", false, {});
    require(!outcome.ok, "submit without admission_id fails");
    rig.gateway->omit_admission_on_submit = false;
    const auto retry = rig.bridge.submit_prompt("turn-1", "hi", "", false, {});
    require(retry.ok, "outstanding cleared after admission-less submit: " + retry.error);
}

void test_callback_reentrancy() {
    int fds[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair created");
    FakeGateway gateway(fds[1]);
    gateway.start();

    BridgeConfig config;
    config.ws_url_override = "ws://127.0.0.1:9/api/ws";
    config.subprotocols_override = {"hermes-gateway-v1", "hermes-gateway-ticket.TEST"};
    config.rpc_timeout_ms = 5000;
    const int client_fd = fds[0];
    config.transport_factory = [client_fd](const std::string&, int, std::string&) {
        return std::unique_ptr<ByteStream>(new FdByteStream(client_fd));
    };

    std::vector<BridgeEvent> events;
    bool submitted_second = false;
    SessionBridge::SubmitOutcome second;
    std::unique_ptr<SessionBridge> bridge;
    bridge = std::make_unique<SessionBridge>(config, [&](const BridgeEvent& event) {
        events.push_back(event);
        if (event.kind == BridgeEvent::Kind::ReplyCompleted && event.core_token == "turn-1" &&
            !submitted_second) {
            submitted_second = true;
            second = bridge->submit_prompt("turn-2", "again", "", false, {});
        }
    });

    std::string error;
    require(bridge->connect(error), "connect: " + error);
    require(bridge->bind_session(error), "bind: " + error);
    const auto first = bridge->submit_prompt("turn-1", "hello", "", false, {});
    require(first.ok, "first submit accepted: " + first.error);
    for (int i = 0; i < 200; ++i) {
        bridge->pump(50);
        bool saw_second = false;
        for (const auto& event : events) {
            if (event.kind == BridgeEvent::Kind::ReplyCompleted && event.core_token == "turn-2") {
                saw_second = true;
            }
        }
        if (saw_second) {
            break;
        }
    }
    require(submitted_second, "callback submitted the follow-up turn");
    require(second.ok && second.admission_id == "adm-2",
            "reentrant submit succeeds with its own admission: " + second.error);
    bool saw_turn2_complete = false;
    for (const auto& event : events) {
        if (event.kind == BridgeEvent::Kind::ReplyCompleted && event.core_token == "turn-2") {
            saw_turn2_complete = true;
        }
    }
    require(saw_turn2_complete, "follow-up completion delivered with its token");
}

void test_handshake_strictness_and_loopback() {
    {
        Rig rig;
        rig.gateway->omit_accept_on_handshake = true;
        std::string error;
        require(!rig.bridge.connect(error), "missing Sec-WebSocket-Accept refused");
    }
    {
        Rig rig;
        rig.gateway->selected_subprotocol = "bogus-proto";
        std::string error;
        require(!rig.bridge.connect(error), "unoffered subprotocol refused");
    }
    {
        int factory_calls = 0;
        BridgeConfig config;
        config.ws_url_override = "ws://203.0.113.1:9/api/ws";
        config.subprotocols_override = {"hermes-gateway-v1"};
        config.transport_factory = [&factory_calls](const std::string&, int, std::string& error) {
            ++factory_calls;
            error = "must not dial";
            return std::unique_ptr<ByteStream>(nullptr);
        };
        SessionBridge bridge(std::move(config), [](const BridgeEvent&) {});
        std::string error;
        require(!bridge.connect(error), "non-loopback plaintext ws refused");
        require(factory_calls == 0, "transport never dialled for non-loopback ws");
        require(error.find("loopback") != std::string::npos, "loopback refusal explains itself");
    }
}

void test_bind_requires_fences_and_delete_resume_abort() {
    {
        Rig rig;
        std::string error;
        require(rig.bridge.connect(error), "connect: " + error);
        rig.gateway->omit_create_fences = true;
        require(!rig.bridge.bind_session(error), "bind without fences refused");
        require(rig.bridge.session_id().empty(), "no session stored without fences");
    }
    {
        Rig rig;
        std::string error;
        require(rig.bridge.connect(error), "connect: " + error);
        require(rig.bridge.bind_session(error), "bind: " + error);
        rig.gateway->fail_resume = true;
        require(!rig.bridge.delete_session(error), "delete aborts when fence refresh fails");
        require(!rig.gateway->find("session.mutate").has_value(),
                "no mutate sent after failed fence refresh");
        require(!rig.bridge.session_id().empty(), "session retained after aborted delete");
    }
}

std::string write_fake_hermes_script(const std::string& body) {
    static int counter = 0;
    const auto path = std::filesystem::temp_directory_path() /
                      ("companion-fake-hermes-" + std::to_string(::getpid()) + "-" +
                       std::to_string(++counter) + ".sh");
    std::ofstream out(path);
    out << body;
    out.close();
    std::filesystem::permissions(path,
                                 std::filesystem::perms::owner_all | std::filesystem::perms::group_read |
                                     std::filesystem::perms::others_read);
    return path.string();
}

void test_attach_subprocess_paths() {
    // Success: attach JSON parsed, dial is the only failure (the CRITICAL
    // regression was attach itself timing out via the wrong context).
    {
        const std::string script = write_fake_hermes_script(
            "#!/bin/sh\n"
            "printf '%s' '{\"state\":\"ready\",\"url\":\"ws://127.0.0.1:9/api/ws\","
            "\"protocols\":[\"hermes-gateway-v1\",\"hermes-gateway-ticket.X\"]}'\n");
        BridgeConfig config;
        config.hermes_binary = script;
        config.attach_timeout_ms = 4000;
        config.transport_factory = [](const std::string&, int, std::string& error) {
            error = "dial refused (test)";
            return std::unique_ptr<ByteStream>(nullptr);
        };
        SessionBridge bridge(std::move(config), [](const BridgeEvent&) {});
        std::string error;
        const auto started = std::chrono::steady_clock::now();
        require(!bridge.connect(error), "connect fails at dial with refusing factory");
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - started)
                                    .count();
        require(error.find("dial refused") != std::string::npos,
                "attach succeeded (dial is the failure): " + error);
        require(elapsed_ms < 3000, "attach did not burn its timeout on the success path");
        std::filesystem::remove(script);
    }
    // Hung attach: bounded by attach_timeout_ms, clean timeout error.
    {
        const std::string script = write_fake_hermes_script("#!/bin/sh\nsleep 30\n");
        BridgeConfig config;
        config.hermes_binary = script;
        config.attach_timeout_ms = 400;
        config.transport_factory = [](const std::string&, int, std::string& error) {
            error = "dial refused (test)";
            return std::unique_ptr<ByteStream>(nullptr);
        };
        SessionBridge bridge(std::move(config), [](const BridgeEvent&) {});
        std::string error;
        const auto started = std::chrono::steady_clock::now();
        require(!bridge.connect(error), "hung attach fails connect");
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - started)
                                    .count();
        require(error.find("timed out") != std::string::npos, "hung attach reports timeout: " + error);
        require(elapsed_ms < 6000, "hung attach bounded well under the sleep duration");
        std::filesystem::remove(script);
    }
}

void test_cancel_terminal_synthesis() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind: " + error);
    rig.gateway->send_scripted_reply_on_submit = false;
    rig.gateway->cancel_status = "terminal";
    const auto first = rig.bridge.submit_prompt("turn-1", "hi", "", false, {});
    require(first.ok, "submit accepted: " + first.error);
    require(rig.bridge.cancel_prompt(first.admission_id, error), "cancel accepted: " + error);
    bool synthesized = false;
    for (const auto& event : rig.events) {
        if (event.kind == BridgeEvent::Kind::ReplyCompleted && event.core_token == "turn-1" &&
            event.status == "interrupted") {
            synthesized = true;
        }
    }
    require(synthesized, "terminal cancel receipt synthesizes interrupted completion");
    const auto second = rig.bridge.submit_prompt("turn-2", "again", "", false, {});
    require(second.ok, "outstanding cleared by synthesis: " + second.error);
}

void test_admission_correlation_drops_stale() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind: " + error);
    rig.gateway->send_scripted_reply_on_submit = false;
    const auto first = rig.bridge.submit_prompt("turn-1", "hi", "", false, {});
    require(first.ok, "submit accepted: " + first.error);

    JsonValue::Object stale;
    stale.emplace_back("text", JsonValue("stale"));
    stale.emplace_back("status", JsonValue("complete"));
    stale.emplace_back("admission_id", JsonValue("adm-999"));
    rig.gateway->inject_event("message.complete", JsonValue(std::move(stale)));
    for (int i = 0; i < 20; ++i) {
        rig.bridge.pump(50);
    }
    require(rig.events.empty(), "stale-admission completion dropped without clearing the live turn");

    JsonValue::Object real;
    real.emplace_back("text", JsonValue("real"));
    real.emplace_back("status", JsonValue("complete"));
    real.emplace_back("admission_id", JsonValue(first.admission_id));
    rig.gateway->inject_event("message.complete", JsonValue(std::move(real)));
    require(rig.pump_until_completed(), "matching-admission completion delivered");
    require(rig.events.back().core_token == "turn-1" && rig.events.back().text == "real",
            "live turn completion intact after stale drop");
}

void test_complete_before_submit_response() {
    int fds[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair created");
    FakeGateway gateway(fds[1]);
    gateway.complete_before_submit_response = true;
    gateway.send_scripted_reply_on_submit = false;
    gateway.start();

    BridgeConfig config;
    config.ws_url_override = "ws://127.0.0.1:9/api/ws";
    config.subprotocols_override = {"hermes-gateway-v1", "hermes-gateway-ticket.TEST"};
    config.rpc_timeout_ms = 5000;
    const int client_fd = fds[0];
    config.transport_factory = [client_fd](const std::string&, int, std::string&) {
        return std::unique_ptr<ByteStream>(new FdByteStream(client_fd));
    };

    std::vector<BridgeEvent> events;
    bool submitted_second = false;
    SessionBridge::SubmitOutcome second;
    std::unique_ptr<SessionBridge> bridge;
    bridge = std::make_unique<SessionBridge>(config, [&](const BridgeEvent& event) {
        events.push_back(event);
        if (event.kind == BridgeEvent::Kind::ReplyCompleted && event.core_token == "turn-1" &&
            !submitted_second) {
            submitted_second = true;
            second = bridge->submit_prompt("turn-2", "again", "", false, {});
        }
    });

    std::string error;
    require(bridge->connect(error), "connect: " + error);
    require(bridge->bind_session(error), "bind: " + error);
    const auto first = bridge->submit_prompt("turn-1", "hello", "", false, {});
    require(first.ok, "first submit accepted: " + first.error);
    for (int i = 0; i < 200; ++i) {
        bridge->pump(50);
        bool saw_second = false;
        for (const auto& event : events) {
            if (event.kind == BridgeEvent::Kind::ReplyCompleted && event.core_token == "turn-2") {
                saw_second = true;
            }
        }
        if (saw_second) {
            break;
        }
    }
    require(submitted_second, "callback submitted turn-2 after early completion");
    require(second.settled_during_submit, "turn-2 also settled during its submit RPC");
    require(second.ok && second.admission_id == "adm-2",
            "turn-2 admission binding survives complete-before-response: " + second.error);
    bool saw_turn2 = false;
    for (const auto& event : events) {
        if (event.kind == BridgeEvent::Kind::ReplyCompleted && event.core_token == "turn-2") {
            saw_turn2 = true;
        }
    }
    require(saw_turn2, "turn-2 early completion delivered with its token");
}

void test_loopback_strictness() {
    const auto refused_without_dial = [](const std::string& url) {
        int factory_calls = 0;
        BridgeConfig config;
        config.ws_url_override = url;
        config.subprotocols_override = {"hermes-gateway-v1"};
        config.transport_factory = [&factory_calls](const std::string&, int, std::string& error) {
            ++factory_calls;
            error = "dial refused (test)";
            return std::unique_ptr<ByteStream>(nullptr);
        };
        SessionBridge bridge(std::move(config), [](const BridgeEvent&) {});
        std::string error;
        const bool connected = bridge.connect(error);
        return !connected && factory_calls == 0;
    };
    require(refused_without_dial("ws://localhost:9/api/ws"), "DNS name localhost refused for plaintext");
    require(refused_without_dial("ws://127.evil.example:9/api/ws"), "127.-prefixed DNS name refused");
    require(refused_without_dial("ws://127.999.1.1:9/api/ws"), "invalid quad refused");
    {
        int factory_calls = 0;
        BridgeConfig config;
        config.ws_url_override = "ws://127.0.0.1:9/api/ws";
        config.subprotocols_override = {"hermes-gateway-v1"};
        config.transport_factory = [&factory_calls](const std::string&, int, std::string& error) {
            ++factory_calls;
            error = "dial refused (test)";
            return std::unique_ptr<ByteStream>(nullptr);
        };
        SessionBridge bridge(std::move(config), [](const BridgeEvent&) {});
        std::string error;
        require(!bridge.connect(error), "strict loopback quad reaches the dial");
        require(factory_calls == 1, "transport factory invoked for strict loopback quad");
    }
}

void test_delete_guards() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind: " + error);
    rig.gateway->send_scripted_reply_on_submit = false;
    const auto first = rig.bridge.submit_prompt("turn-1", "hi", "", false, {});
    require(first.ok, "submit accepted: " + first.error);
    require(!rig.bridge.delete_session(error), "delete refused while a turn is outstanding");
    require(!rig.gateway->find("session.mutate").has_value(), "no mutate sent for refused delete");

    JsonValue::Object payload;
    payload.emplace_back("text", JsonValue("done"));
    payload.emplace_back("status", JsonValue("complete"));
    payload.emplace_back("admission_id", JsonValue(first.admission_id));
    rig.gateway->inject_event("message.complete", JsonValue(std::move(payload)));
    require(rig.pump_until_completed(), "turn settles");

    rig.gateway->resume_omit_fences = true;
    require(!rig.bridge.delete_session(error), "delete aborts when resume omits fences");
    require(!rig.gateway->find("session.mutate").has_value(),
            "no mutate sent after fence-less resume");
}

void test_rewind_turn() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind: " + error);

    // No row_id-bearing match yet (default resume shape): refuse honestly,
    // and crucially send NO mutate.
    require(!rig.bridge.rewind_turn("hidden turn text", error),
            "rewind refuses when target is not resolvable");
    require(error.find("not resolvable") != std::string::npos,
            "rewind refusal is honest: " + error);
    require(!rig.gateway->find("session.mutate").has_value(),
            "no mutate sent for unresolvable rewind");

    // With row_id-bearing history: exact-text match resolves to row 42.
    rig.gateway->resume_row_ids = true;
    require(rig.bridge.rewind_turn("hidden turn text", error),
            "rewind accepted: " + error);
    const auto mutate = rig.gateway->find("session.mutate");
    require(mutate.has_value() && mutate->params.find("operation") != nullptr &&
                mutate->params.find("operation")->as_string() == "rewind",
            "rewind sends session.mutate rewind");
    const JsonValue* payload = mutate.has_value() ? mutate->params.find("payload") : nullptr;
    require(payload != nullptr && payload->find("target_message_id") != nullptr &&
                payload->find("target_message_id")->as_int() == 42,
            "rewind targets the matched hidden row (42)");
    require(mutate.has_value() && mutate->params.find("expected_revision") != nullptr &&
                mutate->params.find("expected_revision")->as_int() == 9,
            "rewind fences refreshed via resume (9)");

    // Exact-row path (M-01 deep integration): no text search — the row
    // id from the turn receipt is the target, fences still refreshed.
    require(rig.bridge.rewind_turn_row(4242, error),
            "row rewind accepted: " + error);
    long long last_target = 0;
    for (const auto& req : rig.gateway->requests()) {
        if (req.method == "session.mutate") {
            if (const JsonValue* pl = req.params.find("payload");
                pl != nullptr && pl->find("target_message_id") != nullptr) {
                last_target = pl->find("target_message_id")->as_int(0);
            }
        }
    }
    require(last_target == 4242, "row rewind targets the exact receipt row (4242)");
    require(!rig.bridge.rewind_turn_row(0, error), "row rewind refuses row 0");
}

void test_slow_drip_write_deadline() {
    int fds[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair created");
    FdByteStream stream(fds[0]);
    stream.set_write_timeout_ms(400);
    const std::vector<std::uint8_t> payload(2 * 1024 * 1024, 0x61);
    std::string error;
    const auto started = std::chrono::steady_clock::now();
    const bool wrote = stream.write_all(payload.data(), payload.size(), error);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
    require(!wrote, "write to a non-reading peer fails at the deadline");
    require(error.find("timed out") != std::string::npos, "slow-drip write reports timeout: " + error);
    require(elapsed_ms < 5000, "slow-drip write bounded by the deadline budget");
    ::close(fds[0]);
    ::close(fds[1]);
}

void test_admission_tombstone_window() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind: " + error);
    rig.gateway->send_scripted_reply_on_submit = false;
    rig.gateway->cancel_status = "terminal";
    const auto first = rig.bridge.submit_prompt("turn-1", "hi", "", false, {});
    require(first.ok, "first submit accepted: " + first.error);
    require(rig.bridge.cancel_prompt(first.admission_id, error), "cancel accepted: " + error);
    rig.events.clear();

    // Turn-1's late natural completion arrives during turn-2's submit RPC,
    // before turn-2's admission is assigned: the tombstone must drop it.
    rig.gateway->late_completion_admission = "adm-1";
    const auto second = rig.bridge.submit_prompt("turn-2", "again", "", false, {});
    require(second.ok && second.admission_id == "adm-2",
            "turn-2 accepted despite late turn-1 completion: " + second.error);
    for (const auto& event : rig.events) {
        require(!(event.kind == BridgeEvent::Kind::ReplyCompleted && event.text == "late"),
                "tombstoned late completion dropped, not delivered");
    }
    const auto third = rig.bridge.submit_prompt("turn-3", "third", "", false, {});
    require(!third.ok, "turn-2 still outstanding after stale drop");

    JsonValue::Object payload;
    payload.emplace_back("text", JsonValue("done2"));
    payload.emplace_back("status", JsonValue("complete"));
    payload.emplace_back("admission_id", JsonValue(second.admission_id));
    rig.gateway->inject_event("message.complete", JsonValue(std::move(payload)));
    require(rig.pump_until_completed(), "turn-2 completion delivered");
    require(rig.events.back().core_token == "turn-2", "turn-2 completion carries its token");
}

void test_cancel_unknown_synthesizes() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "connect: " + error);
    require(rig.bridge.bind_session(error), "bind: " + error);
    rig.gateway->send_scripted_reply_on_submit = false;
    rig.gateway->cancel_status = "unknown";
    const auto first = rig.bridge.submit_prompt("turn-1", "hi", "", false, {});
    require(first.ok, "submit accepted: " + first.error);
    require(rig.bridge.cancel_prompt(first.admission_id, error), "cancel accepted: " + error);
    bool synthesized = false;
    for (const auto& event : rig.events) {
        if (event.kind == BridgeEvent::Kind::ReplyCompleted && event.core_token == "turn-1" &&
            event.status == "interrupted") {
            synthesized = true;
        }
    }
    require(synthesized, "unknown receipt synthesizes interrupted completion");
    const auto second = rig.bridge.submit_prompt("turn-2", "again", "", false, {});
    require(second.ok, "bridge not wedged after unknown receipt: " + second.error);
}

void test_attach_grandchild_holds_stdout() {
    // Script backgrounds a grandchild that inherits stdout: force-exit kills
    // the shell but EOF never arrives; attach must still return promptly
    // (ownership transferred to the completion holder, no hang, no UAF).
    const std::string script = write_fake_hermes_script("#!/bin/sh\nsleep 30 &\nwait\n");
    BridgeConfig config;
    config.hermes_binary = script;
    config.attach_timeout_ms = 400;
    config.transport_factory = [](const std::string&, int, std::string& error) {
        error = "dial refused (test)";
        return std::unique_ptr<ByteStream>(nullptr);
    };
    SessionBridge bridge(std::move(config), [](const BridgeEvent&) {});
    std::string error;
    const auto started = std::chrono::steady_clock::now();
    require(!bridge.connect(error), "grandchild-held attach fails connect");
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - started)
                                .count();
    require(error.find("timed out") != std::string::npos, "grandchild attach reports timeout: " + error);
    require(elapsed_ms < 6000, "grandchild-held attach bounded by timeout+grace");
    std::filesystem::remove(script);
}

int count_open_fds() {
    int count = 0;
    for (const auto& entry : std::filesystem::directory_iterator("/proc/self/fd")) {
        (void)entry;
        ++count;
    }
    return count;
}

void test_attach_grandchild_releases_eventually() {
    // Grandchild holds stdout for ~3s: attach times out, ownership transfers
    // to a pump thread, and every fd is released once EOF lands (~3s).
    const int baseline_fds = count_open_fds();
    const std::string script = write_fake_hermes_script("#!/bin/sh\nsleep 3 &\nwait\n");
    BridgeConfig config;
    config.hermes_binary = script;
    config.attach_timeout_ms = 400;
    config.transport_factory = [](const std::string&, int, std::string& error) {
        error = "dial refused (test)";
        return std::unique_ptr<ByteStream>(nullptr);
    };
    SessionBridge bridge(std::move(config), [](const BridgeEvent&) {});
    std::string error;
    require(!bridge.connect(error), "grandchild-held attach fails connect");
    require(error.find("timed out") != std::string::npos, "grandchild attach reports timeout: " + error);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    int settled_fds = -1;
    while (std::chrono::steady_clock::now() < deadline) {
        settled_fds = count_open_fds();
        if (settled_fds <= baseline_fds + 2) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    require(settled_fds >= 0 && settled_fds <= baseline_fds + 2,
            "attach fds released after grandchild exit (baseline=" + std::to_string(baseline_fds) +
                " settled=" + std::to_string(settled_fds) + ")");
    std::filesystem::remove(script);
}

void test_attach_interrupt_fast() {
    // interrupt() during a long attach must wake the loop promptly (the
    // process-group kill lands, connect returns an interruption error).
    const std::string script = write_fake_hermes_script("#!/bin/sh\nsleep 30\n");
    BridgeConfig config;
    config.hermes_binary = script;
    config.attach_timeout_ms = 20000;
    config.transport_factory = [](const std::string&, int, std::string& error) {
        error = "dial refused (test)";
        return std::unique_ptr<ByteStream>(nullptr);
    };
    SessionBridge bridge(std::move(config), [](const BridgeEvent&) {});
    auto future = std::async(std::launch::async, [&bridge]() {
        std::string error;
        const bool ok = bridge.connect(error);
        return std::pair<bool, std::string>(ok, error);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    bridge.interrupt();
    require(future.wait_for(std::chrono::seconds(8)) == std::future_status::ready,
            "interrupt wakes attach promptly");
    const auto result = future.get();
    require(!result.first, "interrupted attach fails connect");
    require(result.second.find("interrupt") != std::string::npos,
            "interrupted attach reports interruption: " + result.second);
    std::filesystem::remove(script);
}

// Phase 1b: LIVE lane — independent pin file/title numbering alongside a live
// HOME bridge, plus gateway-native surface/voice_context submit framing.
void test_live_lane_and_surface_submit() {
    require(companion_pin_path_for_lane("/state", "home") ==
                "/state/realmheart/companion/session-pin.json",
            "home lane keeps historic pin path");
    require(companion_pin_path_for_lane("/state", "live") ==
                "/state/realmheart/companion/session-pin-live.json",
            "live lane gets its own pin file");
    require(companion_pin_path_for_lane("/state", "bogus").empty(),
            "unknown lane never aliases a pin file");
    require(companion_lane_base_title("home") == "HOME", "home lane title");
    require(companion_lane_base_title("live") == "LIVE", "live lane title");
    require(companion_lane_base_title("bogus").empty(), "unknown lane has no title");

    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "home connect: " + error);
    require(rig.bridge.bind_session(error), "home bind: " + error);
    std::ifstream home_pin_in(rig.pin_path_);
    const std::string home_pin_before{std::istreambuf_iterator<char>(home_pin_in),
                                      std::istreambuf_iterator<char>()};
    require(!home_pin_before.empty(), "home pin written");

    int fds[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "live socketpair created");
    FakeGateway gateway(fds[1]);
    gateway.start();
    const std::string live_pin = "/tmp/realmheart-session-pin-live-test-" +
                                 std::to_string(static_cast<long long>(::getpid())) + ".json";
    ::unlink(live_pin.c_str());
    BridgeConfig config;
    config.ws_url_override = "ws://127.0.0.1:9/api/ws";
    config.subprotocols_override = {"hermes-gateway-v1", "hermes-gateway-ticket.TEST"};
    config.rpc_timeout_ms = 5000;
    config.session_title = companion_lane_base_title("live");
    config.pin_path = live_pin;
    const int client_fd = fds[0];
    config.transport_factory = [client_fd](const std::string&, int, std::string&) {
        return std::unique_ptr<ByteStream>(new FdByteStream(client_fd));
    };
    std::vector<BridgeEvent> events;
    SessionBridge live(std::move(config),
                       [&events](const BridgeEvent& event) { events.push_back(event); });
    const auto pump_until = [&](const std::string& token) {
        for (int i = 0; i < 200; ++i) {
            live.pump(50);
            for (const auto& event : events) {
                if (event.kind == BridgeEvent::Kind::ReplyCompleted &&
                    event.core_token == token) {
                    return true;
                }
            }
        }
        return false;
    };
    const auto submits = [&]() {
        std::vector<RecordedRequest> out;
        for (const auto& req : gateway.requests()) {
            if (req.method == "prompt.submit") {
                out.push_back(req);
            }
        }
        return out;
    };

    require(live.connect(error), "live connect: " + error);
    require(live.bind_session(error), "live bind: " + error);
    const auto create = gateway.find("session.create");
    require(create.has_value() && create->params.find("title") != nullptr &&
                create->params.find("title")->as_string() == "LIVE",
            "live session titled LIVE");

    // Surface framing rides the wire; completion correlates by token.
    auto outcome = live.submit_prompt("live-turn-1", "check the doctor", "", false, {},
                                      "voice-live", "User: check it\nAssistant: on it");
    require(outcome.ok, "voice-live submit accepted: " + outcome.error);
    require(pump_until("live-turn-1"), "voice-live turn completes");
    auto sent = submits();
    require(sent.size() == 1, "one live submit recorded");
    if (!sent.empty()) {
        const JsonValue* surface = sent.back().params.find("surface");
        const JsonValue* context = sent.back().params.find("voice_context");
        require(surface != nullptr && surface->as_string() == "voice-live",
                "surface param sent");
        require(context != nullptr &&
                    context->as_string() == "User: check it\nAssistant: on it",
                "voice_context param sent verbatim");
    }

    // voice_context tails to the gateway's 6000-byte cap, newest kept.
    const std::string long_context = std::string(7000, 'a') + "END";
    outcome = live.submit_prompt("live-turn-2", "again", "", false, {}, "voice-live",
                                 long_context);
    require(outcome.ok, "long-context submit accepted: " + outcome.error);
    require(pump_until("live-turn-2"), "long-context turn completes");
    sent = submits();
    require(sent.size() == 2, "second live submit recorded");
    if (sent.size() == 2) {
        const JsonValue* context = sent.back().params.find("voice_context");
        require(context != nullptr && context->as_string().size() == 6000 &&
                    context->as_string().ends_with("END"),
                "voice_context tail-capped at 6000 bytes, newest kept");
    }

    // Rejections are local: no RPC, no outstanding turn stranded.
    const std::size_t submits_before = submits().size();
    outcome = live.submit_prompt("live-turn-3", "nope", "", false, {}, "hud", "");
    require(!outcome.ok && outcome.error.find("unsupported surface") != std::string::npos,
            "unsupported surface rejected locally");
    outcome = live.submit_prompt("live-turn-3", "nope", "", false, {}, "", "orphan context");
    require(!outcome.ok && outcome.error.find("voice_context") != std::string::npos,
            "voice_context without surface rejected locally");
    require(submits().size() == submits_before, "rejected submits never reach the gateway");
    outcome = live.submit_prompt("live-turn-3", "still works", "", false, {});
    require(outcome.ok, "ordinary submit still works after rejections: " + outcome.error);
    require(pump_until("live-turn-3"), "ordinary turn completes after rejections");

    // Numbering is per-lane: LIVE-1 successor in the live pin file only.
    require(live.bind_new_session(error), "live successor binds: " + error);
    std::ifstream live_pin_in(live_pin);
    const std::string live_pin_text{std::istreambuf_iterator<char>(live_pin_in),
                                    std::istreambuf_iterator<char>()};
    require(live_pin_text.find("\"counter\":1") != std::string::npos ||
                live_pin_text.find("\"counter\": 1") != std::string::npos,
            "live pin counter persisted at 1");
    require(live.is_pinned_session(live.session_id()), "live bound session pinned (live lane)");

    std::ifstream home_pin_after(rig.pin_path_);
    const std::string home_pin_after_text{std::istreambuf_iterator<char>(home_pin_after),
                                          std::istreambuf_iterator<char>()};
    require(home_pin_after_text == home_pin_before,
            "live lane work never touches the HOME pin file");
    require(rig.bridge.is_pinned_session(rig.bridge.session_id()),
            "home bound session still pinned (home lane)");

    ::unlink(live_pin.c_str());
    ::unlink((live_pin + ".tmp").c_str());
    ::unlink((live_pin + ".lock").c_str());
}

void test_foreign_completion_identity_stamps() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "foreign identity connect: " + error);
    require(rig.bridge.bind_session(error), "foreign identity bind: " + error);
    JsonValue::Object persisted;
    persisted.emplace_back("final_assistant_row_id", JsonValue(77));
    persisted.emplace_back("user_row_id", JsonValue(76));
    persisted.emplace_back("complete", JsonValue(true));
    JsonValue::Object payload;
    payload.emplace_back("text", JsonValue("Foreign hello"));
    payload.emplace_back("status", JsonValue("complete"));
    payload.emplace_back("admission_id", JsonValue("adm-foreign-1"));
    payload.emplace_back("persisted_turn", JsonValue(std::move(persisted)));
    rig.gateway->inject_event("message.complete", JsonValue(std::move(payload)));
    const BridgeEvent* done = nullptr;
    for (int i = 0; i < 200 && done == nullptr; ++i) {
        rig.bridge.pump(50);
        for (const auto& event : rig.events) {
            if (event.kind == BridgeEvent::Kind::ReplyCompleted &&
                event.text == "Foreign hello") {
                done = &event;
            }
        }
    }
    require(done != nullptr, "foreign completion reaches callback");
    require(done != nullptr && done->core_token.empty(), "foreign completion has no owner token");
    require(done != nullptr && done->admission_id == "adm-foreign-1",
            "foreign completion admission stamped");
    require(done != nullptr && done->final_row_id == 77,
            "foreign completion final row stamped");
    require(done != nullptr && done->user_row_id == 76,
            "foreign completion user row stamped (rewind target)");
    require(done != nullptr && done->session_id == "local-fake-session-1",
            "foreign completion session stamped");
    require(done != nullptr && done->seq == 1, "foreign completion seq stamped");
}

void test_approval_events_and_respond() {
    Rig rig;
    std::string error;
    require(rig.bridge.connect(error), "approval connect: " + error);
    require(rig.bridge.bind_session(error), "approval bind: " + error);
    JsonValue::Object job;
    job.emplace_back("index", JsonValue(1));
    job.emplace_back("name", JsonValue("daily-backup"));
    job.emplace_back("summary", JsonValue("runs at 08:00"));
    JsonValue::Object payload;
    payload.emplace_back("kind", JsonValue("approval"));
    payload.emplace_back("prompt_id", JsonValue("ap-1"));
    payload.emplace_back("execution_generation", JsonValue(7));
    payload.emplace_back("command", JsonValue("rm -rf /tmp/x"));
    payload.emplace_back("description", JsonValue("dangerous command"));
    payload.emplace_back("approval_kind", JsonValue("command"));
    payload.emplace_back("why", JsonValue("recursive delete"));
    payload.emplace_back("choices", JsonValue(JsonValue::Array{
        JsonValue("once"), JsonValue("deny"), JsonValue("session"), JsonValue("always")}));
    payload.emplace_back("jobs", JsonValue(JsonValue::Array{JsonValue(std::move(job))}));
    payload.emplace_back("timeout_s", JsonValue(300));
    rig.gateway->inject_event("approval.request", JsonValue(std::move(payload)));
    const BridgeEvent* seen = nullptr;
    for (int i = 0; i < 200 && seen == nullptr; ++i) {
        rig.bridge.pump(50);
        for (const auto& e : rig.events) {
            if (e.kind == BridgeEvent::Kind::ApprovalRequested) {
                seen = &e;
            }
        }
    }
    require(seen != nullptr, "approval.request reaches callback");
    require(seen != nullptr && seen->prompt_id == "ap-1", "approval prompt id");
    require(seen != nullptr && seen->execution_generation == 7, "approval generation");
    require(seen != nullptr && seen->command == "rm -rf /tmp/x", "approval command");
    require(seen != nullptr && seen->choices.size() == 4 &&
                seen->choices[0] == "once" && seen->choices[3] == "always",
            "approval choices parsed");
    require(seen != nullptr && seen->job_indexes.size() == 1 &&
                seen->job_indexes[0] == 1 &&
                seen->job_summaries[0].find("daily-backup") != std::string::npos,
            "approval jobs parsed");
    require(seen != nullptr && seen->session_id == "local-fake-session-1",
            "approval session stamped");

    JsonValue::Object settled;
    settled.emplace_back("prompt_id", JsonValue("ap-1"));
    settled.emplace_back("execution_generation", JsonValue(7));
    rig.gateway->inject_event("approval.settled", JsonValue(std::move(settled)));
    bool saw_settled = false;
    for (int i = 0; i < 200 && !saw_settled; ++i) {
        rig.bridge.pump(50);
        for (const auto& e : rig.events) {
            if (e.kind == BridgeEvent::Kind::ApprovalSettled && e.prompt_id == "ap-1") {
                saw_settled = true;
            }
        }
    }
    require(saw_settled, "approval.settled reaches callback");

    require(rig.bridge.respond_approval("local-fake-session-1", "ap-1", 7, "once", {1}, error),
            "approval respond accepted: " + error);
    const auto respond = rig.gateway->find("approval.respond");
    require(respond.has_value(), "approval.respond RPC sent");
    const JsonValue* choice = respond.has_value() ? respond->params.find("choice") : nullptr;
    const JsonValue* include = respond.has_value() ? respond->params.find("include") : nullptr;
    require(choice != nullptr && choice->as_string() == "once", "respond choice once");
    require(include != nullptr && include->as_array() != nullptr &&
                include->as_array()->size() == 1 &&
                (*include->as_array())[0].as_int(0) == 1,
            "respond include carries job index");
}

} // namespace

int main() {
    std::signal(SIGPIPE, SIG_IGN); // socketpair teardowns race the fake gateway thread
    test_pinned_resume_skips_create();
    test_bind_new_session_numbering();
    test_connect_and_bind();
    test_submit_stream_and_complete();
    test_hidden_submit_shape();
    test_cancel_and_stats_and_attach();
    test_submit_before_bind_fails_cleanly();
    test_connect_failure_is_honest();
    test_submit_guards_and_cancel_retention();
    test_missing_admission_fails_submit();
    test_callback_reentrancy();
    test_handshake_strictness_and_loopback();
    test_bind_requires_fences_and_delete_resume_abort();
    test_attach_subprocess_paths();
    test_cancel_terminal_synthesis();
    test_admission_correlation_drops_stale();
    test_complete_before_submit_response();
    test_loopback_strictness();
    test_delete_guards();
    test_rewind_turn();
    test_slow_drip_write_deadline();
    test_admission_tombstone_window();
    test_cancel_unknown_synthesizes();
    test_attach_grandchild_holds_stdout();
    test_attach_grandchild_releases_eventually();
    test_attach_interrupt_fast();
    test_live_lane_and_surface_submit();
    test_foreign_completion_identity_stamps();
    test_approval_events_and_respond();

    std::cout << "SessionBridge tests passed (" << g_checks << " checks)\n";
    return 0;
}
