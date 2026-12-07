#include "services/companion/GatewayProtocol.hpp"

#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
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

std::string payload_string(const WsFrame& frame) {
    return std::string(frame.payload.begin(), frame.payload.end());
}

void test_json_parse_and_accessors() {
    const auto value = JsonValue::parse(
        R"({"a":[1,2.5,true,null,"x"],"b":{"c":-3},"nested":{"deep":[[]]}})");
    require(value.has_value(), "nested document parses");
    require(value->is_object(), "root is object");
    const JsonValue* a = value->find("a");
    require(a != nullptr && a->is_array(), "array field present");
    const JsonValue* b = value->find("b");
    require(b != nullptr && b->find("c") != nullptr && b->find("c")->as_int() == -3, "nested int field");
    require(value->find("missing") == nullptr, "missing key returns nullptr");
    require(!value->find("a")->find("x"), "find on non-object returns nullptr");
}

void test_json_round_trip_and_escapes() {
    const std::string original = "quote \" backslash \\ newline \n tab \t ctrl \x01";
    JsonValue value(original);
    const std::string dumped = value.dump();
    require(dumped.find("\\u0001") != std::string::npos, "control char escaped as \\u0001");
    const auto reparsed = JsonValue::parse(dumped);
    require(reparsed.has_value() && *reparsed == value, "string round-trips through dump/parse");

    const auto doc = JsonValue::parse(R"({"k":"v","n":-0.5,"big":123456789,"e":1e3})");
    require(doc.has_value(), "numbers document parses");
    require(doc->find("e")->as_number() == 1000.0, "exponent number parses");
    const auto doc2 = JsonValue::parse(doc->dump());
    require(doc2.has_value() && *doc2 == *doc, "document round-trips");

    const auto unicode = JsonValue::parse(R"("Aé😀")");
    require(unicode.has_value(), "unicode escapes parse");
    require(unicode->as_string() == std::string("A\xc3\xa9\xf0\x9f\x98\x80"),
            "\\u escapes and surrogate pairs decode to UTF-8");
}

void test_json_rejections() {
    require(!JsonValue::parse("{\"a\":1} trailing").has_value(), "trailing junk rejected");
    require(!JsonValue::parse("\"unterminated").has_value(), "unterminated string rejected");
    require(!JsonValue::parse("tru").has_value(), "bad literal rejected");
    require(!JsonValue::parse("[1,]").has_value(), "trailing comma rejected");
    require(!JsonValue::parse("").has_value(), "empty input rejected");
    require(!JsonValue::parse("{\"a\":}").has_value(), "missing value rejected");
}

void test_ws_rfc_vectors() {
    const std::array<std::uint8_t, 4> mask{0x37, 0xfa, 0x21, 0x3d};
    const auto masked = encode_ws_frame(true, kWsText, std::string_view("Hello"), mask);
    const std::vector<std::uint8_t> expected_masked = {0x81, 0x85, 0x37, 0xfa, 0x21, 0x3d,
                                                       0x7f, 0x9f, 0x4d, 0x51, 0x58};
    require(masked == expected_masked, "RFC6455 masked Hello vector");

    const auto plain = encode_ws_frame(true, kWsText, std::string_view("Hello"), std::nullopt);
    const std::vector<std::uint8_t> expected_plain = {0x81, 0x05, 'H', 'e', 'l', 'l', 'o'};
    require(plain == expected_plain, "RFC6455 unmasked Hello vector");

    WsDecoder decoder(true);
    decoder.feed(masked.data(), masked.size());
    const auto frame = decoder.next_frame();
    require(frame.has_value() && frame->fin && frame->opcode == kWsText, "masked vector decodes");
    require(frame.has_value() && payload_string(*frame) == "Hello", "masked payload unmasked correctly");
    require(!decoder.next_frame().has_value() && !decoder.error(), "decoder drains cleanly");
}

void test_ws_fragmentation_and_clients() {
    const std::array<std::uint8_t, 4> mask{0x01, 0x02, 0x03, 0x04};
    const auto part1 = encode_ws_frame(false, kWsText, std::string_view("Hel"), mask);
    const auto part2 = encode_ws_frame(true, kWsContinuation, std::string_view("lo"), mask);

    WsDecoder decoder(true);
    WsMessageAssembler assembler;
    std::optional<WsFrame> message;
    for (const std::uint8_t byte : part1) {
        decoder.feed(&byte, 1);
        if (const auto frame = decoder.next_frame()) {
            message = assembler.feed(*frame);
        }
    }
    require(!message.has_value(), "first fragment does not complete a message");
    decoder.feed(part2.data(), part2.size());
    while (const auto frame = decoder.next_frame()) {
        if (auto done = assembler.feed(*frame)) {
            message = done;
        }
    }
    require(message.has_value() && payload_string(*message) == "Hello", "fragments reassemble");
    require(message.has_value() && message->opcode == kWsText, "reassembled opcode is the first frame's");

    // Extended length (126) round-trip.
    const std::string big(200, 'a');
    const auto encoded = encode_ws_frame(true, kWsText, std::string_view(big), std::nullopt);
    require(encoded.size() == 204 && encoded[1] == 126, "126 extended length used for 200 bytes");
    WsDecoder big_decoder;
    big_decoder.feed(encoded.data(), encoded.size());
    const auto big_frame = big_decoder.next_frame();
    require(big_frame.has_value() && payload_string(*big_frame) == big, "200-byte payload round-trips");
}

void test_ws_control_and_errors() {
    const auto ping = encode_ws_frame(true, kWsPing, std::string_view("hb"), std::nullopt);
    WsDecoder decoder;
    decoder.feed(ping.data(), ping.size());
    const auto frame = decoder.next_frame();
    require(frame.has_value() && frame->opcode == kWsPing && payload_string(*frame) == "hb",
            "ping frame decodes");

    WsDecoder rsv_decoder;
    const std::uint8_t rsv_frame[] = {0xC1, 0x00}; // RSV1 set, zero-length text
    rsv_decoder.feed(rsv_frame, sizeof(rsv_frame));
    require(!rsv_decoder.next_frame().has_value() && rsv_decoder.error(), "RSV bits rejected");

    WsDecoder frag_control;
    const auto frag_ping = encode_ws_frame(false, kWsPing, std::string_view("x"), std::nullopt);
    frag_control.feed(frag_ping.data(), frag_ping.size());
    require(!frag_control.next_frame().has_value() && frag_control.error(),
            "fragmented control frame rejected");
}

void test_handshake_helpers() {
    require(websocket_accept_key("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=",
            "RFC6455 accept vector");
    const std::array<std::uint8_t, 16> nonce = {'0', '1', '2', '3', '4', '5', '6', '7',
                                                '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'};
    require(websocket_key_from_bytes(nonce) == "MDEyMzQ1Njc4OWFiY2RlZg==", "key base64 encoding");

    HandshakeRequestInput input;
    input.host = "127.0.0.1";
    input.port = 41609;
    input.path = "/api/ws";
    input.subprotocols = {"hermes-gateway-v1", "hermes-gateway-ticket.ABC"};
    input.key_base64 = "MDEyMzQ1Njc4OWFiY2RlZg==";
    const std::string request = build_handshake_request(input);
    require(request.rfind("GET /api/ws HTTP/1.1\r\n", 0) == 0, "request line");
    require(request.find("Host: 127.0.0.1:41609\r\n") != std::string::npos, "host header with port");
    require(request.find("Sec-WebSocket-Protocol: hermes-gateway-v1, hermes-gateway-ticket.ABC\r\n") !=
                std::string::npos,
            "subprotocols joined");
    require(request.find("\r\n\r\n") == request.size() - 4, "request ends with blank line");

    const std::string response =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
        "Sec-WebSocket-Protocol: hermes-gateway-v1\r\n"
        "\r\n";
    const HandshakeResponse parsed = parse_handshake_response(response);
    require(parsed.upgrade_ok && parsed.status == 101, "101 response accepted");
    require(parsed.accept == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", "accept header parsed");
    require(parsed.subprotocol == "hermes-gateway-v1", "subprotocol parsed");
    require(parsed.header_bytes == response.size(), "header length covers whole response");

    const HandshakeResponse refused = parse_handshake_response("HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
    require(!refused.upgrade_ok && refused.status == 200, "non-101 response refused");

    const HandshakeResponse not_upgrade = parse_handshake_response(
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: NotUpgrade\r\n\r\n");
    require(!not_upgrade.upgrade_ok, "Connection substring does not count as upgrade token");
    const HandshakeResponse token_list = parse_handshake_response(
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: keep-alive, Upgrade\r\n\r\n");
    require(token_list.upgrade_ok, "Connection token list parsed");

    HandshakeRequestInput hostile = input;
    hostile.host = "127.0.0.1\r\nInjected: yes";
    require(build_handshake_request(hostile).empty(), "CRLF in handshake host rejected");
}

void test_ws_url_parsing() {
    const auto full = parse_ws_url("ws://127.0.0.1:41609/api/ws");
    require(full.has_value() && full->host == "127.0.0.1" && full->port == 41609 && full->path == "/api/ws" &&
                !full->secure,
            "loopback ws url parses");
    const auto defaulted = parse_ws_url("ws://localhost/api/ws");
    require(defaulted.has_value() && defaulted->port == 80 && defaulted->host == "localhost",
            "default ws port applied");
    const auto secure = parse_ws_url("wss://example.test:8443/socket");
    require(secure.has_value() && secure->secure && secure->port == 8443, "wss classified secure");
    require(!parse_ws_url("http://127.0.0.1/api/ws").has_value(), "http scheme rejected");
    require(!parse_ws_url("ws://").has_value(), "empty authority rejected");
    require(!parse_ws_url("ws://127.0.0.1:notaport/api").has_value(), "bad port rejected");
    require(!parse_ws_url("ws://user@127.0.0.1:9/api/ws").has_value(), "userinfo rejected");
    require(!parse_ws_url("ws://[::1]junk/api").has_value(), "trailing junk after bracket rejected");
    require(!parse_ws_url("ws://[::1]:99999/api").has_value(), "out-of-range v6 port rejected");
    const auto v6 = parse_ws_url("ws://[::1]:41609/api/ws");
    require(v6.has_value() && v6->host == "::1" && v6->port == 41609, "bracketed v6 parses");
}

void test_rpc_envelopes() {
    JsonValue::Object params;
    params.emplace_back("session_id", JsonValue("s-1"));
    params.emplace_back("text", JsonValue("hello"));
    const std::string request = build_rpc_request(7, "prompt.submit", JsonValue(std::move(params)));
    const auto parsed_request = parse_rpc_message(request);
    require(parsed_request.has_value() && !parsed_request->is_response, "request parses as request");
    require(parsed_request.has_value() && parsed_request->id == 7, "request id round-trips");
    require(parsed_request.has_value() && parsed_request->method == "prompt.submit", "method round-trips");
    require(parsed_request.has_value() && parsed_request->params.find("text") != nullptr &&
                parsed_request->params.find("text")->as_string() == "hello",
            "params round-trip");

    const auto control = build_control_request(
        1, "session-ticket",
        JsonValue(JsonValue::Object{std::pair<std::string, JsonValue>("purpose", JsonValue("interactive"))}));
    const auto control_parsed = parse_rpc_message(control);
    require(control_parsed.has_value() && control_parsed->params.find("purpose") != nullptr,
            "control envelope carries params");
    const auto control_doc = JsonValue::parse(control);
    require(control_doc.has_value() && control_doc->find("protocol") != nullptr &&
                control_doc->find("protocol")->as_int() == 1 &&
                control_doc->find("verb") != nullptr &&
                control_doc->find("verb")->as_string() == "session-ticket",
            "control envelope verb/protocol fields");

    const auto response = parse_rpc_message(R"({"jsonrpc":"2.0","id":7,"result":{"pong":true}})");
    require(response.has_value() && response->is_response && response->id == 7, "response classified");
    require(response.has_value() && response->result.find("pong") != nullptr &&
                response->result.find("pong")->as_bool(),
            "response result parsed");

    const auto error_response =
        parse_rpc_message(R"({"jsonrpc":"2.0","id":3,"error":{"code":4001,"message":"invalid_params"}})");
    require(error_response.has_value() && error_response->has_error &&
                error_response->error_code == 4001 &&
                error_response->error_message == "invalid_params",
            "error response parsed");

    const auto notification = parse_rpc_message(R"({"jsonrpc":"2.0","method":"session.usage","params":{"x":1}})");
    require(notification.has_value() && !notification->is_response &&
                notification->method == "session.usage",
            "server notification classified");
}

void test_decoder_hardening() {
    const std::array<std::uint8_t, 4> mask{0x37, 0xfa, 0x21, 0x3d};
    const auto masked = encode_ws_frame(true, kWsText, std::string_view("Hello"), mask);
    {
        WsDecoder client_side; // expect_masked=false: masked server frames are protocol errors
        client_side.feed(masked.data(), masked.size());
        require(!client_side.next_frame().has_value() && client_side.error(),
                "masked frame rejected by client-side decoder");
    }
    {
        const auto plain = encode_ws_frame(true, kWsText, std::string_view("Hello"), std::nullopt);
        WsDecoder server_side(true); // expect_masked=true: unmasked client frames are errors
        server_side.feed(plain.data(), plain.size());
        require(!server_side.next_frame().has_value() && server_side.error(),
                "unmasked frame rejected by server-side decoder");
    }
    {
        // 127-form with MSB set must be rejected, not wrap into a huge length.
        const std::uint8_t header[] = {0x81, 0x7F, 0x80, 0, 0, 0, 0, 0, 0, 0};
        WsDecoder decoder;
        decoder.feed(header, sizeof(header));
        require(!decoder.next_frame().has_value() && decoder.error(), "127-form MSB rejected");
    }
    {
        // Non-minimal 126-form for a 5-byte payload.
        const std::uint8_t frame[] = {0x81, 126, 0, 5, 'H', 'e', 'l', 'l', 'o'};
        WsDecoder decoder;
        decoder.feed(frame, sizeof(frame));
        require(!decoder.next_frame().has_value() && decoder.error(), "non-minimal 126-form rejected");
    }
    {
        // Declared length above the cap is an error at header time, not "incomplete".
        const std::uint64_t huge = kMaxWsPayloadBytes + 1;
        std::uint8_t header[10] = {0x81, 127};
        for (int i = 0; i < 8; ++i) {
            header[2 + i] = static_cast<std::uint8_t>((huge >> (56 - 8 * i)) & 0xFF);
        }
        WsDecoder decoder;
        decoder.feed(header, sizeof(header));
        require(!decoder.next_frame().has_value() && decoder.error(), "over-cap declared length rejected");
    }
    {
        WsMessageAssembler assembler;
        WsFrame stray;
        stray.opcode = kWsContinuation;
        stray.payload = {'x'};
        require(!assembler.feed(stray).has_value() && assembler.error(), "stray continuation is an error");
    }
    {
        WsMessageAssembler assembler;
        WsFrame first;
        first.fin = false;
        first.opcode = kWsText;
        first.payload = {'H', 'i'};
        require(!assembler.feed(first).has_value() && !assembler.error(), "fragment start accepted");
        WsFrame intruder;
        intruder.fin = true;
        intruder.opcode = kWsText;
        intruder.payload = {'x'};
        require(!assembler.feed(intruder).has_value() && assembler.error(),
                "data frame mid-fragment is an error");
    }
    {
        WsMessageAssembler assembler;
        WsFrame first;
        first.fin = false;
        first.opcode = kWsText;
        first.payload.assign(static_cast<std::size_t>(9ull * 1024 * 1024), 'a');
        require(!assembler.feed(first).has_value() && !assembler.error(), "9MiB fragment accepted");
        WsFrame second;
        second.fin = true;
        second.opcode = kWsContinuation;
        second.payload.assign(static_cast<std::size_t>(9ull * 1024 * 1024), 'b');
        require(!assembler.feed(second).has_value() && assembler.error(),
                "reassembly over the message cap is an error");
    }
}

void test_decoder_boundaries() {
    const auto roundtrip = [](std::size_t size) {
        const std::string payload(size, 'a');
        const auto encoded = encode_ws_frame(true, kWsText, std::string_view(payload), std::nullopt);
        WsDecoder decoder;
        decoder.feed(encoded.data(), encoded.size());
        const auto frame = decoder.next_frame();
        return frame.has_value() && frame->payload.size() == size && !decoder.error();
    };
    require(roundtrip(125), "125-byte short-form frame decodes");
    require(roundtrip(126), "126-byte extended-form frame decodes");
    require(roundtrip(65535), "65535-byte 126-form frame decodes");
    require(roundtrip(65536), "65536-byte 127-form frame decodes");
    require(roundtrip(static_cast<std::size_t>(kMaxWsPayloadBytes)), "exactly-cap frame decodes");

    {
        const std::uint8_t reserved[] = {0x8B, 0x00}; // FIN + reserved control opcode 0xB
        WsDecoder decoder;
        decoder.feed(reserved, sizeof(reserved));
        require(!decoder.next_frame().has_value() && decoder.error(), "reserved control opcode rejected");
    }
    {
        // Fed without ever decoding a complete frame, the buffer is capped.
        WsDecoder decoder;
        const std::vector<std::uint8_t> chunk(1024 * 1024, 0x61);
        for (int i = 0; i < 20 && !decoder.error(); ++i) {
            decoder.feed(chunk.data(), chunk.size());
        }
        require(decoder.error(), "unbounded feed past the cap is an error");
    }
}

void test_json_invariants() {
    require(!JsonValue::parse(R"("\uDC00")").has_value(), "lone low surrogate rejected");
    std::string invalid_utf8 = "\"";
    invalid_utf8.push_back(static_cast<char>(0xFF));
    invalid_utf8.push_back('"');
    require(!JsonValue::parse(invalid_utf8).has_value(), "invalid raw UTF-8 rejected");
    const auto huge = JsonValue::parse("1e30");
    require(huge.has_value() && huge->as_int(42) == 42, "as_int falls back out of range instead of UB");
    require(JsonValue(std::numeric_limits<double>::infinity()).dump() == "null",
            "non-finite dump emits null, never invalid JSON");
}

} // namespace

int main() {
    test_json_parse_and_accessors();
    test_json_round_trip_and_escapes();
    test_json_rejections();
    test_ws_rfc_vectors();
    test_ws_fragmentation_and_clients();
    test_ws_control_and_errors();
    test_handshake_helpers();
    test_ws_url_parsing();
    test_decoder_hardening();
    test_decoder_boundaries();
    test_json_invariants();
    test_rpc_envelopes();

    std::cout << "Gateway protocol tests passed (" << g_checks << " checks)\n";
    return 0;
}
