#include "services/companion/LiveProfileService.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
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

// --- Pure-helper tests -------------------------------------------------------

void test_source_paths_and_prompt() {
    const std::string home = "/tmp/realmheart-live-profile-home-" +
                             std::to_string(static_cast<long long>(::getpid()));
    std::error_code ec;
    std::filesystem::remove_all(home, ec);
    std::filesystem::create_directories(home + "/memories");
    { std::ofstream(home + "/SOUL.md") << "soul content"; }
    { std::ofstream(home + "/memories/USER.md") << "user content"; }
    const auto paths = live_profile_source_paths(home);
    require(paths.size() == 2, "only existing sources listed");
    require(paths[0].filename() == "SOUL.md", "SOUL first");
    require(paths[1].filename() == "USER.md", "USER.md from memories/");

    const std::vector<std::pair<std::filesystem::path, std::string>> sources = {
        {paths[0], "soul content with SECRET-KEY-VALUE inside"},
        {paths[1], "user content"},
    };
    const std::string prompt = build_live_profile_prompt(sources);
    require(prompt.find("=== SOUL.md ===") != std::string::npos, "prompt sections sources");
    require(prompt.find("Never include credentials") != std::string::npos,
            "prompt forbids credential inclusion");
    require(prompt.find("Leave the whole line out") != std::string::npos,
            "prompt drops credential lines entirely");
    require(prompt.find("IDENTITY:") != std::string::npos &&
                prompt.find("PERSONALITY:") != std::string::npos &&
                prompt.find("ABOUT THE USER:") != std::string::npos &&
                prompt.find("ONGOING WORK:") != std::string::npos &&
                prompt.find("CONVERSATION PREFERENCES:") != std::string::npos,
            "prompt requires the five sections");
    require(prompt.find("hands real work to you, the main agent") != std::string::npos,
            "prompt scopes profile to conversation-only live model");
    require(prompt.find("No guessing or gap-filling") != std::string::npos,
            "prompt forbids inference");
    require(prompt.find("SOUL.md wins") != std::string::npos,
            "prompt carries conflict rules");
    require(prompt.find("memories/USER.md") != std::string::npos,
            "prompt names source files");
    require(prompt.find("soul content") != std::string::npos, "prompt carries source text");
    std::filesystem::remove_all(home, ec);
}

// --- Fake gateway harness (adapted from LiveSessionControllerTests) ----------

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
            if (::poll(&pfd, 1, 100) == 0) {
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
        if (::poll(&pfd, 1, timeout_ms) == 0) {
            return std::nullopt;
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

class FakeGateway {
public:
    FakeGateway(int fd, std::string reply) : reply_(std::move(reply)), fd_(fd) {}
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
                    send_event("message.delta", object_of({{"text", JsonValue(reply_)}}));
                    send_event("message.complete",
                               object_of({{"text", JsonValue(reply_)},
                                          {"status", JsonValue("complete")},
                                          {"admission_id", JsonValue(admission)}}));
                } else if (parsed->method == "prompt.cancel") {
                    respond(parsed->id, object_of({{"status", JsonValue("started")}}));
                } else if (parsed->method == "session.mutate") {
                    respond(parsed->id, object_of({{"status", JsonValue("ok")}}));
                } else if (parsed->method == "ping") {
                    respond(parsed->id, object_of({{"pong", JsonValue(true)}}));
                }
            }
            if (decoder.error() || assembler.error()) {
                return;
            }
        }
    }
    std::string reply_;
    int fd_ = -1;
    bool stop_ = false;
    std::thread thread_;
    std::mutex mutex_;
    std::vector<std::pair<std::string, JsonValue>> requests_;
};

void test_runner_roundtrip() {
    const std::string base = "/tmp/realmheart-live-profile-test-" +
                             std::to_string(static_cast<long long>(::getpid()));
    const std::string home = base + "-home";
    const std::string dir = base + "-store";
    std::error_code ec;
    std::filesystem::remove_all(base + "-home", ec);
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(home + "/memories");
    { std::ofstream(home + "/SOUL.md") << "owner likes clean configs."; }
    { std::ofstream(home + "/IDENTITY.md") << "Assistant name: Assistant."; }
    { std::ofstream(home + "/memories/USER.md") << "CS student, IST."; }
    const std::vector<std::filesystem::path> sources = live_profile_source_paths(home);
    require(sources.size() == 3, "three sources discovered");

    std::string long_reply;
    for (int i = 0; i < 500; ++i) {
        long_reply += "Profile fact number " + std::to_string(i) +
                      " about the user and his preferences here. ";
    }

    int fds[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "gateway socketpair");
    FakeGateway gateway(fds[1], long_reply);
    gateway.start();
    const int client_fd = fds[0];

    BridgeConfig config;
    config.ws_url_override = "ws://127.0.0.1:9/api/ws";
    config.subprotocols_override = {"hermes-gateway-v1", "hermes-gateway-ticket.TEST"};
    config.rpc_timeout_ms = 5000;
    config.attach_timeout_ms = 5000;
    config.transport_factory = [client_fd](const std::string&, int, std::string&) {
        return std::unique_ptr<ByteStream>(new FdByteStream(client_fd));
    };

    LiveMemoryStore store(dir);
    require(store.profile_stale(sources), "missing profile is stale");

    std::mutex mutex;
    LiveProfileOutcome outcome;
    bool done = false;
    LiveProfileJob::run_async(dir, sources, config, [&](LiveProfileOutcome o) {
        std::lock_guard<std::mutex> lock(mutex);
        outcome = std::move(o);
        done = true;
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (done) {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    {
        std::lock_guard<std::mutex> lock(mutex);
        require(done, "runner finished");
        require(outcome.ok, "runner ok: " + outcome.detail);
    }

    const auto profile = store.read_profile();
    require(profile.has_value(), "profile readable after run");
    if (profile.has_value()) {
        require(live_estimate_tokens(*profile) <= kLiveProfileMaxTokens,
                "profile within the 3000-token cap (N-03)");
        require(!profile->starts_with("You are the voice of the user's assistant."),
                "profile body has no snippet (snippet lives in persona)");
        require(profile->find("Profile fact number 0") != std::string::npos,
                "profile carries distilled text");
    }
    require(!store.profile_stale(sources), "fresh profile not stale");

    bool pin_left = false;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        if (entry.path().filename().string().starts_with("profile-session-pin-")) {
            pin_left = true;
        }
    }
    require(!pin_left, "throwaway pin removed");

    { std::ofstream(home + "/SOUL.md") << "changed soul content"; }
    require(store.profile_stale(sources), "changed source marks profile stale");

    std::filesystem::remove_all(home, ec);
    std::filesystem::remove_all(dir, ec);
}

} // namespace

int main() {
    ::signal(SIGPIPE, SIG_IGN);
    test_source_paths_and_prompt();
    test_runner_roundtrip();
    std::cout << checks << " checks, " << failures << " failures\n";
    return failures == 0 ? 0 : 1;
}
