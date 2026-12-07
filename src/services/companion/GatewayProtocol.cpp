#include "services/companion/GatewayProtocol.hpp"

#include <glib.h>

#include <charconv>
#include <cmath>
#include <cstring>
#include <utility>

namespace realmheart::services::companion {
namespace {

// --- JSON parser ---------------------------------------------------------------

struct ParseState {
    std::string_view text;
    std::size_t pos = 0;
    std::string error;

    bool fail(const char* message) {
        if (error.empty()) {
            error = message;
        }
        return false;
    }

    void skip_ws() {
        while (pos < text.size() &&
               (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' || text[pos] == '\r')) {
            ++pos;
        }
    }

    bool consume(char expected) {
        skip_ws();
        if (pos < text.size() && text[pos] == expected) {
            ++pos;
            return true;
        }
        return fail("unexpected character");
    }

    bool parse_literal(std::string_view literal) {
        if (text.substr(pos, literal.size()) == literal) {
            pos += literal.size();
            return true;
        }
        return fail("invalid literal");
    }

    static void append_utf8(std::string& out, std::uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool parse_hex4(std::uint32_t& out) {
        if (pos + 4 > text.size()) {
            return fail("truncated \\u escape");
        }
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text[pos++];
            out <<= 4;
            if (c >= '0' && c <= '9') {
                out |= static_cast<std::uint32_t>(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                out |= static_cast<std::uint32_t>(c - 'a' + 10);
            } else if (c >= 'A' && c <= 'F') {
                out |= static_cast<std::uint32_t>(c - 'A' + 10);
            } else {
                return fail("bad hex digit in \\u escape");
            }
        }
        return true;
    }

    bool parse_string(std::string& out) {
        if (pos >= text.size() || text[pos] != '"') {
            return fail("expected string");
        }
        ++pos;
        out.clear();
        while (pos < text.size()) {
            const char c = text[pos++];
            if (c == '"') {
                if (!g_utf8_validate(out.data(), out.size(), nullptr)) {
                    return fail("invalid UTF-8 in string");
                }
                return true;
            }
            if (c == '\\') {
                if (pos >= text.size()) {
                    return fail("truncated escape");
                }
                const char e = text[pos++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        std::uint32_t cp = 0;
                        if (!parse_hex4(cp)) {
                            return false;
                        }
                        if (cp >= 0xD800 && cp <= 0xDBFF) {
                            // High surrogate: a following \uDC00-\uDFFF completes the pair.
                            if (pos + 1 < text.size() && text[pos] == '\\' && text[pos + 1] == 'u') {
                                pos += 2;
                                std::uint32_t low = 0;
                                if (!parse_hex4(low)) {
                                    return false;
                                }
                                if (low >= 0xDC00 && low <= 0xDFFF) {
                                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                                } else {
                                    return fail("unpaired surrogate");
                                }
                            } else {
                                return fail("unpaired surrogate");
                            }
                        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                            return fail("unpaired low surrogate");
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: return fail("invalid escape");
                }
                continue;
            }
            if (static_cast<unsigned char>(c) < 0x20) {
                return fail("control character in string");
            }
            out.push_back(c);
        }
        return fail("unterminated string");
    }

    bool parse_number(JsonValue& out) {
        const std::size_t start = pos;
        if (pos < text.size() && text[pos] == '-') {
            ++pos;
        }
        while (pos < text.size() &&
               ((text[pos] >= '0' && text[pos] <= '9') || text[pos] == '.' || text[pos] == 'e' ||
                text[pos] == 'E' || text[pos] == '+' || text[pos] == '-')) {
            ++pos;
        }
        if (pos == start) {
            return fail("expected number");
        }
        double value = 0.0;
        const auto* begin = text.data() + start;
        const auto* end = text.data() + pos;
        const auto result = std::from_chars(begin, end, value);
        if (result.ec != std::errc{} || result.ptr != end) {
            return fail("invalid number");
        }
        out = JsonValue(value);
        return true;
    }

    bool parse_value(JsonValue& out, int depth) {
        if (depth > 100) {
            return fail("nesting too deep");
        }
        skip_ws();
        if (pos >= text.size()) {
            return fail("unexpected end of input");
        }
        const char c = text[pos];
        if (c == '{') {
            ++pos;
            JsonValue::Object object;
            skip_ws();
            if (pos < text.size() && text[pos] == '}') {
                ++pos;
                out = JsonValue(std::move(object));
                return true;
            }
            for (;;) {
                skip_ws();
                std::string key;
                if (!parse_string(key)) {
                    return false;
                }
                if (!consume(':')) {
                    return false;
                }
                JsonValue value;
                if (!parse_value(value, depth + 1)) {
                    return false;
                }
                object.emplace_back(std::move(key), std::move(value));
                skip_ws();
                if (pos < text.size() && text[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < text.size() && text[pos] == '}') {
                    ++pos;
                    break;
                }
                return fail("expected ',' or '}' in object");
            }
            out = JsonValue(std::move(object));
            return true;
        }
        if (c == '[') {
            ++pos;
            JsonValue::Array array;
            skip_ws();
            if (pos < text.size() && text[pos] == ']') {
                ++pos;
                out = JsonValue(std::move(array));
                return true;
            }
            for (;;) {
                JsonValue value;
                if (!parse_value(value, depth + 1)) {
                    return false;
                }
                array.push_back(std::move(value));
                skip_ws();
                if (pos < text.size() && text[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < text.size() && text[pos] == ']') {
                    ++pos;
                    break;
                }
                return fail("expected ',' or ']' in array");
            }
            out = JsonValue(std::move(array));
            return true;
        }
        if (c == '"') {
            std::string value;
            if (!parse_string(value)) {
                return false;
            }
            out = JsonValue(std::move(value));
            return true;
        }
        if (c == 't') {
            if (!parse_literal("true")) {
                return false;
            }
            out = JsonValue(true);
            return true;
        }
        if (c == 'f') {
            if (!parse_literal("false")) {
                return false;
            }
            out = JsonValue(false);
            return true;
        }
        if (c == 'n') {
            if (!parse_literal("null")) {
                return false;
            }
            out = JsonValue(nullptr);
            return true;
        }
        return parse_number(out);
    }
};

void dump_escaped(const std::string& text, std::string& out) {
    out.push_back('"');
    for (const char raw : text) {
        const auto c = static_cast<unsigned char>(raw);
        switch (raw) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    g_snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(raw);
                }
                break;
        }
    }
    out.push_back('"');
}

void dump_number(double value, std::string& out) {
    if (!std::isfinite(value)) {
        out += "null"; // JSON has no inf/nan literals; never emit invalid JSON
        return;
    }
    if (std::floor(value) == value && std::fabs(value) < 9.0e15) {
        out += std::to_string(static_cast<long long>(value));
        return;
    }
    char buf[40];
    const auto result = std::to_chars(buf, buf + sizeof(buf), value);
    out.append(buf, result.ptr);
}

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::string trim_view(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
        text.remove_suffix(1);
    }
    return std::string(text);
}

} // namespace

// --- JsonValue -----------------------------------------------------------------

const JsonValue* JsonValue::find(std::string_view key) const {
    if (!is_object()) {
        return nullptr;
    }
    for (const auto& [k, v] : std::get<Object>(storage_)) {
        if (k == key) {
            return &v;
        }
    }
    return nullptr;
}

const JsonValue::Array* JsonValue::as_array() const {
    if (is_array()) {
        return &std::get<Array>(storage_);
    }
    return nullptr;
}

std::string JsonValue::as_string(std::string_view fallback) const {
    if (is_string()) {
        return std::get<std::string>(storage_);
    }
    return std::string(fallback);
}

double JsonValue::as_number(double fallback) const {
    if (is_number()) {
        return std::get<double>(storage_);
    }
    if (is_bool()) {
        return std::get<bool>(storage_) ? 1.0 : 0.0;
    }
    return fallback;
}

long long JsonValue::as_int(long long fallback) const {
    if (is_number()) {
        const double value = std::get<double>(storage_);
        // Out-of-range/NaN double→integer conversion is UB; fall back instead.
        if (!std::isfinite(value) || value >= 9223372036854775808.0 || value < -9223372036854775808.0) {
            return fallback;
        }
        return static_cast<long long>(value);
    }
    return fallback;
}

bool JsonValue::as_bool(bool fallback) const {
    if (is_bool()) {
        return std::get<bool>(storage_);
    }
    return fallback;
}

std::string JsonValue::dump() const {
    std::string out;
    if (is_null()) {
        out += "null";
    } else if (is_bool()) {
        out += std::get<bool>(storage_) ? "true" : "false";
    } else if (is_number()) {
        dump_number(std::get<double>(storage_), out);
    } else if (is_string()) {
        dump_escaped(std::get<std::string>(storage_), out);
    } else if (is_array()) {
        out.push_back('[');
        bool first = true;
        for (const JsonValue& item : std::get<Array>(storage_)) {
            if (!first) {
                out.push_back(',');
            }
            first = false;
            out += item.dump();
        }
        out.push_back(']');
    } else {
        out.push_back('{');
        bool first = true;
        for (const auto& [key, value] : std::get<Object>(storage_)) {
            if (!first) {
                out.push_back(',');
            }
            first = false;
            dump_escaped(key, out);
            out.push_back(':');
            out += value.dump();
        }
        out.push_back('}');
    }
    return out;
}

std::optional<JsonValue> JsonValue::parse(std::string_view text, std::string* error) {
    ParseState state{text, 0, {}};
    JsonValue value;
    if (!state.parse_value(value, 0)) {
        if (error != nullptr) {
            *error = state.error;
        }
        return std::nullopt;
    }
    state.skip_ws();
    if (state.pos != text.size()) {
        if (error != nullptr) {
            *error = "trailing characters after JSON value";
        }
        return std::nullopt;
    }
    return value;
}

// --- WebSocket codec -------------------------------------------------------------

std::vector<std::uint8_t> encode_ws_frame(bool fin, std::uint8_t opcode, const void* data,
                                          std::size_t len,
                                          const std::optional<std::array<std::uint8_t, 4>>& mask_key) {
    std::vector<std::uint8_t> out;
    out.reserve(len + 14);
    out.push_back(static_cast<std::uint8_t>((fin ? 0x80 : 0x00) | (opcode & 0x0F)));
    const std::uint8_t mask_bit = mask_key.has_value() ? 0x80 : 0x00;
    if (len < 126) {
        out.push_back(static_cast<std::uint8_t>(mask_bit | len));
    } else if (len <= 0xFFFF) {
        out.push_back(static_cast<std::uint8_t>(mask_bit | 126));
        out.push_back(static_cast<std::uint8_t>((len >> 8) & 0xFF));
        out.push_back(static_cast<std::uint8_t>(len & 0xFF));
    } else {
        out.push_back(static_cast<std::uint8_t>(mask_bit | 127));
        for (int shift = 56; shift >= 0; shift -= 8) {
            out.push_back(static_cast<std::uint8_t>((len >> shift) & 0xFF));
        }
    }
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    if (mask_key.has_value()) {
        out.insert(out.end(), mask_key->begin(), mask_key->end());
        for (std::size_t i = 0; i < len; ++i) {
            out.push_back(static_cast<std::uint8_t>(bytes[i] ^ (*mask_key)[i % 4]));
        }
    } else if (len > 0) {
        out.insert(out.end(), bytes, bytes + len);
    }
    return out;
}

void WsDecoder::feed(const std::uint8_t* data, std::size_t len) {
    if (error_ || len == 0) {
        return;
    }
    // A frame larger than the cap can never complete legally; refuse to grow
    // the buffer past cap+header allowance instead of accumulating forever.
    if (len > kMaxWsPayloadBytes + 14 || buffer_.size() + len > kMaxWsPayloadBytes + 14) {
        error_ = true;
        error_message_ = "decoder buffer exceeds size cap";
        return;
    }
    buffer_.insert(buffer_.end(), data, data + len);
}

std::optional<WsFrame> WsDecoder::next_frame() {
    if (error_ || buffer_.size() < 2) {
        return std::nullopt;
    }
    const std::uint8_t b0 = buffer_[0];
    const std::uint8_t b1 = buffer_[1];
    const bool fin = (b0 & 0x80) != 0;
    const std::uint8_t rsv = b0 & 0x70;
    const std::uint8_t opcode = b0 & 0x0F;
    const bool masked = (b1 & 0x80) != 0;
    if (masked != expect_masked_) {
        error_ = true;
        error_message_ = "frame masking does not match connection direction";
        return std::nullopt;
    }
    std::uint64_t payload_len = b1 & 0x7F;
    std::size_t header = 2;

    if (rsv != 0) {
        error_ = true;
        error_message_ = "rsv bits set without negotiated extensions";
        return std::nullopt;
    }
    if (payload_len == 126) {
        if (buffer_.size() < header + 2) {
            return std::nullopt;
        }
        payload_len = (static_cast<std::uint64_t>(buffer_[header]) << 8) | buffer_[header + 1];
        header += 2;
        if (payload_len < 126) {
            error_ = true;
            error_message_ = "non-minimal 126-form length";
            return std::nullopt;
        }
    } else if (payload_len == 127) {
        if (buffer_.size() < header + 8) {
            return std::nullopt;
        }
        if ((buffer_[header] & 0x80) != 0) {
            error_ = true;
            error_message_ = "127-form length with MSB set";
            return std::nullopt;
        }
        payload_len = 0;
        for (int i = 0; i < 8; ++i) {
            payload_len = (payload_len << 8) | buffer_[header + i];
        }
        header += 8;
        if (payload_len < 65536) {
            error_ = true;
            error_message_ = "non-minimal 127-form length";
            return std::nullopt;
        }
    }
    if (payload_len > kMaxWsPayloadBytes) {
        error_ = true;
        error_message_ = "frame payload exceeds size cap";
        return std::nullopt;
    }

    const bool is_control = opcode >= 0x8;
    if (is_control && (!fin || payload_len > 125)) {
        error_ = true;
        error_message_ = "fragmented or oversized control frame";
        return std::nullopt;
    }
    const bool known_opcode = opcode == kWsContinuation || opcode == kWsText || opcode == kWsBinary ||
                              opcode == kWsClose || opcode == kWsPing || opcode == kWsPong;
    if (!known_opcode) {
        error_ = true;
        error_message_ = "unknown or reserved opcode";
        return std::nullopt;
    }

    std::array<std::uint8_t, 4> mask_key{};
    if (masked) {
        if (buffer_.size() < header + 4) {
            return std::nullopt;
        }
        std::memcpy(mask_key.data(), buffer_.data() + header, 4);
        header += 4;
    }
    if (buffer_.size() < header || payload_len > buffer_.size() - header) {
        return std::nullopt; // incomplete: wait for more bytes (overflow-safe check)
    }

    WsFrame frame;
    frame.fin = fin;
    frame.opcode = opcode;
    frame.payload.assign(buffer_.begin() + static_cast<std::ptrdiff_t>(header),
                         buffer_.begin() + static_cast<std::ptrdiff_t>(header + payload_len));
    if (masked) {
        for (std::size_t i = 0; i < frame.payload.size(); ++i) {
            frame.payload[i] = static_cast<std::uint8_t>(frame.payload[i] ^ mask_key[i % 4]);
        }
    }
    buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(header + payload_len));
    return frame;
}

std::optional<WsFrame> WsMessageAssembler::feed(const WsFrame& frame) {
    if (error_) {
        return std::nullopt;
    }
    if (frame.opcode == kWsContinuation) {
        if (!in_fragment_) {
            error_ = true;
            error_message_ = "stray continuation frame";
            return std::nullopt;
        }
        if (frame.payload.size() > kMaxWsMessageBytes - data_.size()) {
            error_ = true;
            error_message_ = "reassembled message exceeds size cap";
            return std::nullopt;
        }
        data_.insert(data_.end(), frame.payload.begin(), frame.payload.end());
        if (!frame.fin) {
            return std::nullopt;
        }
        WsFrame done;
        done.fin = true;
        done.opcode = opcode_;
        done.payload = std::move(data_);
        data_.clear();
        in_fragment_ = false;
        return done;
    }
    if (frame.opcode == kWsText || frame.opcode == kWsBinary) {
        if (in_fragment_) {
            error_ = true;
            error_message_ = "data frame during fragmented message";
            return std::nullopt;
        }
        if (frame.payload.size() > kMaxWsMessageBytes) {
            error_ = true;
            error_message_ = "message exceeds size cap";
            return std::nullopt;
        }
        if (frame.fin) {
            return frame;
        }
        in_fragment_ = true;
        opcode_ = frame.opcode;
        data_ = frame.payload;
        return std::nullopt;
    }
    return std::nullopt; // control frames handled by the caller
}

// --- Handshake -------------------------------------------------------------------

std::string websocket_key_from_bytes(const std::array<std::uint8_t, 16>& nonce) {
    return g_base64_encode(nonce.data(), nonce.size());
}

std::string websocket_accept_key(std::string_view sec_websocket_key_base64) {
    std::string combined(sec_websocket_key_base64);
    combined += "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    GChecksum* checksum = g_checksum_new(G_CHECKSUM_SHA1);
    g_checksum_update(checksum, reinterpret_cast<const guchar*>(combined.data()), combined.size());
    std::array<guchar, 20> digest{}; // SHA-1 digest size
    gsize digest_len = digest.size();
    g_checksum_get_digest(checksum, digest.data(), &digest_len);
    g_checksum_free(checksum);
    return g_base64_encode(digest.data(), digest_len);
}

std::string build_handshake_request(const HandshakeRequestInput& input) {
    const auto clean_field = [](const std::string& field) {
        return field.find_first_of("\r\n") == std::string::npos;
    };
    if (input.host.empty() || input.key_base64.empty() || !clean_field(input.host) ||
        !clean_field(input.path) || !clean_field(input.key_base64)) {
        return {};
    }
    for (const std::string& protocol : input.subprotocols) {
        if (!clean_field(protocol) || protocol.find(' ') != std::string::npos ||
            protocol.find(',') != std::string::npos) {
            return {};
        }
    }
    std::string out = "GET " + input.path + " HTTP/1.1\r\n";
    out += "Host: " + input.host;
    if (input.port != 0) {
        out += ":" + std::to_string(input.port);
    }
    out += "\r\n";
    out += "Upgrade: websocket\r\n";
    out += "Connection: Upgrade\r\n";
    out += "Sec-WebSocket-Key: " + input.key_base64 + "\r\n";
    out += "Sec-WebSocket-Version: 13\r\n";
    if (!input.subprotocols.empty()) {
        out += "Sec-WebSocket-Protocol: ";
        for (std::size_t i = 0; i < input.subprotocols.size(); ++i) {
            if (i > 0) {
                out += ", ";
            }
            out += input.subprotocols[i];
        }
        out += "\r\n";
    }
    out += "\r\n";
    return out;
}

HandshakeResponse parse_handshake_response(std::string_view response) {
    HandshakeResponse result;
    const std::size_t end = response.find("\r\n\r\n");
    if (end == std::string_view::npos) {
        result.header_bytes = 0;
        return result;
    }
    result.header_bytes = end + 4;
    const std::string_view head = response.substr(0, end);

    // Status line: HTTP/1.1 101 ...
    const std::size_t line_end = head.find("\r\n");
    const std::string_view status_line = head.substr(0, line_end);
    const std::size_t sp1 = status_line.find(' ');
    if (sp1 != std::string_view::npos) {
        const std::size_t sp2 = status_line.find(' ', sp1 + 1);
        const std::string_view code = status_line.substr(
            sp1 + 1, sp2 == std::string_view::npos ? std::string_view::npos : sp2 - sp1 - 1);
        if (!code.empty() && code.size() <= 9) {
            long long value = 0;
            const auto parsed = std::from_chars(code.data(), code.data() + code.size(), value);
            if (parsed.ec == std::errc{}) {
                result.status = static_cast<int>(value);
            }
        }
    }

    bool has_upgrade = false;
    bool has_connection_upgrade = false;
    std::size_t pos = line_end == std::string_view::npos ? head.size() : line_end + 2;
    while (pos < head.size()) {
        const std::size_t next = head.find("\r\n", pos);
        const std::string_view line =
            head.substr(pos, next == std::string_view::npos ? std::string_view::npos : next - pos);
        const std::size_t colon = line.find(':');
        if (colon != std::string_view::npos) {
            const std::string name = trim_view(line.substr(0, colon));
            const std::string value = trim_view(line.substr(colon + 1));
            if (iequals(name, "sec-websocket-accept")) {
                result.accept = value;
            } else if (iequals(name, "sec-websocket-protocol")) {
                result.subprotocol = value;
            } else if (iequals(name, "upgrade")) {
                has_upgrade = iequals(value, "websocket");
            } else if (iequals(name, "connection")) {
                // Token list ("keep-alive, Upgrade"): exact token match, not substring.
                std::size_t token_pos = 0;
                const std::string_view value_view(value);
                while (token_pos <= value_view.size()) {
                    const std::size_t comma = value_view.find(',', token_pos);
                    const std::string token = trim_view(value_view.substr(
                        token_pos,
                        comma == std::string_view::npos ? std::string_view::npos : comma - token_pos));
                    if (iequals(token, "upgrade")) {
                        has_connection_upgrade = true;
                    }
                    if (comma == std::string_view::npos) {
                        break;
                    }
                    token_pos = comma + 1;
                }
            }
        }
        if (next == std::string_view::npos) {
            break;
        }
        pos = next + 2;
    }
    result.upgrade_ok = result.status == 101 && has_upgrade && has_connection_upgrade;
    return result;
}

// --- URL parsing -------------------------------------------------------------------

std::optional<WsUrl> parse_ws_url(std::string_view url) {
    WsUrl out;
    std::string_view rest;
    if (url.starts_with("ws://")) {
        rest = url.substr(5);
    } else if (url.starts_with("wss://")) {
        out.secure = true;
        rest = url.substr(6);
    } else {
        return std::nullopt;
    }
    const std::size_t slash = rest.find('/');
    const std::string_view authority = slash == std::string_view::npos ? rest : rest.substr(0, slash);
    out.path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        return std::nullopt; // empty authority or userinfo: never dial either
    }
    if (authority.front() == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string_view::npos) {
            return std::nullopt;
        }
        out.host = std::string(authority.substr(1, close - 1));
        if (close + 1 < authority.size() && authority[close + 1] == ':') {
            long long port = 0;
            const auto parsed = std::from_chars(authority.data() + close + 2,
                                                authority.data() + authority.size(), port);
            if (parsed.ec != std::errc{} || parsed.ptr != authority.data() + authority.size() ||
                port <= 0 || port > 65535) {
                return std::nullopt;
            }
            out.port = static_cast<int>(port);
        } else if (close + 1 < authority.size()) {
            return std::nullopt; // trailing junk after the bracketed host
        }
    } else {
        const std::size_t colon = authority.rfind(':');
        if (colon != std::string_view::npos) {
            long long port = 0;
            const auto parsed = std::from_chars(authority.data() + colon + 1,
                                                authority.data() + authority.size(), port);
            if (parsed.ec != std::errc{} || parsed.ptr != authority.data() + authority.size() ||
                port <= 0 || port > 65535) {
                return std::nullopt;
            }
            out.port = static_cast<int>(port);
            out.host = std::string(authority.substr(0, colon));
        } else {
            out.host = std::string(authority);
        }
    }
    if (out.host.empty()) {
        return std::nullopt;
    }
    if (out.port == 0) {
        out.port = out.secure ? 443 : 80;
    }
    return out;
}

// --- RPC envelopes -----------------------------------------------------------------

std::string build_rpc_request(long long id, const std::string& method, JsonValue params) {
    JsonValue::Object root;
    root.emplace_back("jsonrpc", JsonValue("2.0"));
    root.emplace_back("id", JsonValue(id));
    root.emplace_back("method", JsonValue(method));
    root.emplace_back("params", std::move(params));
    return JsonValue(std::move(root)).dump();
}

std::string build_control_request(long long id, const std::string& verb, JsonValue params) {
    JsonValue::Object root;
    root.emplace_back("protocol", JsonValue(1));
    root.emplace_back("id", JsonValue(id));
    root.emplace_back("verb", JsonValue(verb));
    root.emplace_back("params", std::move(params));
    return JsonValue(std::move(root)).dump();
}

std::optional<RpcMessage> parse_rpc_message(std::string_view text) {
    const auto parsed = JsonValue::parse(text);
    if (!parsed.has_value() || !parsed->is_object()) {
        return std::nullopt;
    }
    RpcMessage message;
    if (const JsonValue* id = parsed->find("id"); id != nullptr && !id->is_null()) {
        message.has_id = true;
        message.id = id->as_int(0);
        message.is_response = parsed->find("method") == nullptr;
    }
    if (const JsonValue* method = parsed->find("method"); method != nullptr) {
        message.method = method->as_string();
        message.is_response = false;
    }
    if (const JsonValue* result = parsed->find("result"); result != nullptr) {
        message.result = *result;
    }
    if (const JsonValue* params = parsed->find("params"); params != nullptr) {
        message.params = *params;
    }
    if (const JsonValue* error = parsed->find("error"); error != nullptr && error->is_object()) {
        message.has_error = true;
        if (const JsonValue* code = error->find("code"); code != nullptr) {
            message.error_code = code->as_int(0);
        }
        if (const JsonValue* msg = error->find("message"); msg != nullptr) {
            message.error_message = msg->as_string();
        }
        message.is_response = true;
    }
    return message;
}

} // namespace realmheart::services::companion
