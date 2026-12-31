#include "services/companion/SessionBridge.hpp"

#include <gio/gio.h>
#include <glib.h>
#include <poll.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

extern char** environ;

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <thread>
#include <utility>

namespace realmheart::services::companion {
namespace {

// --- Production byte transport (GSocket TCP, poll-based reads) ---

class GSocketByteStream final : public ByteStream {
public:
    explicit GSocketByteStream(GSocketConnection* connection)
        : connection_(connection) {
        GSocket* socket = g_socket_connection_get_socket(connection);
        // Writes poll for POLLOUT under a deadline instead of blocking forever.
        g_socket_set_blocking(socket, FALSE);
        // L-23: worker I/O runs on an owned dup() of the socket fd,
        // held via shared_ptr. An in-flight poll/send/recv keeps the
        // fd number valid until it finishes even when interrupt()
        // closes the transport from another thread; only the
        // GSocketConnection's own fd is released by unref. (The old
        // cached raw fd_ could be closed under the worker and the
        // number recycled by an unrelated open — cross-talk class.)
        const int raw_fd = g_socket_get_fd(socket);
        int owned_fd = ::fcntl(raw_fd, F_DUPFD_CLOEXEC, 0);
        const bool owned = owned_fd >= 0;
        if (!owned) {
            owned_fd = raw_fd; // dup failed (EMFILE): unowned fallback
        }
        fd_holder_ = std::shared_ptr<int>(new int(owned_fd), [owned](int* p) {
            if (owned && *p >= 0) {
                ::close(*p);
            }
            delete p;
        });
    }

    ~GSocketByteStream() override { close(); }

    void set_write_timeout_ms(int timeout_ms) override { write_timeout_ms_ = timeout_ms; }

    bool write_all(const std::uint8_t* data, std::size_t len, std::string& error) override {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(write_timeout_ms_);
        std::size_t sent = 0;
        while (sent < len) {
            if (std::chrono::steady_clock::now() >= deadline) {
                error = "write timed out";
                return false;
            }
            // L-23: snapshot per iteration — the holder copy keeps
            // this fd number valid for the whole poll+send below.
            const std::shared_ptr<int> holder = fd_snapshot();
            if (!holder || *holder < 0) {
                error = "transport closed";
                return false;
            }
            const int fd = *holder;
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLOUT;
            int ready = 0;
            do {
                ready = ::poll(&pfd, 1, 100);
            } while (ready < 0 && errno == EINTR);
            if (ready < 0) {
                error = std::string("poll failed: ") + std::strerror(errno);
                return false;
            }
            if (ready == 0) {
                if (std::chrono::steady_clock::now() >= deadline) {
                    error = "write timed out";
                    return false;
                }
                continue;
            }
            const ssize_t n = ::send(fd, data + sent, len - sent, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                    continue;
                }
                error = std::string("send failed: ") + std::strerror(errno);
                return false;
            }
            if (n == 0) {
                error = "send returned 0";
                return false;
            }
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }

    std::optional<std::vector<std::uint8_t>> read_some(int timeout_ms) override {
        // L-23: snapshot keeps the fd valid for this poll+recv even
        // if interrupt() closes the transport concurrently.
        const std::shared_ptr<int> holder = fd_snapshot();
        if (!holder || *holder < 0) {
            return std::vector<std::uint8_t>{}; // closed: EOF
        }
        const int fd = *holder;
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        int ready = 0;
        do {
            ready = ::poll(&pfd, 1, timeout_ms);
        } while (ready < 0 && errno == EINTR);
        if (ready < 0) {
            return std::vector<std::uint8_t>{}; // poll error (e.g. interrupt-closed fd) is EOF, not timeout
        }
        if (ready == 0) {
            return std::nullopt; // timeout
        }
        if ((pfd.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) == 0) {
            return std::nullopt;
        }
        std::vector<std::uint8_t> buffer(65536);
        const ssize_t n = ::recv(fd, buffer.data(), buffer.size(), 0);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                return std::nullopt;
            }
            return std::vector<std::uint8_t>{}; // read error surfaces as EOF
        }
        buffer.resize(static_cast<std::size_t>(n));
        return buffer;
    }

    void close() override {
        // L-23: null the member under the mutex (new snapshots see
        // closed), shutdown() to wake any poll blocked on another
        // thread, then release the connection. Our local holder
        // copy — and any in-flight op's copy — keeps the dup fd
        // number valid until the last user drops it.
        std::shared_ptr<int> holder;
        {
            std::lock_guard<std::mutex> lock(fd_mutex_);
            holder = std::move(fd_holder_);
            fd_holder_ = nullptr;
        }
        if (holder && *holder >= 0) {
            ::shutdown(*holder, SHUT_RDWR);
        }
        if (connection_ != nullptr) {
            g_object_unref(connection_);
            connection_ = nullptr;
        }
    }

private:
    // connection_ is touched only from ctor/close/destructor, which
    // SessionBridge serialises via transport_mutex_; worker I/O
    // threads never read it (they snapshot fd_holder_ under fd_mutex_).
    [[nodiscard]] std::shared_ptr<int> fd_snapshot() const {
        std::lock_guard<std::mutex> lock(fd_mutex_);
        return fd_holder_;
    }

    GSocketConnection* connection_ = nullptr;
    mutable std::mutex fd_mutex_;
    std::shared_ptr<int> fd_holder_;
    int write_timeout_ms_ = 10000;
};

std::unique_ptr<ByteStream> make_gsocket_transport(const std::string& host, int port, std::string& error) {
    GSocketClient* client = g_socket_client_new();
    g_socket_client_set_timeout(client, 10);
    GSocketConnectable* address = g_network_address_new(host.c_str(), static_cast<guint>(port));
    GError* gerror = nullptr;
    GSocketConnection* connection = g_socket_client_connect(client, address, nullptr, &gerror);
    g_object_unref(address);
    g_object_unref(client);
    if (connection == nullptr) {
        error = gerror != nullptr ? gerror->message : "socket connect failed";
        if (gerror != nullptr) {
            g_error_free(gerror);
        }
        return nullptr;
    }
    return std::make_unique<GSocketByteStream>(connection);
}

std::array<std::uint8_t, 4> random_mask() {
    std::array<std::uint8_t, 4> mask{};
    for (auto& byte : mask) {
        byte = static_cast<std::uint8_t>(g_random_int() & 0xFF);
    }
    return mask;
}

bool write_all_transport(ByteStream& transport, const std::string& data, std::string& error) {
    return transport.write_all(reinterpret_cast<const std::uint8_t*>(data.data()), data.size(), error);
}

std::string unique_request_id(const char* prefix) {
    // The gateway derives the session id deterministically from
    // (profile, subject, request_id) for create-retry dedupe: a reused
    // request_id resurrects the previous (possibly deleted) session and
    // resume then refuses not_found. Random per attempt, always.
    const auto hi = static_cast<std::uint64_t>(static_cast<std::uint32_t>(g_random_int()));
    const auto lo = static_cast<std::uint64_t>(static_cast<std::uint32_t>(g_random_int()));
    return std::string(prefix) + std::to_string((hi << 32) | lo);
}

std::string json_string_field(const JsonValue& object, const char* key) {
    const JsonValue* field = object.find(key);
    return field != nullptr ? field->as_string() : std::string{};
}

long long json_long_field(const JsonValue& object, const char* key, long long fallback = 0) {
    const JsonValue* field = object.find(key);
    return field != nullptr && field->is_number() ? field->as_int(fallback) : fallback;
}

// Durable final-assistant row address on message.complete payloads:
// persisted_turn.final_assistant_row_id (current gateway contract),
// with direct row fields as older-shape fallbacks.
long long final_row_id_of(const JsonValue& body) {
    if (!body.is_object()) {
        return 0;
    }
    if (const JsonValue* persisted = body.find("persisted_turn");
        persisted != nullptr && persisted->is_object()) {
        const long long row = json_long_field(*persisted, "final_assistant_row_id", 0);
        if (row > 0) {
            return row;
        }
    }
    for (const char* key : {"final_assistant_row_id", "_row_id", "row_id", "message_id"}) {
        const long long row = json_long_field(body, key, 0);
        if (row > 0) {
            return row;
        }
    }
    return 0;
}

// Committed user-row address of the turn (persisted_turn.user_row_id):
// the exact rewind target, available even on interrupted completions.
long long user_row_id_of(const JsonValue& body) {
    if (!body.is_object()) {
        return 0;
    }
    if (const JsonValue* persisted = body.find("persisted_turn");
        persisted != nullptr && persisted->is_object()) {
        const long long row = json_long_field(*persisted, "user_row_id", 0);
        if (row > 0) {
            return row;
        }
    }
    for (const char* key : {"user_row_id", "_user_row_id"}) {
        const long long row = json_long_field(body, key, 0);
        if (row > 0) {
            return row;
        }
    }
    return 0;
}

} // namespace

SessionBridge::SessionBridge(BridgeConfig config, EventCallback callback)
    : config_(std::move(config)), callback_(std::move(callback)) {
    std::random_device device;
    std::mt19937_64 rng((static_cast<std::uint64_t>(device()) << 32) ^ device() ^
                        static_cast<std::uint64_t>(::getpid()));
    char buffer[17];
    std::snprintf(buffer, sizeof(buffer), "%016llx",
                  static_cast<unsigned long long>(rng()));
    submission_suffix_ = buffer;
}

SessionBridge::~SessionBridge() { disconnect(); }

bool SessionBridge::run_attach(std::string& url, std::vector<std::string>& subprotocols, std::string& error) {
    gchar* program = nullptr;
    if (config_.hermes_binary.empty()) {
        program = g_find_program_in_path("hermes");
    } else {
        program = g_strdup(config_.hermes_binary.c_str());
    }
    if (program == nullptr) {
        error = "hermes binary not found in PATH";
        return false;
    }

    // Synchronous spawn in its own process group: killpg on timeout/interrupt
    // reaches grandchildren holding stdout (no async-callback lifetime to
    // leak, unlike the GLib async path this replaces).
    int pipe_fds[2] = {-1, -1};
    if (::pipe2(pipe_fds, O_CLOEXEC) != 0) {
        error = std::string("attach pipe failed: ") + std::strerror(errno);
        g_free(program);
        return false;
    }
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pipe_fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addclose(&actions, pipe_fds[0]);
    posix_spawn_file_actions_addclose(&actions, pipe_fds[1]);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);
    char* const spawn_argv[] = {program, const_cast<char*>("gateway"), const_cast<char*>("attach"),
                                const_cast<char*>("--json"), nullptr};
    pid_t pid = -1;
    const int spawn_rc = ::posix_spawn(&pid, program, &actions, &attr, spawn_argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    g_free(program);
    ::close(pipe_fds[1]);
    if (spawn_rc != 0) {
        ::close(pipe_fds[0]);
        error = std::string("failed to launch hermes gateway attach: ") + std::strerror(spawn_rc);
        return false;
    }

    const int out_fd = pipe_fds[0];
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(config_.attach_timeout_ms);
    std::string output;
    bool timed_out = false;
    bool interrupted = false;
    bool saw_eof = false;
    while (!saw_eof) {
        if (interrupt_requested_.load()) {
            interrupted = true;
            break;
        }
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   deadline - std::chrono::steady_clock::now())
                                   .count();
        if (remaining <= 0) {
            timed_out = true;
            break;
        }
        pollfd pfd{};
        pfd.fd = out_fd;
        pfd.events = POLLIN;
        const int ready = ::poll(&pfd, 1, static_cast<int>(std::min<long long>(remaining, 100)));
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready <= 0) {
            continue;
        }
        char buffer[8192];
        const ssize_t n = ::read(out_fd, buffer, sizeof(buffer));
        if (n == 0) {
            saw_eof = true;
            break;
        }
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (output.size() + static_cast<std::size_t>(n) > 256 * 1024) {
            timed_out = true; // oversized attach output is a failure either way
            error = "gateway attach output exceeds size cap";
            break;
        }
        output.append(buffer, static_cast<std::size_t>(n));
    }
    if (timed_out || interrupted) {
        ::kill(-pid, SIGKILL); // whole process group, grandchildren included
    }
    ::close(out_fd);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    const int exit_status = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (interrupted) {
        error = "gateway attach interrupted";
        return false;
    }
    if (timed_out && error.empty()) {
        error = "hermes gateway attach timed out";
        return false;
    }
    const auto payload = JsonValue::parse(output);
    if (!payload.has_value() || !payload->is_object()) {
        error = "gateway attach returned unparseable output (exit " + std::to_string(exit_status) + ")";
        return false;
    }
    if (json_string_field(*payload, "state") != "ready") {
        std::string detail = json_string_field(*payload, "message");
        const std::string reason = json_string_field(*payload, "reason_code");
        if (detail.empty()) {
            detail = json_string_field(*payload, "state");
        }
        if (!reason.empty()) {
            detail += " (" + reason + ")";
        }
        error = "gateway attach refused: " + detail;
        return false;
    }
    url = json_string_field(*payload, "url");
    if (url.empty()) {
        error = "gateway attach returned no url";
        return false;
    }
    subprotocols.clear();
    if (const JsonValue* protocols = payload->find("protocols");
        protocols != nullptr && protocols->as_array() != nullptr) {
        for (const JsonValue& item : *protocols->as_array()) {
            subprotocols.push_back(item.as_string());
        }
    }
    if (subprotocols.empty()) {
        const std::string protocol = json_string_field(*payload, "protocol");
        const std::string ticket = json_string_field(*payload, "ticket");
        if (!protocol.empty()) {
            subprotocols.push_back(protocol);
        }
        if (!ticket.empty()) {
            subprotocols.push_back("hermes-gateway-ticket." + ticket);
        }
    }
    return true;
}

bool SessionBridge::resolve_endpoint(std::string& url, std::vector<std::string>& subprotocols,
                                     std::string& error) {
    if (!config_.ws_url_override.empty()) {
        url = config_.ws_url_override;
        subprotocols = config_.subprotocols_override;
        return true;
    }
    return run_attach(url, subprotocols, error);
}

bool SessionBridge::connect(std::string& error) {
    CallGuard guard(this);
    interrupt_requested_.store(false);
    disconnect();
    transport_dead_ = false;

    std::string url;
    std::vector<std::string> subprotocols;
    if (!resolve_endpoint(url, subprotocols, error)) {
        last_error_ = error;
        return false;
    }
    const auto parsed_url = parse_ws_url(url);
    if (!parsed_url.has_value()) {
        error = "unparseable gateway url";
        last_error_ = error;
        return false;
    }
    const auto is_loopback_quad = [](const std::string& host) {
        // Strict dotted-quad in 127.0.0.0/8 only. DNS names (including
        // "localhost" and "127.*"-looking names) are never trusted for
        // plaintext: the resolver would decide where the ticket goes.
        int octets = 0;
        int first_octet = -1;
        std::size_t pos = 0;
        while (pos <= host.size()) {
            const std::size_t dot = host.find('.', pos);
            const std::string part =
                host.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
            if (part.empty() || part.size() > 3) {
                return false;
            }
            int value = 0;
            for (const char c : part) {
                if (c < '0' || c > '9') {
                    return false;
                }
                value = value * 10 + (c - '0');
            }
            if (value > 255) {
                return false;
            }
            if (octets == 0) {
                first_octet = value;
            }
            ++octets;
            if (dot == std::string::npos) {
                break;
            }
            pos = dot + 1;
        }
        return octets == 4 && first_octet == 127;
    };
    const bool loopback = is_loopback_quad(parsed_url->host) || parsed_url->host == "::1";
    if (parsed_url->secure) {
        error = "wss gateway endpoints are not supported in v1";
        last_error_ = error;
        return false;
    }
    if (!loopback) {
        // The ticket travels as a subprotocol and prompts are plaintext:
        // both are only ever sent to a loopback gateway in v1.
        error = "plaintext ws to a non-loopback endpoint is refused in v1";
        last_error_ = error;
        return false;
    }

    std::unique_ptr<ByteStream> created = config_.transport_factory
                                              ? config_.transport_factory(parsed_url->host, parsed_url->port, error)
                                              : make_gsocket_transport(parsed_url->host, parsed_url->port, error);
    if (!created) {
        last_error_ = error;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(transport_mutex_);
        transport_ = std::move(created);
    }
    transport_->set_write_timeout_ms(config_.rpc_timeout_ms);

    if (!dial_and_handshake(*parsed_url, subprotocols, error)) {
        last_error_ = error;
        disconnect();
        return false;
    }
    handshake_done_ = true;

    // The gateway's first frame is the gateway.ready event; consume it (and
    // anything dispatched ahead of it) before declaring connected.
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(config_.rpc_timeout_ms);
    {
        CallGuard guard(this);
        while (!saw_ready_ && std::chrono::steady_clock::now() < deadline) {
            std::string message;
            if (!read_message(100, message)) {
                if (transport_dead_) {
                    break;
                }
                continue;
            }
            dispatch_message(message);
        }
    }
    if (!saw_ready_) {
        error = transport_dead_ ? last_error_ : "gateway.ready frame not received";
        last_error_ = error;
        disconnect();
        return false;
    }
    return true;
}

bool SessionBridge::dial_and_handshake(const WsUrl& url, const std::vector<std::string>& subprotocols,
                                       std::string& error) {
    std::array<std::uint8_t, 16> nonce{};
    for (auto& byte : nonce) {
        byte = static_cast<std::uint8_t>(g_random_int() & 0xFF);
    }
    const std::string key = websocket_key_from_bytes(nonce);

    HandshakeRequestInput input;
    input.host = url.host;
    input.port = url.port;
    input.path = url.path;
    input.subprotocols = subprotocols;
    input.key_base64 = key;
    const std::string request = build_handshake_request(input);
    if (request.empty()) {
        error = "invalid handshake fields";
        return false;
    }
    if (!write_all_transport(*transport_, request, error)) {
        return false;
    }

    std::string buffer;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(config_.rpc_timeout_ms);
    while (buffer.find("\r\n\r\n") == std::string::npos) {
        if (std::chrono::steady_clock::now() >= deadline) {
            error = "handshake timed out";
            return false;
        }
        const auto chunk = transport_->read_some(250);
        if (!chunk.has_value()) {
            continue;
        }
        if (chunk->empty()) {
            error = "transport closed during handshake";
            return false;
        }
        buffer.append(reinterpret_cast<const char*>(chunk->data()), chunk->size());
        if (buffer.size() > 65536) {
            error = "handshake response too large";
            return false;
        }
    }

    const HandshakeResponse response = parse_handshake_response(buffer);
    if (!response.upgrade_ok) {
        error = "handshake refused (status " + std::to_string(response.status) + ")";
        return false;
    }
    if (response.accept != websocket_accept_key(key)) {
        error = "handshake accept mismatch";
        return false;
    }
    if (!response.subprotocol.empty()) {
        const bool offered = std::find(subprotocols.begin(), subprotocols.end(), response.subprotocol) !=
                             subprotocols.end();
        const bool is_ticket = response.subprotocol.starts_with("hermes-gateway-ticket.");
        if (!offered || is_ticket) {
            error = "handshake selected an unacceptable subprotocol";
            return false;
        }
    }
    if (response.header_bytes < buffer.size()) {
        decoder_.feed(reinterpret_cast<const std::uint8_t*>(buffer.data()) + response.header_bytes,
                      buffer.size() - response.header_bytes);
    }
    return true;
}

void SessionBridge::disconnect() {
    CallGuard guard(this);
    {
        std::lock_guard<std::mutex> lock(transport_mutex_);
        if (transport_) {
            transport_->close();
            transport_.reset();
        }
    }
    decoder_ = WsDecoder{};
    assembler_ = WsMessageAssembler{};
    handshake_done_ = false;
    saw_ready_ = false;
    transport_dead_ = false;
    outstanding_token_.clear();
        outstanding_hidden_ = false;
    outstanding_admission_.clear();
    session_id_.clear();
    session_revision_ = 0;
    session_generation_ = 0;
    settled_admission_.clear();
    pending_events_.clear();
    next_rpc_id_ = 1;
}

bool SessionBridge::send_text_frame(const std::string& text, std::string& error) {
    if (!transport_) {
        error = "not connected";
        return false;
    }
    const auto frame = encode_ws_frame(true, kWsText, std::string_view(text), random_mask());
    return transport_->write_all(frame.data(), frame.size(), error);
}

bool SessionBridge::read_message(int timeout_ms, std::string& out) {
    if (!transport_ || transport_dead_) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (decoder_.error()) {
            last_error_ = decoder_.error_message();
            transport_dead_ = true;
            return false;
        }
        while (auto frame = decoder_.next_frame()) {
            if (frame->opcode == kWsPing) {
                std::string error;
                const auto pong = encode_ws_frame(true, kWsPong, frame->payload.data(),
                                                  frame->payload.size(), random_mask());
                transport_->write_all(pong.data(), pong.size(), error);
                continue;
            }
            if (frame->opcode == kWsPong) {
                continue;
            }
            if (frame->opcode == kWsClose) {
                // Answer with a Close echo before tearing down (RFC 6455 §5.5.1).
                const auto echo = encode_ws_frame(true, kWsClose, frame->payload.data(),
                                                  frame->payload.size(), random_mask());
                std::string ignored;
                transport_->write_all(echo.data(), echo.size(), ignored);
                last_error_ = "gateway closed the connection";
                transport_dead_ = true;
                return false;
            }
            if (auto message = assembler_.feed(*frame)) {
                out.assign(message->payload.begin(), message->payload.end());
                return true;
            }
            if (assembler_.error()) {
                last_error_ = assembler_.error_message();
                transport_dead_ = true;
                return false;
            }
        }
        const long long remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        deadline - std::chrono::steady_clock::now())
                                        .count();
        if (remaining <= 0) {
            break;
        }
        const auto chunk = transport_->read_some(static_cast<int>(std::min<long long>(remaining, 100)));
        if (!chunk.has_value()) {
            continue;
        }
        if (chunk->empty()) {
            last_error_ = "transport closed by peer";
            transport_dead_ = true;
            return false;
        }
        decoder_.feed(chunk->data(), chunk->size());
    }
    return false;
}

void SessionBridge::dispatch_message(const std::string& text) {
    const auto parsed = parse_rpc_message(text);
    if (!parsed.has_value()) {
        return;
    }
    if (parsed->is_response) {
        return; // stray responses outside rpc_call's wait are dropped (single-flight calls)
    }
    if (parsed->method == "event") {
        handle_event_frame(*parsed);
    }
}

void SessionBridge::enter_call() {
    ++call_depth_;
}

void SessionBridge::leave_call() {
    if (--call_depth_ <= 0) {
        call_depth_ = 0;
        flush_events();
    }
}

void SessionBridge::queue_event(BridgeEvent event) {
    pending_events_.push_back(std::move(event));
}

void SessionBridge::flush_events() {
    if (flushing_events_) {
        return; // outer flush loop keeps draining, including reentrant queues
    }
    if (!callback_) {
        pending_events_.clear();
        return;
    }
    flushing_events_ = true;
    while (!pending_events_.empty()) {
        BridgeEvent event = std::move(pending_events_.front());
        pending_events_.pop_front();
        callback_(event);
    }
    flushing_events_ = false;
}

void SessionBridge::handle_event_frame(const RpcMessage& message) {
    const JsonValue& params = message.params;
    const std::string type = json_string_field(params, "type");
    const JsonValue* payload =
        params.is_object() ? params.find("payload") : nullptr;
    const JsonValue empty;
    const JsonValue& body = payload != nullptr ? *payload : empty;
    // Gateway identity stamps (foreign-final watermark inputs).
    const std::string event_session_id = json_string_field(params, "session_id");
    const std::string event_replay_epoch = json_string_field(params, "replay_epoch");
    const long long event_seq = json_long_field(params, "seq", -1);
    const std::string payload_admission = json_string_field(body, "admission_id");
    const long long payload_final_row_id = final_row_id_of(body);
    const long long payload_user_row_id = user_row_id_of(body);
    const auto stamp_identity = [&](BridgeEvent& event) {
        event.session_id = event_session_id;
        event.replay_epoch = event_replay_epoch;
        event.seq = event_seq;
        event.admission_id = payload_admission;
        event.final_row_id = payload_final_row_id;
        event.user_row_id = payload_user_row_id;
    };

    if (type == "gateway.ready") {
        saw_ready_ = true;
        return;
    }
    // Approval control events are viewer-global (any session's prompt
    // may be answered by an attached viewer), so they bypass the
    // bound-session filter below. Payload shape mirrors Hermes'
    // PendingControls.register prompt projection.
    if (type == "approval.request" || type == "approval.settled") {
        BridgeEvent event;
        event.kind = type == "approval.request" ? BridgeEvent::Kind::ApprovalRequested
                                                : BridgeEvent::Kind::ApprovalSettled;
        stamp_identity(event);
        event.prompt_id = json_string_field(body, "prompt_id");
        event.execution_generation = json_long_field(body, "execution_generation", 0);
        if (event.kind == BridgeEvent::Kind::ApprovalRequested) {
            event.command = json_string_field(body, "command");
            event.description = json_string_field(body, "description");
            event.approval_kind = json_string_field(body, "approval_kind");
            event.why = json_string_field(body, "why");
            if (const JsonValue* choices = body.find("choices");
                choices != nullptr && choices->as_array() != nullptr) {
                for (const JsonValue& item : *choices->as_array()) {
                    if (item.is_string()) {
                        event.choices.push_back(item.as_string());
                    }
                }
            }
            if (const JsonValue* jobs = body.find("jobs");
                jobs != nullptr && jobs->as_array() != nullptr) {
                for (const JsonValue& job : *jobs->as_array()) {
                    if (!job.is_object()) {
                        continue;
                    }
                    event.job_indexes.push_back(json_long_field(job, "index", 0));
                    std::string summary = json_string_field(job, "name");
                    const std::string detail = json_string_field(job, "summary");
                    if (!detail.empty()) {
                        summary += summary.empty() ? detail : " — " + detail;
                    }
                    event.job_summaries.push_back(summary);
                }
            }
            if (const JsonValue* timeout = body.find("timeout_s");
                timeout != nullptr && timeout->is_number()) {
                event.timeout_s = timeout->as_number();
            }
            if (const JsonValue* deadline = body.find("deadline_at");
                deadline != nullptr && deadline->is_number()) {
                event.deadline_at = deadline->as_number();
            }
        }
        queue_event(std::move(event));
        return;
    }
    // Correlate by bound session when the envelope carries one (the gateway
    // stamps session_id on session events): foreign-session events drop.
    if (const JsonValue* sid = params.is_object() ? params.find("session_id") : nullptr;
        sid != nullptr && sid->is_string() && !session_id_.empty() &&
        sid->as_string() != session_id_) {
        return;
    }
    // Correlate by admission when the payload carries one: a stale turn's
    // late delta/completion must neither stamp nor clear the live turn.
    // Settled admissions stay tombstoned (even during the next turn's RPC
    // window, before its admission is assigned) so late completions drop.
    if (const JsonValue* admission = body.is_object() ? body.find("admission_id") : nullptr;
        admission != nullptr && admission->is_string()) {
        const std::string admission_id = admission->as_string();
        const bool stale_settled = !settled_admission_.empty() && admission_id == settled_admission_ &&
                                   admission_id != outstanding_admission_;
        const bool mismatches_live = !outstanding_admission_.empty() &&
                                     admission_id != outstanding_admission_;
        if (stale_settled || mismatches_live) {
            return;
        }
    }
    if (type == "message.delta") {
        const JsonValue* text = body.is_object() ? body.find("text") : nullptr;
        if (text == nullptr || !text->is_string()) {
            return; // null text = segment boundary; nothing to render as a delta
        }
        BridgeEvent event;
        event.kind = BridgeEvent::Kind::ReplyDelta;
        event.core_token = outstanding_token_;
        event.hidden = outstanding_hidden_;
        event.text = text->as_string();
        stamp_identity(event);
        if (event.admission_id.empty()) {
            event.admission_id = outstanding_admission_;
        }
        queue_event(std::move(event));
        return;
    }
    if (type == "message.complete") {
        BridgeEvent event;
        event.kind = BridgeEvent::Kind::ReplyCompleted;
        event.core_token = outstanding_token_;
        event.hidden = outstanding_hidden_;
        stamp_identity(event);
        if (event.admission_id.empty()) {
            event.admission_id = outstanding_admission_;
        }
        if (const JsonValue* text = body.is_object() ? body.find("text") : nullptr) {
            event.text = text->is_string() ? text->as_string() : text->dump();
        }
        event.status = json_string_field(body, "status");
        if (event.status.empty()) {
            // Queued-admission cancellations publish outcome only, no status.
            const std::string outcome = json_string_field(body, "outcome");
            const JsonValue* error_field = body.is_object() ? body.find("error") : nullptr;
            if (outcome == "cancelled") {
                event.status = "interrupted";
            } else if (outcome == "error" || (error_field != nullptr && !error_field->is_null())) {
                event.status = "error";
            } else {
                event.status = "complete";
            }
        }
        if (const JsonValue* usage = body.is_object() ? body.find("usage") : nullptr;
            usage != nullptr && usage->is_object()) {
            if (const JsonValue* compressions = usage->find("compressions")) {
                event.compressions = compressions->as_int(-1);
            } else if (const JsonValue* count = usage->find("compression_count")) {
                event.compressions = count->as_int(-1);
            }
        }
        if (!outstanding_admission_.empty()) {
            settled_admission_ = outstanding_admission_;
        }
        outstanding_token_.clear();
        outstanding_hidden_ = false;
        outstanding_admission_.clear();
        queue_event(std::move(event));
        return;
    }
    if (type == "session.usage") {
        BridgeEvent event;
        event.kind = BridgeEvent::Kind::UsageTick;
        event.core_token = outstanding_token_;
        stamp_identity(event);
        if (const JsonValue* usage = body.is_object() ? body.find("usage") : nullptr;
            usage != nullptr && usage->is_object()) {
            if (const JsonValue* compressions = usage->find("compressions")) {
                event.compressions = compressions->as_int(-1);
            }
        }
        if (event.compressions < 0) {
            if (const JsonValue* count = body.is_object() ? body.find("compression_count") : nullptr) {
                event.compressions = count->as_int(-1);
            }
        }
        queue_event(std::move(event));
        return;
    }
    if (type.rfind("tool.", 0) == 0) {
        // Tool lifecycle for the widget's transient status line
        // (owner review 12-13u). Payload name field varies by
        // producer (tool_name / name / tool) — accept any.
        BridgeEvent event;
        event.kind = type == "tool.started" ? BridgeEvent::Kind::ToolStarted
                                            : BridgeEvent::Kind::ToolCompleted;
        event.core_token = outstanding_token_;
        stamp_identity(event);
        event.tool_name = json_string_field(body, "tool_name");
        if (event.tool_name.empty()) {
            event.tool_name = json_string_field(body, "name");
        }
        if (event.tool_name.empty()) {
            event.tool_name = json_string_field(body, "tool");
        }
        queue_event(std::move(event));
        return;
    }
    // message.interim / reasoning.* etc.: dropped here.
}

bool SessionBridge::pump(int timeout_ms) {
    if (!transport_) {
        return false;
    }
    {
        CallGuard guard(this);
        std::string message;
        if (read_message(timeout_ms, message)) {
            dispatch_message(message);
        }
    }
    return !transport_dead_;
}

std::optional<JsonValue> SessionBridge::rpc_call(const std::string& method, JsonValue params,
                                                 std::string& error) {
    CallGuard guard(this);
    const long long id = next_rpc_id_++;
    if (!send_text_frame(build_rpc_request(id, method, std::move(params)), error)) {
        last_error_ = error;
        return std::nullopt;
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(config_.rpc_timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        std::string text;
        if (!read_message(100, text)) {
            if (transport_dead_) {
                error = last_error_;
                return std::nullopt;
            }
            continue;
        }
        const auto parsed = parse_rpc_message(text);
        if (!parsed.has_value()) {
            continue;
        }
        if (parsed->is_response && parsed->has_id && parsed->id == id) {
            if (parsed->has_error) {
                error = "rpc error " + std::to_string(parsed->error_code) + ": " + parsed->error_message;
                last_error_ = error;
                return std::nullopt;
            }
            return parsed->result;
        }
        dispatch_message(text);
    }
    error = "rpc timeout: " + method;
    last_error_ = error;
    return std::nullopt;
}

namespace {

// Pinned-session record (session-pin.json): the HOME session survives
// Realmheart restarts. Written on successful create/resume; bind tries
// session.resume first and only creates when no usable pin exists.
struct SessionPin {
    std::string stored_id;
    std::string live_id;
    std::string title;
    std::string profile;
    long long counter = 0; // HOME-0 == base title; New Session increments
};

// M-03: cross-process pin serialization. The shell and the standalone
// surface are both supported entry points; without a lock their
// load/save pairs interleave into split-brain HOME sessions. The lock
// covers each load/save individually (the bind-time load->save span
// across a gateway round-trip is intentionally not held — flock
// timeouts there would stall real work; writers still cannot tear).
struct PinFileLock {
    int fd = -1;
    explicit PinFileLock(const std::string& path) {
        fd = ::open((path + ".lock").c_str(), O_CREAT | O_RDWR, 0600);
        if (fd >= 0) {
            ::flock(fd, LOCK_EX);
        }
    }
    PinFileLock(const PinFileLock&) = delete;
    PinFileLock& operator=(const PinFileLock&) = delete;
    ~PinFileLock() {
        if (fd >= 0) {
            ::flock(fd, LOCK_UN);
            ::close(fd);
        }
    }
};

SessionPin load_session_pin(const std::string& path) {
    SessionPin pin;
    if (path.empty()) {
        return pin;
    }
    const PinFileLock lock(path); // M-03: consistent snapshot
    std::ifstream in(path);
    if (!in) {
        return pin;
    }
    const std::string text{std::istreambuf_iterator<char>(in),
                           std::istreambuf_iterator<char>()};
    const auto parsed = JsonValue::parse(text);
    if (!parsed.has_value() || !parsed->is_object()) {
        return pin;
    }
    pin.stored_id = json_string_field(*parsed, "session_id");
    if (pin.stored_id.empty()) {
        pin.stored_id = json_string_field(*parsed, "stored_session_id");
    }
    pin.live_id = json_string_field(*parsed, "live_session_id");
    pin.title = json_string_field(*parsed, "title");
    pin.profile = json_string_field(*parsed, "profile");
    if (const JsonValue* counter = parsed->find("counter");
        counter != nullptr && counter->is_number()) {
        pin.counter = counter->as_int(0);
    }
    return pin;
}

bool save_session_pin(const std::string& path, const SessionPin& pin,
                      std::string& error) {
    if (path.empty()) {
        return true; // unpinned bridge: nothing to persist
    }
    std::error_code ec;
    const std::filesystem::path target(path);
    if (target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec) {
            error = "cannot create pin dir: " + ec.message();
            return false;
        }
    }
    JsonValue::Object obj;
    obj.emplace_back("session_id", JsonValue(pin.stored_id));
    obj.emplace_back("live_session_id", JsonValue(pin.live_id));
    obj.emplace_back("title", JsonValue(pin.title));
    obj.emplace_back("profile", JsonValue(pin.profile));
    obj.emplace_back("counter", JsonValue(pin.counter));
    const std::string payload = JsonValue(std::move(obj)).dump() + "\n";

    const PinFileLock lock(path); // M-03: serialize writers
    const std::string tmp = path + ".tmp";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        error = std::string("cannot open pin temp: ") + std::strerror(errno);
        return false;
    }
    ::fchmod(fd, 0600); // tighten a pre-existing tmp from an older build
    bool written = true;
    std::size_t offset = 0;
    while (written && offset < payload.size()) {
        const ssize_t n = ::write(fd, payload.data() + offset, payload.size() - offset);
        written = n > 0;
        if (written) {
            offset += static_cast<std::size_t>(n);
        }
    }
    if (written && ::fsync(fd) != 0) {
        written = false;
    }
    if (::close(fd) != 0) {
        written = false;
    }
    if (!written) {
        error = "pin write failed";
        std::filesystem::remove(tmp, ec);
        return false;
    }
    std::filesystem::rename(tmp, target, ec);
    if (ec) {
        error = "pin rename failed: " + ec.message();
        std::filesystem::remove(tmp, ec);
        return false;
    }
    if (target.has_parent_path()) {
        const int dir_fd = ::open(target.parent_path().string().c_str(), O_RDONLY);
        if (dir_fd >= 0) {
            ::fsync(dir_fd);
            ::close(dir_fd);
        }
    }
    return true;
}

} // namespace

std::string companion_pin_path_for_lane(const std::string& state_dir, const std::string& lane) {
    if (lane == "home") {
        return state_dir + "/realmheart/companion/session-pin.json";
    }
    if (lane == "live") {
        return state_dir + "/realmheart/companion/session-pin-live.json";
    }
    return {};
}

std::string companion_lane_base_title(const std::string& lane) {
    if (lane == "home") {
        return "HOME";
    }
    if (lane == "live") {
        return "LIVE";
    }
    return {};
}

bool SessionBridge::bind_session(std::string& error) {
    CallGuard guard(this);
    if (!connected()) {
        error = "not connected";
        return false;
    }
    auto read_fences = [](const JsonValue& result, long long& revision,
                          long long& generation) {
        const JsonValue* rev = result.find("revision");
        const JsonValue* gen = result.find("execution_generation");
        if ((rev == nullptr || gen == nullptr)) {
            if (const JsonValue* info = result.find("info");
                info != nullptr && info->is_object()) {
                if (rev == nullptr) {
                    rev = info->find("revision");
                }
                if (gen == nullptr) {
                    gen = info->find("execution_generation");
                }
            }
        }
        if (rev == nullptr || gen == nullptr || !rev->is_number() || !gen->is_number()) {
            return false;
        }
        revision = rev->as_int(0);
        generation = gen->as_int(0);
        return true;
    };
    auto accept_bound = [this](const std::string& live_id, long long revision,
                               long long generation) {
        session_id_ = live_id;
        session_revision_ = revision;
        session_generation_ = generation;
        outstanding_token_.clear();
        outstanding_hidden_ = false;
        outstanding_admission_.clear();
    };

    // Pinned-session fast path: resume the HOME session instead of
    // minting a fresh one on every restart. Any failure (stale pin,
    // missing fences, resume refused) falls through to create.
    const SessionPin pin = load_session_pin(config_.pin_path);
    if (!pin.stored_id.empty()) {
        auto try_resume = [&](bool omit_messages, JsonValue& resumed_out) {
            JsonValue::Object params;
            params.emplace_back("session_id", JsonValue(pin.stored_id));
            params.emplace_back("source", JsonValue("desktop"));
            params.emplace_back("omit_messages", JsonValue(omit_messages));
            // NOTE: no inline_images param — the WS authority contract
            // (CanonicalResumeParams) rejects unknown keys; image-heavy
            // histories fall back to omit-resume via the server guard.
            if (!config_.profile.empty()) {
                params.emplace_back("profile", JsonValue(config_.profile));
            }
            std::string resume_error;
            const auto resumed =
                rpc_call("session.resume", JsonValue(std::move(params)), resume_error);
            if (!resumed.has_value()) {
                return false;
            }
            resumed_out = *resumed;
            return true;
        };
        JsonValue resumed;
        // History-carrying resume first (seeds the widget transcript);
        // the server refuses runaway transcripts gracefully, and any
        // failure falls back to the omit-messages resume (binds with
        // an empty transcript, today's behavior).
        bool have_resume = try_resume(false, resumed);
        if (!have_resume) {
            have_resume = try_resume(true, resumed);
        }
        if (have_resume) {
            const std::string live_id = json_string_field(resumed, "session_id");
            long long revision = 0;
            long long generation = 0;
            if (!live_id.empty() && read_fences(resumed, revision, generation)) {
                accept_bound(live_id, revision, generation);
                // Seed: last 50 user/assistant rows ({role, text} rows;
                // hidden display rows already excluded server-side).
                seeded_transcript_.clear();
                seeded_last_assistant_row_id_ = 0;
                seeded_last_assistant_text_.clear();
                if (const JsonValue* messages = resumed.find("messages");
                    messages != nullptr && messages->is_array()) {
                    const auto* all = messages->as_array();
                    const std::size_t begin = all->size() > 50 ? all->size() - 50 : 0;
                    for (std::size_t i = begin; i < all->size(); ++i) {
                        const JsonValue& m = (*all)[i];
                        if (!m.is_object()) {
                            continue;
                        }
                        const std::string role = json_string_field(m, "role");
                        if (role != "user" && role != "assistant") {
                            continue;
                        }
                        // Rows arrive as {role, text} (stdio projection) or
                        // {role, content} (authority display rows; content is
                        // a string or OpenAI text parts). Accept both.
                        std::string text = json_string_field(m, "text");
                        if (text.empty()) {
                            if (const JsonValue* content = m.find("content")) {
                                if (content->is_string()) {
                                    text = content->as_string();
                                } else if (content->is_array()) {
                                    for (const JsonValue& part : *content->as_array()) {
                                        if (part.is_string()) {
                                            text += part.as_string();
                                        } else if (part.is_object()) {
                                            const std::string ptype =
                                                json_string_field(part, "type");
                                            if (ptype == "text" || ptype.empty()) {
                                                text += json_string_field(part, "text");
                                            }
                                        }
                                    }
                                }
                            }
                        }
                        if (role == "user") {
                            // History cosmetics: older sends prepended
                            // H-traces to display text. Strip leading
                            // "System note:" lines (and the multi-line
                            // desktop-context trace through its end
                            // marker) so notes never surface as rows.
                            for (;;) {
                                if (text.rfind("System note", 0) != 0) {
                                    break;
                                }
                                const std::string marker =
                                    "Browser window titles name the active tab.";
                                const std::size_t mend = text.find(marker);
                                if (mend != std::string::npos) {
                                    text.erase(0, mend + marker.size());
                                    while (!text.empty() &&
                                           (text.front() == '\n' || text.front() == ' ')) {
                                        text.erase(text.begin());
                                    }
                                    continue;
                                }
                                const std::size_t nl = text.find('\n');
                                if (nl == std::string::npos) {
                                    text.clear();
                                    break;
                                }
                                text.erase(0, nl + 1);
                            }
                        }
                        if (role == "assistant" && !text.empty()) {
                            seeded_last_assistant_text_ = text;
                            const JsonValue* row_id = m.find("_row_id");
                            if (row_id == nullptr) {
                                row_id = m.find("row_id");
                            }
                            if (row_id != nullptr && row_id->is_number() &&
                                row_id->as_int(0) > 0) {
                                seeded_last_assistant_row_id_ = row_id->as_int(0);
                            }
                        }
                        if (!text.empty()) {
                            seeded_transcript_.emplace_back(text, role == "user");
                        }
                    }
                }
                std::string pin_error;
                if (!save_session_pin(config_.pin_path,
                                      SessionPin{pin.stored_id, live_id,
                                                 config_.session_title, config_.profile,
                                                 pin.counter},
                                      pin_error)) {
                    // Bound session works; a lost pin only costs the next
                    // restart its continuity — surface it, don't fail bind.
                    last_error_ = "session pin save failed: " + pin_error;
                }
                return true;
            }
        }
        error.clear();
    }

    return create_and_bind(config_.session_title, pin.counter, error);
}

bool SessionBridge::create_and_bind(const std::string& title, long long counter,
                                    std::string& error) {
    auto read_fences = [](const JsonValue& result, long long& revision,
                          long long& generation) {
        const JsonValue* rev = result.find("revision");
        const JsonValue* gen = result.find("execution_generation");
        if ((rev == nullptr || gen == nullptr)) {
            if (const JsonValue* info = result.find("info");
                info != nullptr && info->is_object()) {
                if (rev == nullptr) {
                    rev = info->find("revision");
                }
                if (gen == nullptr) {
                    gen = info->find("execution_generation");
                }
            }
        }
        if (rev == nullptr || gen == nullptr || !rev->is_number() || !gen->is_number()) {
            return false;
        }
        revision = rev->as_int(0);
        generation = gen->as_int(0);
        return true;
    };
    JsonValue::Object params;
    params.emplace_back("request_id", JsonValue(unique_request_id("companion-create-")));
    params.emplace_back("source", JsonValue("cli"));
    params.emplace_back("title", JsonValue(title));
    if (!config_.profile.empty()) {
        params.emplace_back("profile", JsonValue(config_.profile));
    }
    // No "hidden" param: the pinned session stays VISIBLE in Desktop
    // (per-turn hidden display still hides individual turns).
    const auto result = rpc_call("session.create", JsonValue(std::move(params)), error);
    if (!result.has_value()) {
        return false;
    }
    const std::string id = json_string_field(*result, "session_id");
    if (id.empty()) {
        error = "session.create returned no session_id";
        last_error_ = error;
        return false;
    }
    long long revision = 0;
    long long generation = 0;
    if (!read_fences(*result, revision, generation)) {
        error = "session.create returned no revision fences";
        last_error_ = error;
        return false;
    }
    session_id_ = id;
    session_revision_ = revision;
    session_generation_ = generation;
    outstanding_token_.clear();
    outstanding_hidden_ = false;
    outstanding_admission_.clear();
    seeded_transcript_.clear();
    seeded_last_assistant_row_id_ = 0;
    seeded_last_assistant_text_.clear();
    std::string stored = json_string_field(*result, "stored_session_id");
    if (stored.empty()) {
        stored = id;
    }
    std::string pin_error;
    if (!save_session_pin(config_.pin_path,
                          SessionPin{stored, id, title, config_.profile, counter},
                          pin_error)) {
        // See bind_session: surface via last_error_, keep the bound
        // session (failing here would mint duplicates on retry).
        last_error_ = "session pin save failed: " + pin_error;
    }
    return true;
}

bool SessionBridge::bind_new_session(std::string& error) {
    CallGuard guard(this);
    if (!connected()) {
        error = "not connected";
        return false;
    }
    // Numbered successor: HOME -> HOME-1 -> HOME-2 ... The previous
    // session stays in Desktop history (never deleted when pinned).
    const SessionPin pin = load_session_pin(config_.pin_path);
    // M-03: with an empty pin_path the loaded counter is always 0, which
    // reused HOME-1 forever; the in-memory counter keeps successors
    // unique within this bridge's lifetime.
    const long long next = std::max(pin.counter, memory_counter_) + 1;
    memory_counter_ = next;
    const std::string title = config_.session_title + "-" + std::to_string(next);
    return create_and_bind(title, next, error);
}

bool SessionBridge::is_pinned_session(const std::string& id) const {
    if (id.empty() || config_.pin_path.empty()) {
        return false;
    }
    const SessionPin pin = load_session_pin(config_.pin_path);
    return id == pin.stored_id || id == pin.live_id;
}

std::vector<std::pair<std::string, bool>> SessionBridge::take_seeded_transcript() {
    std::vector<std::pair<std::string, bool>> out;
    out.swap(seeded_transcript_);
    return out;
}

bool SessionBridge::delete_session(std::string& error) {
    CallGuard guard(this);
    if (!connected() || session_id_.empty()) {
        error = "no bound session";
        return false;
    }
    if (!outstanding_token_.empty()) {
        error = "cannot delete while a turn is outstanding";
        last_error_ = error;
        return false;
    }
    const std::string id = session_id_;
    if (!delete_session_id(id, session_revision_, session_generation_, error)) {
        return false;
    }
    session_id_.clear();
    session_revision_ = 0;
    session_generation_ = 0;
    outstanding_token_.clear();
        outstanding_hidden_ = false;
    outstanding_admission_.clear();
    return true;
}

bool SessionBridge::delete_session_id(const std::string& id, long long revision, long long generation,
                                      std::string& error) {
    CallGuard guard(this);
    if (!connected() || id.empty()) {
        error = "no bound session";
        return false;
    }
    // Fences go stale the moment a turn settles, so refresh them from a
    // resume snapshot for THIS id first; abort on any mismatch.
    JsonValue::Object resume_params;
    resume_params.emplace_back("session_id", JsonValue(id));
    const auto resumed = rpc_call("session.resume", JsonValue(std::move(resume_params)), error);
    if (!resumed.has_value()) {
        error = "delete aborted: fence refresh failed: " + error;
        last_error_ = error;
        return false;
    }
    if (json_string_field(*resumed, "session_id") != id) {
        error = "delete aborted: resume returned a different session";
        last_error_ = error;
        return false;
    }
    const JsonValue* rev = resumed->find("revision");
    const JsonValue* gen = resumed->find("execution_generation");
    if (rev == nullptr || gen == nullptr || !rev->is_number() || !gen->is_number()) {
        error = "delete aborted: resume returned no revision fences";
        last_error_ = error;
        return false;
    }
    JsonValue::Object params;
    params.emplace_back("session_id", JsonValue(id));
    params.emplace_back("request_id", JsonValue(unique_request_id("companion-delete-")));
    params.emplace_back("expected_revision", JsonValue(rev->as_int(revision)));
    params.emplace_back("expected_generation", JsonValue(gen->as_int(generation)));
    params.emplace_back("operation", JsonValue("delete"));
    params.emplace_back("payload", JsonValue(JsonValue::Object{}));
    const auto result = rpc_call("session.mutate", JsonValue(std::move(params)), error);
    return result.has_value();
}

bool SessionBridge::rewind_turn(const std::string& user_text, std::string& error) {
    CallGuard guard(this);
    if (!connected() || session_id_.empty()) {
        error = "no bound session";
        return false;
    }
    if (user_text.empty()) {
        error = "rewind needs the hidden turn text";
        return false;
    }
    // Fresh history: resolve the target row by exact text. Display
    // history may exclude hidden rows entirely — then there is no safe
    // target and we refuse below without mutating anything.
    JsonValue::Object resume_params;
    resume_params.emplace_back("session_id", JsonValue(session_id_));
    const auto resumed = rpc_call("session.resume", JsonValue(std::move(resume_params)), error);
    if (!resumed.has_value()) {
        error = "rewind aborted: history refresh failed: " + error;
        last_error_ = error;
        return false;
    }
    if (json_string_field(*resumed, "session_id") != session_id_) {
        error = "rewind aborted: resume returned a different session";
        last_error_ = error;
        return false;
    }
    const auto row_text = [](const JsonValue& m) {
        std::string text = json_string_field(m, "text");
        if (!text.empty()) {
            return text;
        }
        const JsonValue* content = m.find("content");
        if (content == nullptr) {
            return std::string{};
        }
        if (content->is_string()) {
            return content->as_string();
        }
        if (content->is_array()) {
            for (const JsonValue& part : *content->as_array()) {
                if (part.is_string()) {
                    text += part.as_string();
                } else if (part.is_object()) {
                    const std::string ptype = json_string_field(part, "type");
                    if (ptype == "text" || ptype.empty()) {
                        text += json_string_field(part, "text");
                    }
                }
            }
        }
        return text;
    };
    long long target_id = 0;
    if (const JsonValue* messages = resumed->find("messages");
        messages != nullptr && messages->is_array()) {
        for (const JsonValue& m : *messages->as_array()) {
            if (!m.is_object() || json_string_field(m, "role") != "user" ||
                row_text(m) != user_text) {
                continue;
            }
            const JsonValue* row_id = m.find("row_id");
            if (row_id == nullptr) {
                row_id = m.find("_row_id");
            }
            if (row_id != nullptr && row_id->is_number() && row_id->as_int() > 0) {
                target_id = row_id->as_int(); // last match wins: newest identical row
            }
        }
    }
    if (target_id <= 0) {
        error = "rewind target not resolvable in history; transcript left untouched";
        last_error_ = error;
        return false;
    }
    const JsonValue* rev = resumed->find("revision");
    const JsonValue* gen = resumed->find("execution_generation");
    if (rev == nullptr || gen == nullptr || !rev->is_number() || !gen->is_number()) {
        error = "rewind aborted: resume returned no revision fences";
        last_error_ = error;
        return false;
    }
    JsonValue::Object payload;
    payload.emplace_back("target_message_id", JsonValue(target_id));
    JsonValue::Object params;
    params.emplace_back("session_id", JsonValue(session_id_));
    params.emplace_back("request_id", JsonValue(unique_request_id("companion-rewind-")));
    params.emplace_back("expected_revision", JsonValue(rev->as_int(session_revision_)));
    params.emplace_back("expected_generation", JsonValue(gen->as_int(session_generation_)));
    params.emplace_back("operation", JsonValue("rewind"));
    params.emplace_back("payload", JsonValue(std::move(payload)));
    const auto result = rpc_call("session.mutate", JsonValue(std::move(params)), error);
    if (!result.has_value()) {
        last_error_ = error;
        return false;
    }
    if (const JsonValue* new_rev = result->find("revision");
        new_rev != nullptr && new_rev->is_number()) {
        session_revision_ = new_rev->as_int(session_revision_);
    }
    if (const JsonValue* new_gen = result->find("execution_generation");
        new_gen != nullptr && new_gen->is_number()) {
        session_generation_ = new_gen->as_int(session_generation_);
    }
    return true;
}

bool SessionBridge::rewind_turn_row(long long user_row_id, std::string& error) {
    CallGuard guard(this);
    if (!connected() || session_id_.empty()) {
        error = "no bound session";
        return false;
    }
    if (user_row_id <= 0) {
        error = "rewind needs a positive user row id";
        return false;
    }
    // Fence refresh only (delete_session_id pattern): the exact row id
    // from the turn receipt needs no history search at all.
    JsonValue::Object resume_params;
    resume_params.emplace_back("session_id", JsonValue(session_id_));
    const auto resumed = rpc_call("session.resume", JsonValue(std::move(resume_params)), error);
    if (!resumed.has_value()) {
        error = "rewind aborted: fence refresh failed: " + error;
        last_error_ = error;
        return false;
    }
    if (json_string_field(*resumed, "session_id") != session_id_) {
        error = "rewind aborted: resume returned a different session";
        last_error_ = error;
        return false;
    }
    const JsonValue* rev = resumed->find("revision");
    const JsonValue* gen = resumed->find("execution_generation");
    if (rev == nullptr || gen == nullptr || !rev->is_number() || !gen->is_number()) {
        error = "rewind aborted: resume returned no revision fences";
        last_error_ = error;
        return false;
    }
    JsonValue::Object payload;
    payload.emplace_back("target_message_id", JsonValue(user_row_id));
    JsonValue::Object params;
    params.emplace_back("session_id", JsonValue(session_id_));
    params.emplace_back("request_id", JsonValue(unique_request_id("companion-rewind-")));
    params.emplace_back("expected_revision", JsonValue(rev->as_int(session_revision_)));
    params.emplace_back("expected_generation", JsonValue(gen->as_int(session_generation_)));
    params.emplace_back("operation", JsonValue("rewind"));
    params.emplace_back("payload", JsonValue(std::move(payload)));
    const auto result = rpc_call("session.mutate", JsonValue(std::move(params)), error);
    if (!result.has_value()) {
        last_error_ = error;
        return false;
    }
    if (const JsonValue* new_rev = result->find("revision");
        new_rev != nullptr && new_rev->is_number()) {
        session_revision_ = new_rev->as_int(session_revision_);
    }
    if (const JsonValue* new_gen = result->find("execution_generation");
        new_gen != nullptr && new_gen->is_number()) {
        session_generation_ = new_gen->as_int(session_generation_);
    }
    return true;
}

void SessionBridge::interrupt() {
    interrupt_requested_.store(true);
    std::lock_guard<std::mutex> lock(transport_mutex_);
    if (transport_) {
        transport_->close();
    }
    handshake_done_ = false; // connected() fails fast; RPC entry checks reject instead of burning deadlines
}

SessionBridge::SubmitOutcome SessionBridge::submit_prompt(
    const std::string& core_token, const std::string& text, const std::string& api_text, bool hidden_display,
    const std::vector<std::pair<std::string, std::string>>& attachments,
    const std::string& surface, const std::string& voice_context) {
    CallGuard guard(this);
    SubmitOutcome outcome;
    if (!connected() || session_id_.empty()) {
        outcome.error = "no bound session";
        last_error_ = outcome.error;
        return outcome;
    }
    if (core_token.empty()) {
        outcome.error = "empty core token";
        last_error_ = outcome.error;
        return outcome;
    }
    // Live-voice delegation framing (gateway session_surface.py): only
    // "voice-live" is supported here, and voice_context is meaningless
    // without it (the gateway refuses that shape too). Reject locally
    // instead of burning an RPC on a guaranteed refusal.
    if (!surface.empty() && surface != "voice-live") {
        outcome.error = "unsupported surface: " + surface;
        last_error_ = outcome.error;
        return outcome;
    }
    if (surface.empty() && !voice_context.empty()) {
        outcome.error = "voice_context requires surface=voice-live";
        last_error_ = outcome.error;
        return outcome;
    }
    std::string voice_context_tail;
    if (!voice_context.empty()) {
        constexpr std::size_t kVoiceContextMaxBytes = 6000; // gateway tail cap
        voice_context_tail =
            voice_context.size() > kVoiceContextMaxBytes
                ? voice_context.substr(voice_context.size() - kVoiceContextMaxBytes)
                : voice_context;
        // Do not split a multi-byte UTF-8 sequence at the cut.
        while (!voice_context_tail.empty() &&
               (static_cast<unsigned char>(voice_context_tail.front()) & 0xC0) == 0x80) {
            voice_context_tail.erase(voice_context_tail.begin());
        }
    }
    if (!outstanding_token_.empty()) {
        outcome.error = "a turn is already outstanding";
        last_error_ = outcome.error;
        return outcome;
    }
    // Register before the RPC: events landing during the wait (fast
    // completions) must correlate to this turn, not the previous one. The
    // previous turn's admission is cleared here so an early completion for
    // THIS turn is not dropped as a stale-admission mismatch.
    outstanding_token_ = core_token;
    outstanding_hidden_ = hidden_display;
    outstanding_admission_.clear();
    JsonValue::Object params;
    params.emplace_back("session_id", JsonValue(session_id_));
    params.emplace_back("text", JsonValue(text));
    params.emplace_back("submission_id", JsonValue(core_token + "#" + submission_suffix_));
    if (!api_text.empty()) {
        params.emplace_back("api_text", JsonValue(api_text));
    }
    if (hidden_display) {
        params.emplace_back("display_kind", JsonValue("hidden"));
    }
    if (!surface.empty()) {
        params.emplace_back("surface", JsonValue(surface));
        if (!voice_context_tail.empty()) {
            params.emplace_back("voice_context", JsonValue(voice_context_tail));
        }
    }
    if (!attachments.empty()) {
        JsonValue::Array items;
        for (const auto& [path, mime] : attachments) {
            JsonValue::Object item;
            item.emplace_back("path", JsonValue(path));
            item.emplace_back("mime", JsonValue(mime));
            items.push_back(JsonValue(std::move(item)));
        }
        params.emplace_back("attachments", JsonValue(std::move(items)));
    }

    const auto result = rpc_call("prompt.submit", JsonValue(std::move(params)), outcome.error);
    if (!result.has_value()) {
        outstanding_token_.clear();
        outstanding_hidden_ = false;
        return outcome;
    }
    outcome.admission_id = json_string_field(*result, "admission_id");
    if (outcome.admission_id.empty()) {
        outcome.error = "submit returned no admission_id";
        last_error_ = outcome.error;
        outstanding_token_.clear();
        outstanding_hidden_ = false;
        return outcome;
    }
    outcome.ok = true;
    if (outstanding_token_ == core_token) {
        outstanding_admission_ = outcome.admission_id;
        settled_admission_.clear();
    } else {
        // Early completion already settled this turn during the RPC wait:
        // tombstone its admission instead of resurrecting the binding.
        settled_admission_ = outcome.admission_id;
        outcome.settled_during_submit = true;
    }
    return outcome;
}

bool SessionBridge::cancel_prompt(const std::string& admission_id, std::string& error) {
    CallGuard guard(this);
    if (!connected() || session_id_.empty()) {
        error = "no bound session";
        return false;
    }
    if (admission_id.empty()) {
        error = "no admission_id to cancel";
        return false;
    }
    JsonValue::Object params;
    params.emplace_back("session_id", JsonValue(session_id_));
    params.emplace_back("admission_id", JsonValue(admission_id));
    const auto result = rpc_call("prompt.cancel", JsonValue(std::move(params)), error);
    if (!result.has_value()) {
        return false;
    }
    // Locally terminal receipts (terminal, unknown, anything not actively
    // running): the turn is over. If its completion event hasn't landed
    // yet, synthesize the interrupted completion now (queued; it flushes
    // when this call returns), tombstone the admission, and clear. A late
    // natural completion afterwards drops by admission correlation.
    // Started/queued receipts retain outstanding until the terminal
    // complete arrives and clears it.
    const std::string receipt_status = json_string_field(*result, "status");
    const bool locally_terminal = receipt_status != "started" && receipt_status != "queued";
    if (admission_id == outstanding_admission_ && locally_terminal) {
        BridgeEvent synthesized;
        synthesized.kind = BridgeEvent::Kind::ReplyCompleted;
        synthesized.core_token = outstanding_token_;
        synthesized.hidden = outstanding_hidden_;
        synthesized.status = "interrupted";
        synthesized.admission_id = admission_id;
        synthesized.session_id = session_id_;
        queue_event(std::move(synthesized));
        settled_admission_ = admission_id;
        outstanding_token_.clear();
        outstanding_hidden_ = false;
        outstanding_admission_.clear();
    }
    return true;
}

bool SessionBridge::respond_approval(const std::string& session_id,
                                     const std::string& prompt_id,
                                     long long execution_generation,
                                     const std::string& choice,
                                     const std::vector<long long>& include,
                                     std::string& error) {
    CallGuard guard(this);
    if (!connected()) {
        error = "not connected";
        return false;
    }
    if (session_id.empty() || prompt_id.empty() || choice.empty()) {
        error = "approval respond needs session, prompt and choice";
        return false;
    }
    JsonValue::Object params;
    params.emplace_back("session_id", JsonValue(session_id));
    params.emplace_back("prompt_id", JsonValue(prompt_id));
    params.emplace_back("execution_generation", JsonValue(execution_generation));
    params.emplace_back("choice", JsonValue(choice));
    if (!include.empty()) {
        JsonValue::Array indexes;
        for (const long long index : include) {
            indexes.emplace_back(index);
        }
        params.emplace_back("include", JsonValue(std::move(indexes)));
    }
    const auto result =
        rpc_call("approval.respond", JsonValue(std::move(params)), error);
    return result.has_value();
}

std::pair<std::string, std::string> SessionBridge::attach_image_bytes(const std::string& base64_data,
                                                                      const std::string& ext, std::string& error) {
    CallGuard guard(this);
    if (!connected() || session_id_.empty()) {
        error = "no bound session";
        return {};
    }
    JsonValue::Object params;
    params.emplace_back("session_id", JsonValue(session_id_));
    params.emplace_back("content_base64", JsonValue(base64_data));
    params.emplace_back("ext", JsonValue(ext));
    const auto result = rpc_call("image.attach_bytes", JsonValue(std::move(params)), error);
    if (!result.has_value()) {
        return {};
    }
    return {json_string_field(*result, "path"), json_string_field(*result, "mime")};
}

std::optional<long long> SessionBridge::session_compression_count(std::string& error) {
    CallGuard guard(this);
    if (!connected() || session_id_.empty()) {
        error = "no bound session";
        return std::nullopt;
    }
    JsonValue::Object params;
    params.emplace_back("session_id", JsonValue(session_id_));
    const auto result = rpc_call("session.stats", JsonValue(std::move(params)), error);
    if (!result.has_value()) {
        return std::nullopt;
    }
    const JsonValue* count = result->find("compression_count");
    if (count == nullptr || !count->is_number()) {
        error = "session.stats returned no compression_count";
        last_error_ = error;
        return std::nullopt;
    }
    return count->as_int(0);
}

} // namespace realmheart::services::companion
