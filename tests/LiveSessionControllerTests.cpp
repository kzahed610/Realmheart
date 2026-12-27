#include "services/companion/LiveSessionController.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>
#include <mutex>
#include <thread>

namespace {

int checks = 0;
int failures = 0;

void require(bool condition, const std::string& label) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << label << '\n';
    }
}

using namespace realmheart::services::companion;

class FdByteStream final : public ByteStream {
public:
    explicit FdByteStream(int fd) : fd_(fd) {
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
            pollfd pfd{fd_, POLLOUT, 0};
            const int ready = ::poll(&pfd, 1, 100);
            if (ready < 0 && errno != EINTR) {
                error = std::strerror(errno);
                return false;
            }
            if (ready == 0) {
                continue;
            }
            const ssize_t n = ::send(fd_, data + sent, len - sent, MSG_NOSIGNAL);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                continue;
            }
            if (n <= 0) {
                error = "send failed (test transport)";
                return false;
            }
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }
    std::optional<std::vector<std::uint8_t>> read_some(int timeout_ms) override {
        pollfd pfd{fd_, POLLIN, 0};
        const int ready = ::poll(&pfd, 1, timeout_ms);
        if (ready == 0) {
            return std::nullopt;
        }
        if (ready < 0) {
            return std::vector<std::uint8_t>{};
        }
        std::vector<std::uint8_t> buffer(65536);
        const ssize_t n = ::recv(fd_, buffer.data(), buffer.size(), 0);
        if (n <= 0) {
            return std::vector<std::uint8_t>{};
        }
        buffer.resize(static_cast<std::size_t>(n));
        return buffer;
    }
    void close() override {
        if (fd_ >= 0) {
            ::shutdown(fd_, SHUT_RDWR);
            ::close(fd_);
            fd_ = -1;
        }
    }

private:
    int fd_ = -1;
    int write_timeout_ms_ = 10000;
};

bool send_all_fd(int fd, const std::string& data) {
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

std::string read_handshake(int fd) {
    std::string buffer;
    while (buffer.find("\r\n\r\n") == std::string::npos) {
        char chunk[4096];
        pollfd pfd{fd, POLLIN, 0};
        if (::poll(&pfd, 1, 5000) <= 0) {
            return {};
        }
        const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
        if (n <= 0) {
            return {};
        }
        buffer.append(chunk, static_cast<std::size_t>(n));
        if (buffer.size() > 65536) {
            return {};
        }
    }
    return buffer;
}

std::string header_value(const std::string& request, const std::string& name) {
    const std::string marker = name + ": ";
    const std::size_t pos = request.find(marker);
    if (pos == std::string::npos) {
        return {};
    }
    const std::size_t begin = pos + marker.size();
    const std::size_t end = request.find("\r\n", begin);
    return request.substr(begin, end - begin);
}

void send_frame(int fd, const std::string& json) {
    const auto frame = encode_ws_frame(true, kWsText, std::string_view(json), std::nullopt);
    send_all_fd(fd, std::string(frame.begin(), frame.end()));
}

JsonValue object_of(std::initializer_list<std::pair<std::string, JsonValue>> items) {
    JsonValue::Object object;
    for (auto& [key, value] : items) {
        object.emplace_back(key, std::move(value));
    }
    return JsonValue(std::move(object));
}

// Minimal fake Gemini: setupComplete, then on first audio frame emits an
// input transcription + ask_hermes tool call; relays [Task result] back.
class FakeGeminiServer {
public:
    explicit FakeGeminiServer(int fd) : fd_(fd) {}
    ~FakeGeminiServer() {
        stop_ = true;
        if (thread_.joinable()) {
            thread_.join();
        }
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }
    void start() { thread_ = std::thread([this] { run(); }); }
    std::vector<std::string> received() {
        std::lock_guard<std::mutex> lock(mutex_);
        return received_;
    }

private:
    void run() {
        const std::string key = header_value(read_handshake(fd_), "Sec-WebSocket-Key");
        const std::string response =
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: "
            "Upgrade\r\nSec-WebSocket-Accept: " +
            websocket_accept_key(key) + "\r\n\r\n";
        if (!send_all_fd(fd_, response)) {
            return;
        }
        WsDecoder decoder(true);
        WsMessageAssembler assembler;
        while (!stop_) {
            pollfd pfd{fd_, POLLIN, 0};
            if (::poll(&pfd, 1, 100) <= 0) {
                continue;
            }
            char chunk[65536];
            const ssize_t n = ::recv(fd_, chunk, sizeof(chunk), 0);
            if (n <= 0) {
                return;
            }
            decoder.feed(reinterpret_cast<const std::uint8_t*>(chunk),
                         static_cast<std::size_t>(n));
            while (auto frame = decoder.next_frame()) {
                if (frame->opcode == kWsPing) {
                    const auto pong = encode_ws_frame(true, kWsPong, frame->payload.data(),
                                                      frame->payload.size(), std::nullopt);
                    send_all_fd(fd_, std::string(pong.begin(), pong.end()));
                    continue;
                }
                if (frame->opcode == kWsClose) {
                    return;
                }
                auto message = assembler.feed(*frame);
                if (!message.has_value()) {
                    continue;
                }
                const std::string text(message->payload.begin(), message->payload.end());
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    received_.push_back(text);
                }
                if (text.find("\"setup\"") != std::string::npos) {
                    send_frame(fd_, "{\"setupComplete\":{}}");
                } else if (text.find("\"realtimeInput\"") != std::string::npos) {
                    send_frame(fd_, "{\"serverContent\":{\"inputTranscription\":{\"text\":"
                                    "\"check the doctor\"}}}");
                    send_frame(fd_, "{\"toolCall\":{\"functionCalls\":[{\"id\":\"call-1\","
                                    "\"name\":\"ask_hermes\",\"args\":{\"request\":"
                                    "\"check the doctor\"}}]}}");
                } else if (text.find("[Task result]") != std::string::npos) {
                    send_frame(fd_, "{\"serverContent\":{\"outputTranscription\":{\"text\":"
                                    "\"The doctor is clean.\"}}}");
                    send_frame(fd_, "{\"serverContent\":{\"turnComplete\":true}}");
                }
            }
            if (decoder.error() || assembler.error()) {
                return;
            }
        }
    }
    int fd_ = -1;
    bool stop_ = false;
    std::thread thread_;
    std::mutex mutex_;
    std::vector<std::string> received_;
};

// Minimal fake gateway: create/resume fences + prompt.submit stream/complete.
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
    void start() { thread_ = std::thread([this] { run(); }); }
    std::vector<std::pair<std::string, JsonValue>> requests() {
        std::lock_guard<std::mutex> lock(mutex_);
        return requests_;
    }

private:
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
        send_frame(fd_, JsonValue(std::move(root)).dump());
    }
    void respond(long long id, JsonValue result) {
        JsonValue::Object root;
        root.emplace_back("jsonrpc", JsonValue("2.0"));
        root.emplace_back("id", JsonValue(id));
        root.emplace_back("result", std::move(result));
        send_frame(fd_, JsonValue(std::move(root)).dump());
    }
    void run() {
        const std::string key = header_value(read_handshake(fd_), "Sec-WebSocket-Key");
        const std::string response =
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: "
            "Upgrade\r\nSec-WebSocket-Accept: " +
            websocket_accept_key(key) +
            "\r\nSec-WebSocket-Protocol: hermes-gateway-v1\r\n\r\n";
        if (!send_all_fd(fd_, response)) {
            return;
        }
        send_event("gateway.ready",
                   object_of({{"skin", JsonValue(JsonValue::Object{})},
                              {"change_events", JsonValue(true)},
                              {"heartbeat", JsonValue(true)},
                              {"replay_epoch", JsonValue("test-epoch")}}));
        WsDecoder decoder(true);
        WsMessageAssembler assembler;
        int submits = 0;
        while (!stop_) {
            pollfd pfd{fd_, POLLIN, 0};
            if (::poll(&pfd, 1, 100) <= 0) {
                continue;
            }
            char chunk[65536];
            const ssize_t n = ::read(fd_, chunk, sizeof(chunk));
            if (n <= 0) {
                return;
            }
            decoder.feed(reinterpret_cast<const std::uint8_t*>(chunk),
                         static_cast<std::size_t>(n));
            while (auto frame = decoder.next_frame()) {
                if (frame->opcode == kWsPing) {
                    const auto pong = encode_ws_frame(true, kWsPong, frame->payload.data(),
                                                      frame->payload.size(), std::nullopt);
                    send_all_fd(fd_, std::string(pong.begin(), pong.end()));
                    continue;
                }
                if (frame->opcode != kWsText) {
                    continue;
                }
                auto message = assembler.feed(*frame);
                if (!message.has_value()) {
                    continue;
                }
                const std::string text(message->payload.begin(), message->payload.end());
                const auto parsed = parse_rpc_message(text);
                if (!parsed.has_value() || parsed->is_response) {
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    requests_.emplace_back(parsed->method, parsed->params);
                }
                if (parsed->method == "session.create" || parsed->method == "session.resume") {
                    respond(parsed->id,
                            object_of({{"session_id", JsonValue("local-fake-session-1")},
                                       {"revision", JsonValue(7)},
                                       {"execution_generation", JsonValue(3)},
                                       {"running", JsonValue(false)}}));
                } else if (parsed->method == "prompt.submit") {
                    const std::string admission = "adm-" + std::to_string(++submits);
                    respond(parsed->id,
                            object_of({{"admission_id", JsonValue(admission)},
                                       {"status", JsonValue("started")}}));
                    send_event("message.delta", object_of({{"text", JsonValue("The doctor ")}}));
                    send_event("message.delta", object_of({{"text", JsonValue("is clean.")}}));
                    send_event("message.complete",
                               object_of({{"text", JsonValue("The doctor is clean.")},
                                          {"status", JsonValue("complete")},
                                          {"admission_id", JsonValue(admission)}}));
                } else if (parsed->method == "prompt.cancel") {
                    respond(parsed->id, object_of({{"status", JsonValue("started")}}));
                } else if (parsed->method == "ping") {
                    respond(parsed->id, object_of({{"pong", JsonValue(true)}}));
                }
            }
            if (decoder.error() || assembler.error()) {
                return;
            }
        }
    }
    int fd_ = -1;
    bool stop_ = false;
    std::thread thread_;
    std::mutex mutex_;
    std::vector<std::pair<std::string, JsonValue>> requests_;
};

void test_token_window() {
    LiveTokenWindow window;
    require(window.window_tokens(1000) == 0, "empty window is zero");
    window.add(1000, 10000);
    window.add(1030, 20000);
    require(window.window_tokens(1030) == 30000, "window sums last 60s");
    require(window.window_tokens(1061) == 20000, "window drops entries older than 60s");
    require(window.window_tokens(1091) == 0, "window fully drains");
    window.add(2000, 0);
    window.add(2000, -5);
    require(window.window_tokens(2000) == 0, "nonpositive adds ignored");
}

void test_clean_spoken_reply() {
    require(live_clean_spoken_reply("Short **answer** here.") == "Short answer here.",
            "clean strips markdown markers");
    std::string long_text;
    for (int i = 0; i < 40; ++i) {
        long_text += "Sentence number " + std::to_string(i) +
                     " has several words in it for testing purposes today now. ";
    }
    long_text += "What should we do next?";
    const std::string cleaned = live_clean_spoken_reply(long_text);
    require(cleaned.size() < long_text.size(), "long reply is capped");
    require(cleaned.find("That's the short version.") != std::string::npos,
            "long reply carries pointer");
    require(cleaned.ends_with("What should we do next?"), "trailing question preserved");
}

void test_controller_delegation_roundtrip() {
    int gemini_fds[2];
    int gateway_fds[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, gemini_fds) == 0, "gemini socketpair");
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, gateway_fds) == 0, "gateway socketpair");
    FakeGeminiServer gemini_server(gemini_fds[1]);
    gemini_server.start();
    FakeGateway gateway(gateway_fds[1]);
    gateway.start();

    const std::string live_pin = "/tmp/realmheart-live-pin-test-" +
                                 std::to_string(static_cast<long long>(::getpid())) + ".json";
    ::unlink(live_pin.c_str());
    ::unlink((live_pin + ".lock").c_str());

    LiveControllerConfig config;
    config.gemini.system_instruction = "You are helpful.";
    config.api_key = "test-key-not-real";
    const int gemini_client_fd = gemini_fds[0];
    config.gemini_transport_factory =
        [gemini_client_fd](const std::string&, int, std::string&) {
            return std::unique_ptr<ByteStream>(new FdByteStream(gemini_client_fd));
        };
    config.gemini_poster = [](const std::string&, const std::vector<std::pair<std::string, std::string>>&,
                              const std::string&, int, std::string&) {
        return std::optional<std::string>("{\"name\":\"auth_tokens/test\"}");
    };
    config.bridge.ws_url_override = "ws://127.0.0.1:9/api/ws";
    config.bridge.subprotocols_override = {"hermes-gateway-v1", "hermes-gateway-ticket.TEST"};
    config.bridge.rpc_timeout_ms = 5000;
    config.bridge.session_title = companion_lane_base_title("live");
    config.bridge.pin_path = live_pin;
    const int gateway_client_fd = gateway_fds[0];
    config.bridge.transport_factory = [gateway_client_fd](const std::string&, int, std::string&) {
        return std::unique_ptr<ByteStream>(new FdByteStream(gateway_client_fd));
    };

    std::mutex events_mutex;
    std::vector<LiveControllerEvent> events;
    LiveSessionController controller(
        std::move(config), [&](const LiveControllerEvent& event) {
            std::lock_guard<std::mutex> lock(events_mutex);
            events.push_back(event);
        });
    const auto wait_for = [&](LiveControllerEvent::Kind kind, const std::string& text = {}) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (std::chrono::steady_clock::now() < deadline) {
            {
                std::lock_guard<std::mutex> lock(events_mutex);
                for (const auto& event : events) {
                    if (event.kind == kind && (text.empty() || event.text == text)) {
                        return true;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };

    controller.start_epoch({LiveSeedTurn{true, "earlier context"}});
    require(wait_for(LiveControllerEvent::Kind::LiveStarted), "controller emits LiveStarted");

    controller.send_audio(std::vector<std::uint8_t>(3200, 0x10));
    require(wait_for(LiveControllerEvent::Kind::DelegationStarted, "check the doctor"),
            "delegation started from gemini tool call");
    require(wait_for(LiveControllerEvent::Kind::DelegationFinished), "delegation finished");

    bool submit_shape = false;
    for (const auto& [method, params] : gateway.requests()) {
        if (method != "prompt.submit") {
            continue;
        }
        const JsonValue* surface = params.find("surface");
        const JsonValue* context = params.find("voice_context");
        submit_shape = surface != nullptr && surface->as_string() == "voice-live" &&
                       context != nullptr &&
                       context->as_string().find("check the doctor") != std::string::npos &&
                       context->as_string().find("Live voice session") != std::string::npos &&
                       context->as_string().find("paraphrased") != std::string::npos;
    }
    require(submit_shape, "gateway submit carries surface + voice_context");

    bool saw_silent_receipt = false;
    bool saw_relay = false;
    for (const auto& text : gemini_server.received()) {
        if (text.find("\"scheduling\":\"SILENT\"") != std::string::npos) {
            saw_silent_receipt = true;
        }
        if (text.find("[Task result]") != std::string::npos &&
            text.find("doctor is clean") != std::string::npos) {
            saw_relay = true;
        }
    }
    require(saw_silent_receipt, "gemini server got SILENT working receipt");
    require(wait_for(LiveControllerEvent::Kind::OutputTranscription, "The doctor is clean."),
            "relay turn transcription forwarded");
    // Relay flush waits for a quiet moment (>=900ms after last input), so
    // re-check the server log after the relayed turn landed.
    saw_relay = false;
    for (const auto& text : gemini_server.received()) {
        if (text.find("[Task result]") != std::string::npos &&
            text.find("doctor is clean") != std::string::npos) {
            saw_relay = true;
        }
    }
    require(saw_relay, "gemini server got [Task result] relay");

    // Bridge rotation: next epoch must bind a NEW LIVE session (LIVE-1),
    // lazily, at its first delegation.
    const auto count_kind = [&](LiveControllerEvent::Kind kind) {
        std::lock_guard<std::mutex> lock(events_mutex);
        int n = 0;
        for (const auto& e : events) {
            if (e.kind == kind) {
                ++n;
            }
        }
        return n;
    };
    const int finished_before = count_kind(LiveControllerEvent::Kind::DelegationFinished);
    controller.rotate_bridge_session();
    controller.send_audio(std::vector<std::uint8_t>(3200, 0x10));
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (count_kind(LiveControllerEvent::Kind::DelegationFinished) <= finished_before &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    require(count_kind(LiveControllerEvent::Kind::DelegationFinished) > finished_before,
            "delegation completes after bridge rotation");
    int creates = 0;
    bool saw_successor = false;
    for (const auto& [method, params] : gateway.requests()) {
        if (method != "session.create") {
            continue;
        }
        ++creates;
        const JsonValue* title = params.find("title");
        if (title != nullptr && title->as_string().ends_with("-1")) {
            saw_successor = true;
        }
    }
    require(creates >= 2 && saw_successor, "gateway saw LIVE successor session.create");

    // Hidden alert: LIVE agent phrases it, reply arrives as an event.
    const int alerts_before = count_kind(LiveControllerEvent::Kind::ProactiveAlertReady);
    controller.submit_hidden_alert("ALERT-TEXT check the server");
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (count_kind(LiveControllerEvent::Kind::ProactiveAlertReady) <= alerts_before &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    require(count_kind(LiveControllerEvent::Kind::ProactiveAlertReady) > alerts_before,
            "hidden alert ready event fires");
    {
        std::lock_guard<std::mutex> lock(events_mutex);
        const auto it = std::find_if(events.rbegin(), events.rend(), [](const LiveControllerEvent& e) {
            return e.kind == LiveControllerEvent::Kind::ProactiveAlertReady;
        });
        require(it != events.rend() && it->text.find("doctor is clean") != std::string::npos &&
                    it->request_text.find("ALERT-TEXT") != std::string::npos,
                "alert reply carries agent text + original alert");
    }

    controller.stop_epoch();
    require(wait_for(LiveControllerEvent::Kind::LiveEnded), "stop emits LiveEnded");
    controller.shutdown();
    ::unlink(live_pin.c_str());
    ::unlink((live_pin + ".lock").c_str());
    ::unlink((live_pin + ".tmp").c_str());
}

} // namespace

int main() {
    ::signal(SIGPIPE, SIG_IGN);
    test_token_window();
    test_clean_spoken_reply();
    test_controller_delegation_roundtrip();
    std::cout << "LiveSessionController tests passed (" << checks << " checks, " << failures
              << " failures)\n";
    return failures == 0 ? 0 : 1;
}
