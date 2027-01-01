#include "services/companion/LiveSessionController.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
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
                } else if (text.find("[New message]") != std::string::npos) {
                    send_frame(fd_, "{\"serverContent\":{\"outputTranscription\":{\"text\":"
                                     "\"Foreign relayed.\"}}}");
                    send_frame(fd_, "{\"serverContent\":{\"turnComplete\":true}}");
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
    // Gated mode: prompt.submit admits but withholds delta/complete
    // until release_completions() (detached-delegation test).
    void gate_completions() { gated_.store(true); }
    void release_completions() { released_.store(true); }
    // Foreign final: a turn completed on this session without any
    // prompt.submit through this bridge (manual Desktop turn).
    void queue_approval_request(const std::string& prompt_id, long long generation,
                                const std::string& command) {
        std::lock_guard<std::mutex> lock(foreign_mutex_);
        approval_queue_.push_back(ApprovalRequest{prompt_id, generation, command});
    }
    void queue_foreign_complete(const std::string& text, const std::string& admission,
                                long long final_row_id) {
        std::lock_guard<std::mutex> lock(foreign_mutex_);
        foreign_queue_.push_back(ForeignComplete{text, admission, final_row_id});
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
            {
                std::deque<ForeignComplete> pending;
                {
                    std::lock_guard<std::mutex> lock(foreign_mutex_);
                    pending.swap(foreign_queue_);
                }
                for (const auto& foreign : pending) {
                    JsonValue::Object persisted;
                    persisted.emplace_back("final_assistant_row_id",
                                           JsonValue(foreign.final_row_id));
                    send_event("message.complete",
                               object_of({{"text", JsonValue(foreign.text)},
                                          {"status", JsonValue("complete")},
                                          {"admission_id", JsonValue(foreign.admission)},
                                          {"persisted_turn", JsonValue(std::move(persisted))}}));
                }
            }
            {
                std::deque<ApprovalRequest> pending_approvals;
                {
                    std::lock_guard<std::mutex> lock(foreign_mutex_);
                    pending_approvals.swap(approval_queue_);
                }
                for (const auto& ap : pending_approvals) {
                    if (ap.prompt_id == "settled") {
                        send_event("approval.settled",
                                   object_of({{"prompt_id", JsonValue(ap.command)},
                                              {"execution_generation", JsonValue(ap.generation)}}));
                    } else {
                        send_event("approval.request",
                                   object_of({{"kind", JsonValue("approval")},
                                              {"prompt_id", JsonValue(ap.prompt_id)},
                                              {"execution_generation", JsonValue(ap.generation)},
                                              {"command", JsonValue(ap.command)},
                                              {"description", JsonValue("dangerous")},
                                              {"choices", JsonValue(JsonValue::Array{
                                                   JsonValue("once"), JsonValue("deny")})}}));
                    }
                }
            }
            // Release check at loop TOP: the poll-timeout continue below
            // would otherwise skip it forever while the client is idle.
            if (completion_pending_ && released_.load()) {
                completion_pending_ = false;
                send_event("message.delta", object_of({{"text", JsonValue("The doctor ")}}));
                send_event("message.delta", object_of({{"text", JsonValue("is clean.")}}));
                send_event("message.complete",
                           object_of({{"text", JsonValue("The doctor is clean.")},
                                      {"status", JsonValue("complete")},
                                      {"admission_id", JsonValue(gated_admission_)}}));
            }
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
                    if (gated_.load() && !released_.load()) {
                        gated_admission_ = admission;
                        completion_pending_ = true;
                        continue;
                    }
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
                } else if (parsed->method == "session.stats") {
                    respond(parsed->id,
                            object_of({{"compression_count", JsonValue(0)}}));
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
    std::atomic<bool> gated_{false};
    std::atomic<bool> released_{false};
    struct ForeignComplete {
        std::string text;
        std::string admission;
        long long final_row_id = 0;
    };
    std::mutex foreign_mutex_;
    std::deque<ForeignComplete> foreign_queue_;
    struct ApprovalRequest {
        std::string prompt_id;
        long long generation = 0;
        std::string command;
    };
    std::deque<ApprovalRequest> approval_queue_;
    bool completion_pending_ = false; // run-thread only
    std::string gated_admission_;     // run-thread only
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
    // Owner 2026-12-29 scheme: the AGENT is instructed to stay under
    // 300 words; the relay cleaner no longer truncates at 300 — its
    // 2000-word bound is only a disaster backstop. The 484-word text
    // above therefore relays whole (cleaning only).
    require(cleaned.find("short version") == std::string::npos,
            "484-word reply relays whole (backstop far above)");
    require(cleaned.ends_with("What should we do next?"), "trailing question preserved");
    std::string medium;
    for (int i = 0; i < 20; ++i) {
        medium += "Sentence number one two three four five six seven eight nine ten eleven. ";
    }
    const std::string medium_cleaned = live_clean_spoken_reply(medium); // 260 words
    require(medium_cleaned.find("short version") == std::string::npos,
            "260-word reply relays whole");
    require(medium_cleaned.find("eleven.") != std::string::npos,
            "260-word reply keeps its tail");
    std::string huge;
    for (int i = 0; i < 170; ++i) {
        huge += "Sentence number one two three four five six seven eight nine ten eleven. ";
    }
    huge += "What should we do next?"; // ~2214 words: backstop engages
    const std::string huge_cleaned = live_clean_spoken_reply(huge);
    require(huge_cleaned.find("That's the short version.") != std::string::npos,
            ">2000-word reply hits the safety backstop");
    require(huge_cleaned.ends_with("What should we do next?"),
            "backstop preserves trailing question");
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
    config.live_store_dir = "/tmp/realmheart-live-store-test/live";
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
    controller.set_workspace_context("focused code on workspace 3; 4 windows open");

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
        // Owner 2026-12-28: complete-but-speakable replies (never
        // "concisely") + transcript/summary pointer for full context.
        if (context != nullptr) {
            const std::string& ctx = context->as_string();
            submit_shape = submit_shape &&
                           ctx.find("COMPLETELY") != std::string::npos &&
                           ctx.find("under 300 words") != std::string::npos &&
                           ctx.find("Desktop now: focused code on workspace 3") !=
                               std::string::npos &&
                           ctx.find("concisely") == std::string::npos &&
                           ctx.find("/tmp/realmheart-live-store-test/live/transcript.jsonl") !=
                               std::string::npos &&
                           ctx.find("summary.txt") != std::string::npos;
        }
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
    bool saw_immersive_relay = false;
    for (const auto& text : gemini_server.received()) {
        if (text.find("[Task result]") != std::string::npos &&
            text.find("doctor is clean") != std::string::npos) {
            saw_relay = true;
        }
        if (text.find("[Task result]") != std::string::npos &&
            text.find("do not announce") != std::string::npos) {
            saw_immersive_relay = true;
        }
    }
    require(saw_relay, "gemini server got [Task result] relay");
    require(saw_immersive_relay,
            "relay carries immersive no-announce instruction (owner 2026-12-29)");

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
    {
        // Eager rotation (owner 2026-12-28): the successor LIVE session
        // is bound immediately, before any new delegation.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        bool eager = false;
        while (std::chrono::steady_clock::now() < deadline && !eager) {
            int creates_now = 0;
            for (const auto& [method, params] : gateway.requests()) {
                (void)params;
                if (method == "session.create") {
                    ++creates_now;
                }
            }
            eager = creates_now >= 2;
            if (!eager) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        require(eager, "bridge rotation binds LIVE successor eagerly");
    }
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

    // Idle rotation (owner-hit 2026-12-31): New Session while no epoch
    // is live must still bind the LIVE successor eagerly — the widget
    // handler calls ensure_bridge_watch() + rotate_bridge_session()
    // with no delegation in flight. Regression guard for the
    // controller half of that contract (worker loop must drive the
    // pending rotation while idle, not wait for a delegation).
    {
        int creates_before = 0;
        for (const auto& [method, params] : gateway.requests()) {
            (void)params;
            if (method == "session.create") {
                ++creates_before;
            }
        }
        controller.ensure_bridge_watch();
        controller.rotate_bridge_session();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        bool idle_rotated = false;
        while (std::chrono::steady_clock::now() < deadline && !idle_rotated) {
            int creates_now = 0;
            bool saw_next = false;
            for (const auto& [method, params] : gateway.requests()) {
                if (method != "session.create") {
                    continue;
                }
                ++creates_now;
                const JsonValue* title = params.find("title");
                if (title != nullptr && title->as_string().ends_with("-2")) {
                    saw_next = true;
                }
            }
            idle_rotated = creates_now > creates_before && saw_next;
            if (!idle_rotated) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        require(idle_rotated, "idle rotation binds LIVE successor without a delegation");
        // Rotation primer (owner 2026-12-31): the fresh session must
        // receive the hidden initialization prompt so it surfaces in
        // Hermes with content; its marker reply is swallowed by the
        // controller (owned completion), never a delegation.
        const auto primer_deadline = std::chrono::steady_clock::now() +
                                     std::chrono::seconds(10);
        bool primer_seen = false;
        while (std::chrono::steady_clock::now() < primer_deadline && !primer_seen) {
            for (const auto& [method, params] : gateway.requests()) {
                if (method != "prompt.submit") {
                    continue;
                }
                const JsonValue* text = params.find("text");
                if (text != nullptr &&
                    text->as_string().find("NEW SESSION CREATED FOR LIVE DELEGATIONS") !=
                        std::string::npos) {
                    primer_seen = true;
                }
            }
            if (!primer_seen) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        require(primer_seen, "idle rotation submits the hidden session primer");
    }

    // Idle alert phrasing (owner-hit 2026-12-31): a hidden alert
    // submitted with NO live epoch must still reach the agent and
    // return as ProactiveAlertReady — the widget starts the epoch
    // only then, never at delivery time while the agent is working.
    {
        const int idle_alerts_before = count_kind(LiveControllerEvent::Kind::ProactiveAlertReady);
        controller.submit_hidden_alert("ALERT-IDLE check the server");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (count_kind(LiveControllerEvent::Kind::ProactiveAlertReady) <= idle_alerts_before &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        require(count_kind(LiveControllerEvent::Kind::ProactiveAlertReady) > idle_alerts_before,
                "idle hidden alert phrases without a live epoch");
        std::lock_guard<std::mutex> lock(events_mutex);
        const auto it = std::find_if(events.rbegin(), events.rend(), [](const LiveControllerEvent& e) {
            return e.kind == LiveControllerEvent::Kind::ProactiveAlertReady;
        });
        require(it != events.rend() && !it->text.empty() &&
                    it->request_text.find("ALERT-IDLE") != std::string::npos,
                "idle alert ready carries agent text + original alert");
        require(!controller.alert_in_flight(),
                "alert_in_flight clears when the ready reply lands");
    }

    controller.shutdown();
    ::unlink(live_pin.c_str());
    ::unlink((live_pin + ".lock").c_str());
    ::unlink((live_pin + ".tmp").c_str());
}

// Detached delegation (owner ask 2026-12-28): ending the live epoch
// (mute) while Hermes is still working must NOT cancel the task. The
// completion arrives afterwards as DelegationFinished for the widget
// to surface by the chosen method; nothing is relayed into Gemini.
void test_detached_delegation_survives_stop() {
    int gemini_fds[2];
    int gateway_fds[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, gemini_fds) == 0, "detached: gemini socketpair");
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, gateway_fds) == 0, "detached: gateway socketpair");
    FakeGeminiServer gemini_server(gemini_fds[1]);
    gemini_server.start();
    FakeGateway gateway(gateway_fds[1]);
    gateway.gate_completions();
    gateway.start();

    const std::string live_pin = "/tmp/realmheart-live-pin-detach-" +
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
    const auto gateway_cancel_count = [&]() {
        int n = 0;
        for (const auto& [method, params] : gateway.requests()) {
            (void)params;
            if (method == "prompt.cancel") {
                ++n;
            }
        }
        return n;
    };

    controller.start_epoch({});
    require(wait_for(LiveControllerEvent::Kind::LiveStarted), "detached: epoch started");
    controller.send_audio(std::vector<std::uint8_t>(3200, 0x10));
    require(wait_for(LiveControllerEvent::Kind::DelegationStarted, "check the doctor"),
            "detached: delegation running (gateway completion gated)");

    // Mute: epoch ends while Hermes still works.
    controller.stop_epoch();
    require(wait_for(LiveControllerEvent::Kind::LiveEnded), "detached: epoch ended");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    require(gateway_cancel_count() == 0, "detached: mute issued NO prompt.cancel");
    require(count_kind(LiveControllerEvent::Kind::DelegationCancelled) == 0,
            "detached: no DelegationCancelled on mute");
    require(count_kind(LiveControllerEvent::Kind::DelegationFinished) == 0,
            "detached: nothing finished before the gateway released");

    // Hermes finishes later: the result must surface as an event.
    gateway.release_completions();
    require(wait_for(LiveControllerEvent::Kind::DelegationFinished),
            "detached: late completion emits DelegationFinished");
    {
        std::lock_guard<std::mutex> lock(events_mutex);
        const auto ended_at = std::find_if(events.begin(), events.end(), [](const LiveControllerEvent& e) {
            return e.kind == LiveControllerEvent::Kind::LiveEnded;
        });
        const auto finished_at =
            std::find_if(events.begin(), events.end(), [](const LiveControllerEvent& e) {
                return e.kind == LiveControllerEvent::Kind::DelegationFinished;
            });
        require(ended_at != events.end() && finished_at != events.end() && ended_at < finished_at,
                "detached: result arrives AFTER epoch end");
        require(finished_at != events.end() &&
                    finished_at->request_text == "check the doctor" &&
                    finished_at->result_text.find("doctor is clean") != std::string::npos,
                "detached: finished event carries request + full result");
    }
    require(gateway_cancel_count() == 0, "detached: still no prompt.cancel after completion");
    bool relayed_to_gemini = false;
    for (const auto& text : gemini_server.received()) {
        if (text.find("[Task result]") != std::string::npos) {
            relayed_to_gemini = true;
        }
    }
    require(!relayed_to_gemini, "detached: dead epoch receives no [Task result] relay");

    controller.shutdown();
    ::unlink(live_pin.c_str());
    ::unlink((live_pin + ".lock").c_str());
    ::unlink((live_pin + ".tmp").c_str());
}

// Foreign LIVE finals (owner 2026-12-30): a final produced directly on
// the bound LIVE session — while the live model is speaking/idle, and
// while no epoch runs at all (widget closed) — must relay/surface, but
// duplicate and older finals must never speak again.
void test_foreign_live_finals_latest_only() {
    int gemini_fds[2];
    int gateway_fds[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, gemini_fds) == 0, "foreign: gemini socketpair");
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, gateway_fds) == 0, "foreign: gateway socketpair");
    FakeGeminiServer gemini_server(gemini_fds[1]);
    gemini_server.start();
    FakeGateway gateway(gateway_fds[1]);
    gateway.start();

    const std::string root = "/tmp/realmheart-live-foreign-" +
                             std::to_string(static_cast<long long>(::getpid()));
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    const std::string live_pin = root + "-pin.json";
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
    config.live_store_dir = root + "/live";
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
    const auto count_matching = [&](LiveControllerEvent::Kind kind, const std::string& text) {
        std::lock_guard<std::mutex> lock(events_mutex);
        int n = 0;
        for (const auto& event : events) {
            if (event.kind == kind && (text.empty() || event.text == text)) {
                ++n;
            }
        }
        return n;
    };
    const auto count_gemini = [&](const std::string& needle) {
        int n = 0;
        for (const auto& text : gemini_server.received()) {
            if (text.find(needle) != std::string::npos) {
                ++n;
            }
        }
        return n;
    };
    const auto wait_until = [&](const std::function<bool()>& predicate) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (std::chrono::steady_clock::now() < deadline) {
            if (predicate()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };

    controller.start_epoch({});
    require(wait_until([&] { return count_matching(LiveControllerEvent::Kind::LiveStarted, "") > 0; }),
            "foreign: epoch started");

    gateway.queue_foreign_complete("Foreign update one", "adm-f1", 100);
    require(wait_until([&] {
                return count_matching(LiveControllerEvent::Kind::OutputTranscription,
                                      "Foreign relayed.") >= 1;
            }),
            "foreign: active epoch relays latest final");
    require(count_gemini("[New message]") == 1, "foreign: exactly one spoken relay turn");
    require(count_gemini("Background update from your other session") >= 1,
            "foreign: silent context note injected");

    gateway.queue_foreign_complete("Foreign update one", "adm-f1", 100);
    gateway.queue_foreign_complete("Older foreign text", "adm-f0", 99);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    require(count_gemini("[New message]") == 1,
            "foreign: duplicate and older finals never re-speak");

    gateway.queue_foreign_complete("Foreign update two", "adm-f2", 101);
    require(wait_until([&] {
                return count_matching(LiveControllerEvent::Kind::OutputTranscription,
                                      "Foreign relayed.") >= 2;
            }),
            "foreign: strictly newer final relays again");

    controller.stop_epoch();
    require(wait_until([&] { return count_matching(LiveControllerEvent::Kind::LiveEnded, "") > 0; }),
            "foreign: epoch stopped");
    gateway.queue_foreign_complete("Foreign update three", "adm-f3", 102);
    require(wait_until([&] {
                return count_matching(LiveControllerEvent::Kind::ForeignLiveReply,
                                      "Foreign update three") >= 1;
            }),
            "foreign: closed epoch surfaces latest final to widget");
    gateway.queue_foreign_complete("Foreign update three", "adm-f3", 102);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    require(count_matching(LiveControllerEvent::Kind::ForeignLiveReply, "Foreign update three") == 1,
            "foreign: closed-epoch duplicate never re-surfaces");

    // Approvals on the LIVE session forward to the widget popup path.
    gateway.queue_approval_request("ap-live-1", 3, "rm -rf /tmp/live-x");
    require(wait_until([&] {
                return count_matching(LiveControllerEvent::Kind::ApprovalRequested, "") >= 1;
            }),
            "foreign: approval.request forwards as ApprovalRequested");
    {
        std::lock_guard<std::mutex> lock(events_mutex);
        const auto it = std::find_if(events.rbegin(), events.rend(), [](const LiveControllerEvent& e) {
            return e.kind == LiveControllerEvent::Kind::ApprovalRequested;
        });
        require(it != events.rend() && it->prompt_id == "ap-live-1" &&
                    it->execution_generation == 3 &&
                    it->command == "rm -rf /tmp/live-x" && it->choices.size() == 2,
                "foreign: approval event carries prompt fields");
    }

    controller.shutdown();
    std::filesystem::remove_all(root, ec);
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
    test_detached_delegation_survives_stop();
    test_foreign_live_finals_latest_only();
    std::cout << "LiveSessionController tests passed (" << checks << " checks, " << failures
              << " failures)\n";
    return failures == 0 ? 0 : 1;
}
