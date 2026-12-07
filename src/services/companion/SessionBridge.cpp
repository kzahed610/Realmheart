#include "services/companion/SessionBridge.hpp"

#include <gio/gio.h>
#include <glib.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
#include <thread>
#include <utility>

namespace realmheart::services::companion {
namespace {

// --- Production byte transport (GSocket TCP, poll-based reads) ---

class GSocketByteStream final : public ByteStream {
public:
    explicit GSocketByteStream(GSocketConnection* connection)
        : connection_(connection), fd_(g_socket_get_fd(g_socket_connection_get_socket(connection))) {
        // Writes poll for POLLOUT under a deadline instead of blocking forever.
        g_socket_set_blocking(g_socket_connection_get_socket(connection_), FALSE);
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
            pollfd pfd{};
            pfd.fd = fd_;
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
            const ssize_t n = ::send(fd_, data + sent, len - sent, MSG_NOSIGNAL);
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
        pollfd pfd{};
        pfd.fd = fd_;
        pfd.events = POLLIN;
        int ready = 0;
        do {
            ready = ::poll(&pfd, 1, timeout_ms);
        } while (ready < 0 && errno == EINTR);
        if (ready <= 0) {
            return std::nullopt; // timeout (poll errors surface via the caller's deadline)
        }
        if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
            return std::nullopt;
        }
        std::vector<std::uint8_t> buffer(65536);
        const ssize_t n = ::recv(fd_, buffer.data(), buffer.size(), 0);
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
        if (connection_ != nullptr) {
            g_object_unref(connection_);
            connection_ = nullptr;
            fd_ = -1;
        }
    }

private:
    GSocketConnection* connection_ = nullptr;
    int fd_ = -1;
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

} // namespace

SessionBridge::SessionBridge(BridgeConfig config, EventCallback callback)
    : config_(std::move(config)), callback_(std::move(callback)) {}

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

    GError* gerror = nullptr;
    GSubprocess* process = g_subprocess_new(
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE),
        &gerror, program, "gateway", "attach", "--json", nullptr);
    g_free(program);
    if (process == nullptr) {
        error = gerror != nullptr ? gerror->message : "failed to launch hermes gateway attach";
        if (gerror != nullptr) {
            g_error_free(gerror);
        }
        return false;
    }

    struct AttachState {
        GSubprocess* process = nullptr;
        GMainContext* context = nullptr;
        std::atomic<bool> owns_refs{false}; // transferred to the callback on grace expiry
        std::atomic<bool> done{false};
        std::string output;
    };
    // Dedicated context created BEFORE the async launch: GLib binds the
    // completion to the thread-default context captured at start time, so
    // pushing ours afterwards would strand the callback on a context this
    // loop never iterates (the round-1 regression internal audit caught).
    GMainContext* context = g_main_context_new();
    g_main_context_push_thread_default(context);
    // Heap state with shared ownership: the async callback holds its own
    // reference through the holder, so a timeout return can never dangle.
    auto state = std::make_shared<AttachState>();
    state->process = process;
    state->context = context;
    auto* holder = new std::shared_ptr<AttachState>(state);
    g_subprocess_communicate_utf8_async(
        process, nullptr, nullptr,
        [](GObject* source, GAsyncResult* result, gpointer user_data) {
            auto* holder_ptr = static_cast<std::shared_ptr<AttachState>*>(user_data);
            std::shared_ptr<AttachState> attach_state = *holder_ptr;
            delete holder_ptr;
            auto* proc = G_SUBPROCESS(source);
            gchar* out = nullptr;
            gchar* err_text = nullptr;
            g_subprocess_communicate_utf8_finish(proc, result, &out, &err_text, nullptr);
            if (out != nullptr) {
                attach_state->output = out;
                g_free(out);
            }
            if (err_text != nullptr) {
                g_free(err_text);
            }
            attach_state->done.store(true);
            if (attach_state->owns_refs.load()) {
                // Timeout path transferred ownership: release here, whenever
                // the callback eventually fires. No UAF either way (heap state).
                g_object_unref(attach_state->process);
                g_main_context_unref(attach_state->context);
                attach_state->owns_refs.store(false);
            }
        },
        holder);

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(config_.attach_timeout_ms);
    bool timed_out = false;
    bool transferred = false; // main-thread local: sole decider of cleanup below
    while (!state->done.load()) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   deadline - std::chrono::steady_clock::now())
                                   .count();
        if (remaining <= 0) {
            timed_out = true;
            g_subprocess_force_exit(process);
            // Drain (bounded grace) so the completion callback fires while
            // `state` is still owned here; never return with it pending.
            const auto grace = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!state->done.load() && std::chrono::steady_clock::now() < grace) {
                g_main_context_iteration(context, FALSE);
                g_poll(nullptr, 0, 10);
            }
            if (!state->done.load()) {
                // Callback still pending (e.g. a grandchild holds stdout):
                // transfer context/process ownership to it instead of
                // unreffing live objects here, and pump the transferred
                // context from a detached thread until the callback fires
                // and releases the refs (an orphaned context nobody iterates
                // would leak permanently). The transfer decision is made
                // BEFORE spawning and branched on locally below, so the
                // cross-thread owns_refs flag can never double-release: if
                // the callback already fired, it saw owns_refs=false and did
                // not unref — at worst a leak in that narrow race, never UAF.
                state->owns_refs.store(true);
                transferred = true;
                GMainContext* pump_context = state->context;
                std::thread([pump_context, state]() {
                    while (!state->done.load()) {
                        g_main_context_iteration(pump_context, TRUE);
                    }
                }).detach();
            }
            break;
        }
        g_main_context_iteration(context, FALSE);
        g_poll(nullptr, 0, 10);
    }
    g_main_context_pop_thread_default(context);
    int exit_status = -1;
    if (!transferred) {
        g_main_context_unref(context);
        g_subprocess_wait(process, nullptr, nullptr);
        exit_status = g_subprocess_get_if_exited(process) ? g_subprocess_get_exit_status(process) : -1;
        g_object_unref(process);
    }

    if (timed_out) {
        error = "hermes gateway attach timed out";
        return false;
    }
    const auto payload = JsonValue::parse(state->output);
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

    if (type == "gateway.ready") {
        saw_ready_ = true;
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
        event.text = text->as_string();
        queue_event(std::move(event));
        return;
    }
    if (type == "message.complete") {
        BridgeEvent event;
        event.kind = BridgeEvent::Kind::ReplyCompleted;
        event.core_token = outstanding_token_;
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
        outstanding_admission_.clear();
        queue_event(std::move(event));
        return;
    }
    if (type == "session.usage") {
        BridgeEvent event;
        event.kind = BridgeEvent::Kind::UsageTick;
        event.core_token = outstanding_token_;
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
    // message.interim / reasoning.* / tool.* etc.: surface concern (Phase 3), dropped here.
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

bool SessionBridge::bind_session(std::string& error) {
    CallGuard guard(this);
    if (!connected()) {
        error = "not connected";
        return false;
    }
    JsonValue::Object params;
    params.emplace_back("request_id", JsonValue(unique_request_id("companion-create-")));
    params.emplace_back("source", JsonValue("cli"));
    params.emplace_back("title", JsonValue(config_.session_title));
    params.emplace_back("hidden", JsonValue(true));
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
    const JsonValue* revision = result->find("revision");
    const JsonValue* generation = result->find("execution_generation");
    if (revision == nullptr || generation == nullptr || !revision->is_number() ||
        !generation->is_number()) {
        error = "session.create returned no revision fences";
        last_error_ = error;
        return false;
    }
    session_id_ = id;
    session_revision_ = revision->as_int(0);
    session_generation_ = generation->as_int(0);
    outstanding_token_.clear();
    outstanding_admission_.clear();
    return true;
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

void SessionBridge::interrupt() {
    std::lock_guard<std::mutex> lock(transport_mutex_);
    if (transport_) {
        transport_->close();
    }
}

SessionBridge::SubmitOutcome SessionBridge::submit_prompt(
    const std::string& core_token, const std::string& text, const std::string& api_text, bool hidden_display,
    const std::vector<std::pair<std::string, std::string>>& attachments) {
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
    outstanding_admission_.clear();
    JsonValue::Object params;
    params.emplace_back("session_id", JsonValue(session_id_));
    params.emplace_back("text", JsonValue(text));
    params.emplace_back("submission_id", JsonValue(core_token));
    if (!api_text.empty()) {
        params.emplace_back("api_text", JsonValue(api_text));
    }
    if (hidden_display) {
        params.emplace_back("display_kind", JsonValue("hidden"));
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
        return outcome;
    }
    outcome.admission_id = json_string_field(*result, "admission_id");
    if (outcome.admission_id.empty()) {
        outcome.error = "submit returned no admission_id";
        last_error_ = outcome.error;
        outstanding_token_.clear();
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
        synthesized.status = "interrupted";
        queue_event(std::move(synthesized));
        settled_admission_ = admission_id;
        outstanding_token_.clear();
        outstanding_admission_.clear();
    }
    return true;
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
