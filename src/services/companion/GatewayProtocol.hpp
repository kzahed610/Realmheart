#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace realmheart::services::companion {

// --- Minimal JSON value (no third-party dependency for the optional component) ---

class JsonValue {
public:
    using Array = std::vector<JsonValue>;
    using Object = std::vector<std::pair<std::string, JsonValue>>;
    using Storage = std::variant<std::nullptr_t, bool, double, std::string, Array, Object>;

    JsonValue() = default;
    JsonValue(std::nullptr_t) {}
    JsonValue(bool value) : storage_(value) {}
    JsonValue(double value) : storage_(value) {}
    JsonValue(int value) : storage_(static_cast<double>(value)) {}
    JsonValue(long long value) : storage_(static_cast<double>(value)) {}
    JsonValue(std::string value) : storage_(std::move(value)) {}
    JsonValue(const char* value) : storage_(std::string(value)) {}
    JsonValue(Array value) : storage_(std::move(value)) {}
    JsonValue(Object value) : storage_(std::move(value)) {}

    [[nodiscard]] bool is_null() const { return std::holds_alternative<std::nullptr_t>(storage_); }
    [[nodiscard]] bool is_bool() const { return std::holds_alternative<bool>(storage_); }
    [[nodiscard]] bool is_number() const { return std::holds_alternative<double>(storage_); }
    [[nodiscard]] bool is_string() const { return std::holds_alternative<std::string>(storage_); }
    [[nodiscard]] bool is_array() const { return std::holds_alternative<Array>(storage_); }
    [[nodiscard]] bool is_object() const { return std::holds_alternative<Object>(storage_); }

    [[nodiscard]] const JsonValue* find(std::string_view key) const;
    [[nodiscard]] const Array* as_array() const;
    [[nodiscard]] const Object* as_object() const {
        return std::get_if<Object>(&storage_);
    }
    [[nodiscard]] std::string as_string(std::string_view fallback = "") const;
    [[nodiscard]] double as_number(double fallback = 0.0) const;
    [[nodiscard]] long long as_int(long long fallback = 0) const;
    [[nodiscard]] bool as_bool(bool fallback = false) const;

    [[nodiscard]] std::string dump() const;
    static std::optional<JsonValue> parse(std::string_view text, std::string* error = nullptr);

    bool operator==(const JsonValue&) const = default;

private:
    Storage storage_;
};

// --- WebSocket framing (RFC 6455, client-oriented, no extensions) ---

inline constexpr std::uint8_t kWsContinuation = 0x0;
inline constexpr std::uint8_t kWsText = 0x1;
inline constexpr std::uint8_t kWsBinary = 0x2;
inline constexpr std::uint8_t kWsClose = 0x8;
inline constexpr std::uint8_t kWsPing = 0x9;
inline constexpr std::uint8_t kWsPong = 0xA;

struct WsFrame {
    bool fin = true;
    std::uint8_t opcode = kWsText;
    std::vector<std::uint8_t> payload;

    bool operator==(const WsFrame&) const = default;
};

// Encode one frame. Client-to-server frames must be masked (pass mask_key);
// server-to-server test frames pass std::nullopt.
std::vector<std::uint8_t> encode_ws_frame(bool fin, std::uint8_t opcode, const void* data,
                                          std::size_t len,
                                          const std::optional<std::array<std::uint8_t, 4>>& mask_key);
inline std::vector<std::uint8_t> encode_ws_frame(bool fin, std::uint8_t opcode, std::string_view payload,
                                                 const std::optional<std::array<std::uint8_t, 4>>& mask_key) {
    return encode_ws_frame(fin, opcode, payload.data(), payload.size(), mask_key);
}

// Incremental frame decoder: feed arbitrary chunks, pop complete frames.
// Direction is strict per RFC 6455: a client-side decoder (expect_masked=false,
// the production case) rejects masked server frames, and vice versa.
inline constexpr std::uint64_t kMaxWsPayloadBytes = 16ull * 1024 * 1024;
inline constexpr std::uint64_t kMaxWsMessageBytes = 16ull * 1024 * 1024;

class WsDecoder {
public:
    explicit WsDecoder(bool expect_masked = false) : expect_masked_(expect_masked) {}

    void feed(const std::uint8_t* data, std::size_t len);
    void feed(std::string_view data) {
        feed(reinterpret_cast<const std::uint8_t*>(data.data()), data.size());
    }
    std::optional<WsFrame> next_frame();
    [[nodiscard]] bool error() const { return error_; }
    [[nodiscard]] const std::string& error_message() const { return error_message_; }

private:
    bool expect_masked_ = false;
    std::vector<std::uint8_t> buffer_;
    bool error_ = false;
    std::string error_message_;
};

// Reassembles fragmented data messages. Control frames are the caller's
// concern (check opcode >= 0x8 before feeding data frames here).
class WsMessageAssembler {
public:
    std::optional<WsFrame> feed(const WsFrame& frame);
    [[nodiscard]] bool error() const { return error_; }
    [[nodiscard]] const std::string& error_message() const { return error_message_; }

private:
    bool in_fragment_ = false;
    bool error_ = false;
    std::string error_message_;
    std::uint8_t opcode_ = kWsText;
    std::vector<std::uint8_t> data_;
};

// --- Handshake helpers ---

std::string websocket_key_from_bytes(const std::array<std::uint8_t, 16>& nonce);
std::string websocket_accept_key(std::string_view sec_websocket_key_base64);

struct HandshakeRequestInput {
    std::string host;
    int port = 0;
    std::string path = "/api/ws";
    std::vector<std::string> subprotocols;
    std::string key_base64;
};

std::string build_handshake_request(const HandshakeRequestInput& input);

struct HandshakeResponse {
    int status = 0;
    std::string accept;
    std::string subprotocol;
    bool upgrade_ok = false; // status 101 + Connection/Upgrade headers present
    std::size_t header_bytes = 0; // bytes consumed incl. the CRLFCRLF terminator
};

HandshakeResponse parse_handshake_response(std::string_view response);

// --- URL parsing (loopback gateway endpoints) ---

struct WsUrl {
    std::string host;
    int port = 0;
    std::string path = "/";
    bool secure = false; // wss:// — rejected by the bridge v1 (loopback ws only)
};

std::optional<WsUrl> parse_ws_url(std::string_view url);

// --- JSON-RPC / control-socket envelopes ---

std::string build_rpc_request(long long id, const std::string& method, JsonValue params);
std::string build_control_request(long long id, const std::string& verb, JsonValue params);

struct RpcMessage {
    bool is_response = false;
    bool has_id = false;
    long long id = 0;
    std::string method; // requests/notifications (server-pushed events use these too)
    JsonValue result;
    bool has_error = false;
    long long error_code = 0;
    std::string error_message;
    JsonValue params;
};

std::optional<RpcMessage> parse_rpc_message(std::string_view text);

} // namespace realmheart::services::companion
