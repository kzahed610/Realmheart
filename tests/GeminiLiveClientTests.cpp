#include "services/companion/GeminiLiveClient.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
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

std::string field_str(const JsonValue& object, const char* key) {
    const JsonValue* field = object.find(key);
    return field != nullptr ? field->as_string() : std::string{};
}

const JsonValue* field_ptr(const JsonValue& object, const char* key) {
    return object.find(key);
}

// --- Fake Gemini server over a socketpair -----------------------------------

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
            pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLOUT;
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
        pollfd pfd{};
        pfd.fd = fd_;
        pfd.events = POLLIN;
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

class FakeGeminiServer {
public:
    explicit FakeGeminiServer(int fd) : fd_(fd) {}
    ~FakeGeminiServer() {
        if (fd_ >= 0) {
            ::shutdown(fd_, SHUT_RDWR);
            ::close(fd_);
        }
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    void start() { thread_ = std::thread([this] { run(); }); }

    std::vector<std::string> received() {
        std::lock_guard<std::mutex> lock(mutex_);
        return received_;
    }
    bool close_seen() {
        std::lock_guard<std::mutex> lock(mutex_);
        return close_seen_;
    }

private:
    bool send_all(const std::string& data) {
        std::size_t sent = 0;
        while (sent < data.size()) {
            const ssize_t n = ::send(fd_, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n <= 0) {
                return false;
            }
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }
    bool send_json(const std::string& json) {
        const auto frame = encode_ws_frame(true, kWsText, std::string_view(json), std::nullopt);
        return send_all(std::string(frame.begin(), frame.end()));
    }
    bool send_server_content(const std::string& content_json) {
        return send_json("{\"serverContent\":" + content_json + "}");
    }

    void respond_to(const std::string& text) {
        if (text.find("\"setup\"") != std::string::npos) {
            send_json("{\"setupComplete\":{}}");
            send_json("{\"sessionResumptionUpdate\":{\"resumable\":true,"
                      "\"newHandle\":\"handle-xyz\"}}");
            return;
        }
        if (text.find("\"toolResponse\"") != std::string::npos) {
            send_server_content("{\"outputTranscription\":{\"text\":\"working on it\"}}");
            send_server_content("{\"turnComplete\":true}");
            return;
        }
        if (text.find("\"clientContent\"") != std::string::npos) {
            send_json("{\"goAway\":{\"timeLeft\":\"0m5s\"}}");
            send_server_content("{\"turnComplete\":true}");
            return;
        }
        if (text.find("\"realtimeInput\"") != std::string::npos) {
            send_server_content("{\"inputTranscription\":{\"text\":\"hello gemini\"}}");
            std::vector<std::uint8_t> pcm(480);
            for (std::size_t i = 0; i < pcm.size(); ++i) {
                pcm[i] = static_cast<std::uint8_t>(i % 251);
            }
            const std::string content =
                "{\"modelTurn\":{\"parts\":[{\"inlineData\":{\"mimeType\":"
                "\"audio/pcm;rate=24000\",\"data\":\"" +
                gemini_base64_encode(pcm.data(), pcm.size()) + "\"}}]},"
                "\"outputTranscription\":{\"text\":\"hi there\"}}";
            send_server_content(content);
            send_json("{\"usageMetadata\":{\"promptTokenCount\":1734,"
                      "\"responseTokenCount\":456,\"totalTokenCount\":2264,"
                      "\"thoughtsTokenCount\":74,\"promptTokensDetails\":["
                      "{\"modality\":\"TEXT\",\"tokenCount\":331},"
                      "{\"modality\":\"AUDIO\",\"tokenCount\":236}],"
                      "\"responseTokensDetails\":[{\"modality\":\"AUDIO\",\"tokenCount\":115}]}}");
            send_server_content("{\"turnComplete\":true}");
        }
    }

    void run() {
        // Handshake: read until header terminator, answer 101.
        std::string buffer;
        while (buffer.find("\r\n\r\n") == std::string::npos) {
            char chunk[4096];
            const ssize_t n = ::recv(fd_, chunk, sizeof(chunk), 0);
            if (n <= 0) {
                return;
            }
            buffer.append(chunk, static_cast<std::size_t>(n));
            if (buffer.size() > 65536) {
                return;
            }
        }
        std::string key;
        const std::string marker = "Sec-WebSocket-Key: ";
        if (const std::size_t pos = buffer.find(marker); pos != std::string::npos) {
            const std::size_t begin = pos + marker.size();
            const std::size_t end = buffer.find("\r\n", begin);
            key = buffer.substr(begin, end - begin);
        }
        const std::string response =
            "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: "
            "Upgrade\r\nSec-WebSocket-Accept: " +
            websocket_accept_key(key) + "\r\n\r\n";
        if (!send_all(response)) {
            return;
        }
        WsDecoder decoder(true);
        WsMessageAssembler assembler;
        std::vector<std::uint8_t> pending(buffer.begin() + buffer.find("\r\n\r\n") + 4,
                                          buffer.end());
        while (true) {
            if (!pending.empty()) {
                decoder.feed(pending.data(), pending.size());
                pending.clear();
            } else {
                std::vector<std::uint8_t> chunk(65536);
                const ssize_t n = ::recv(fd_, chunk.data(), chunk.size(), 0);
                if (n <= 0) {
                    return;
                }
                decoder.feed(chunk.data(), static_cast<std::size_t>(n));
            }
            while (auto frame = decoder.next_frame()) {
                if (frame->opcode == kWsPing) {
                    const auto pong = encode_ws_frame(true, kWsPong, frame->payload.data(),
                                                      frame->payload.size(), std::nullopt);
                    send_all(std::string(pong.begin(), pong.end()));
                    continue;
                }
                if (frame->opcode == kWsClose) {
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        close_seen_ = true;
                    }
                    return;
                }
                if (auto message = assembler.feed(*frame)) {
                    const std::string text(message->payload.begin(), message->payload.end());
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        received_.push_back(text);
                    }
                    respond_to(text);
                }
                if (decoder.error() || assembler.error()) {
                    return;
                }
            }
        }
    }

    int fd_ = -1;
    std::thread thread_;
    std::mutex mutex_;
    std::vector<std::string> received_;
    bool close_seen_ = false;
};

// --- Tests -------------------------------------------------------------------

void test_setup_builder() {
    GeminiLiveConfig config;
    config.system_instruction = "You are helpful.";
    const JsonValue setup = build_gemini_live_setup(config);
    require(setup.is_object(), "setup is object");
    require(field_str(setup, "model") == "models/gemini-4-live", "setup model namespaced");
    const JsonValue* generation = field_ptr(setup, "generationConfig");
    require(generation != nullptr && generation->is_object(), "generationConfig present");
    if (generation != nullptr) {
        const JsonValue* modalities = field_ptr(*generation, "responseModalities");
        require(modalities != nullptr && modalities->is_array() &&
                    modalities->as_array()->size() == 1 &&
                    (*modalities->as_array())[0].as_string() == "AUDIO",
                "AUDIO-only response modality");
    }
    require(field_ptr(setup, "inputAudioTranscription") != nullptr, "input transcription on");
    require(field_ptr(setup, "outputAudioTranscription") != nullptr, "output transcription on");
    const JsonValue* compression = field_ptr(setup, "contextWindowCompression");
    require(compression != nullptr && compression->is_object(), "compression present");
    if (compression != nullptr) {
        require(field_ptr(*compression, "triggerTokens") != nullptr &&
                    field_ptr(*compression, "triggerTokens")->as_int(0) == 40000,
                "compression trigger 40000 (owner 2026-12-29)");
        const JsonValue* sliding = field_ptr(*compression, "slidingWindow");
        require(sliding != nullptr &&
                    field_ptr(*sliding, "targetTokens") != nullptr &&
                    field_ptr(*sliding, "targetTokens")->as_int(0) == 15000,
                "compression target 15000");
    }
    {
        GeminiLiveConfig patient = config;
        patient.turn_detection = "patient";
        const JsonValue psetup = build_gemini_live_setup(patient);
        const JsonValue* realtime = field_ptr(psetup, "realtimeInputConfig");
        const JsonValue* automatic =
            realtime != nullptr ? field_ptr(*realtime, "automaticActivityDetection") : nullptr;
        require(automatic != nullptr &&
                    field_str(*automatic, "startOfSpeechSensitivity") == "START_SENSITIVITY_LOW" &&
                    field_str(*automatic, "endOfSpeechSensitivity") == "END_SENSITIVITY_LOW" &&
                    field_ptr(*automatic, "silenceDurationMs") != nullptr &&
                    field_ptr(*automatic, "silenceDurationMs")->as_int(0) == 900,
                "patient VAD low sensitivities + 900ms silence");
        GeminiLiveConfig gated = config;
        gated.turn_detection = "gated";
        const JsonValue gsetup = build_gemini_live_setup(gated);
        const JsonValue* grealtime = field_ptr(gsetup, "realtimeInputConfig");
        const JsonValue* gautomatic =
            grealtime != nullptr ? field_ptr(*grealtime, "automaticActivityDetection") : nullptr;
        require(gautomatic != nullptr &&
                    field_str(*gautomatic, "startOfSpeechSensitivity") == "START_SENSITIVITY_LOW" &&
                    field_str(*gautomatic, "endOfSpeechSensitivity") == "END_SENSITIVITY_HIGH" &&
                    field_ptr(*gautomatic, "silenceDurationMs") != nullptr &&
                    field_ptr(*gautomatic, "silenceDurationMs")->as_int(0) == 400,
                "gated VAD low start, high end, 400ms silence");
    }
    const JsonValue* tools = field_ptr(setup, "tools");
    require(tools != nullptr && tools->is_array() && tools->as_array()->size() == 1,
            "only the function-declaration tool entry (no search)");
    if (tools != nullptr && tools->is_array() && !tools->as_array()->empty()) {
        const JsonValue& tool = (*tools->as_array())[0];
        const JsonValue* decls = field_ptr(tool, "functionDeclarations");
        require(decls != nullptr && decls->is_array() && decls->as_array()->size() == 3,
                "exactly three function declarations");
        if (decls != nullptr && decls->is_array() && decls->as_array()->size() == 3) {
            require(field_str((*decls->as_array())[0], "name") == "ask_hermes", "decl 0 ask");
            require(field_str((*decls->as_array())[0], "behavior") == "NON_BLOCKING",
                    "decl 0 async non-blocking");
            require(field_str((*decls->as_array())[1], "behavior") == "NON_BLOCKING",
                    "decl 1 async non-blocking");
            require(field_str((*decls->as_array())[1], "name") == "steer_hermes", "decl 1 steer");
            require(field_str((*decls->as_array())[2], "name") == "cancel_hermes", "decl 2 cancel");
            const JsonValue* params = field_ptr((*decls->as_array())[0], "parameters");
            require(params != nullptr && params->is_object() &&
                        field_str(*params, "type") == "OBJECT",
                    "ask_hermes params object");
        }
    }

    GeminiLiveConfig searched = config;
    searched.google_search = true;
    const JsonValue setup2 = build_gemini_live_setup(searched);
    const JsonValue* tools2 = field_ptr(setup2, "tools");
    require(tools2 != nullptr && tools2->as_array()->size() == 2,
            "google search adds a second tool entry when enabled");
}

void test_frame_builders_and_usage() {
    const std::string setup = gemini_setup_frame("models/gemini-3.8-live");
    require(setup.find("\"models/gemini-3.8-live\"") != std::string::npos,
            "setup frame does not double-prefix models/");

    const std::vector<std::uint8_t> pcm = {1, 2, 3, 4, 5, 6};
    const std::string audio = gemini_audio_frame(pcm.data(), pcm.size());
    require(audio.find("\"mimeType\":\"audio/pcm;rate=16000\"") != std::string::npos,
            "audio frame mime is 16k pcm");
    require(audio.find(gemini_base64_encode(pcm.data(), pcm.size())) != std::string::npos,
            "audio frame payload is base64 pcm");

    require(gemini_audio_stream_end_frame().find("\"audioStreamEnd\":true") != std::string::npos,
            "stream-end frame shape");
    const std::string note = gemini_client_content_frame("background context", false);
    require(note.find("\"turnComplete\":false") != std::string::npos &&
                note.find("background context") != std::string::npos,
            "silent client note shape");

    JsonValue::Object response_obj;
    response_obj.emplace_back("status", JsonValue("working"));
    const std::string tool_frame =
        gemini_tool_response_frame("call-9", "ask_hermes", JsonValue(response_obj), "SILENT");
    require(tool_frame.find("\"scheduling\":\"SILENT\"") != std::string::npos &&
                tool_frame.find("\"call-9\"") != std::string::npos,
            "tool response frame shape");
}

void test_usage_and_close_classification() {
    std::string parse_error;
    const auto parsed = JsonValue::parse(
        "{\"promptTokenCount\":2401,\"responseTokenCount\":346,\"totalTokenCount\":2811,"
        "\"thoughtsTokenCount\":64,\"promptTokensDetails\":[{\"modality\":\"TEXT\","
        "\"tokenCount\":355},{\"modality\":\"AUDIO\",\"tokenCount\":414}],"
        "\"responseTokensDetails\":[{\"modality\":\"AUDIO\",\"tokenCount\":62}]}",
        &parse_error);
    require(parsed.has_value(), "usage fixture parses: " + parse_error);
    if (parsed.has_value()) {
        const GeminiLiveUsage usage = parse_gemini_live_usage(*parsed);
        require(usage.prompt == 2401 && usage.response == 346 && usage.total == 2811 &&
                    usage.thoughts == 64,
                "usage headline counts");
        require(usage.prompt_text == 355 && usage.prompt_audio == 414 &&
                    usage.response_audio == 62,
                "usage modality counts");
    }

    const auto quota = classify_gemini_close(1011, "Quota exceeded: RESOURCE_EXHAUSTED");
    require(quota.quota && quota.final, "quota close is quota+final");
    const auto auth = classify_gemini_close(1008, "Session closed due to client inactivity.");
    require(auth.final && !auth.quota, "1008 inactivity is final, not quota");
    const auto denied = classify_gemini_close(1008, "Permission denied on the service.");
    require(denied.quota && denied.final,
            "1008 permission-denied is quota-degrade (owner-hit 2026-12-28)");
    const auto drop = classify_gemini_close(1006, "");
    require(!drop.final && !drop.quota, "abnormal drop is reconnectable");
}

void test_mint_with_fake_poster() {
    GeminiLiveConfig config;
    config.system_instruction = "probe";
    std::string captured_url;
    std::string captured_body;
    std::vector<std::pair<std::string, std::string>> captured_headers;
    HttpPoster poster = [&](const std::string& url,
                            const std::vector<std::pair<std::string, std::string>>& headers,
                            const std::string& body, int, std::string&) {
        captured_url = url;
        captured_headers = headers;
        captured_body = body;
        return std::optional<std::string>("{\"name\":\"auth_tokens/test-token-1\"}");
    };
    std::string error;
    const auto token = mint_gemini_live_token(config, "SECRETKEY123", poster, error);
    require(token.has_value() && *token == "auth_tokens/test-token-1", "mint returns token name");
    require(captured_url == "https://generativelanguage.googleapis.com/v1beta/auth_tokens",
            "mint posts to auth_tokens");
    // Custom endpoint root (installer-set): token URL derives from it.
    config.endpoint_root = "https://proxy.example.test:8443/base/";
    const auto token2 = mint_gemini_live_token(config, "SECRETKEY123", poster, error);
    require(token2.has_value(), "mint with custom endpoint returns token");
    require(captured_url == "https://proxy.example.test:8443/base/v1beta/auth_tokens",
            "mint posts to custom endpoint root");
    bool key_header = false;
    for (const auto& [name, value] : captured_headers) {
        if (name == "x-goog-api-key" && value == "SECRETKEY123") {
            key_header = true;
        }
    }
    require(key_header, "mint sends api key header");
    std::string parse_error;
    const auto body = JsonValue::parse(captured_body, &parse_error);
    require(body.has_value(), "mint body parses: " + parse_error);
    if (body.has_value()) {
        require(field_ptr(*body, "uses") != nullptr && field_ptr(*body, "uses")->as_int(0) == 1,
                "mint body uses=1");
        const JsonValue* setup = field_ptr(*body, "bidiGenerateContentSetup");
        require(setup != nullptr && field_str(*setup, "model") == "models/gemini-4-live",
                "mint body locks setup");
    }

    HttpPoster failing = [](const std::string&, const std::vector<std::pair<std::string, std::string>>&,
                            const std::string&, int, std::string& err) {
        err = "HTTP 400 bad key SECRETKEY123 rejected";
        return std::optional<std::string>(std::nullopt);
    };
    const auto failed = mint_gemini_live_token(config, "SECRETKEY123", failing, error);
    require(!failed.has_value(), "mint failure is nullopt");
    require(error.find("SECRETKEY123") == std::string::npos &&
                error.find("[redacted]") != std::string::npos,
            "mint error scrubs the api key");
}

void test_client_against_fake_server() {
    int fds[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair created");
    FakeGeminiServer server(fds[1]);
    server.start();

    const int client_fd = fds[0];
    ByteStreamFactory factory = [client_fd](const std::string&, int, std::string&) {
        return std::unique_ptr<ByteStream>(new FdByteStream(client_fd));
    };
    GeminiLiveConfig config;
    config.system_instruction = "You are helpful.";
    std::vector<GeminiLiveEvent> events;
    GeminiLiveClient client(config,
                            [&events](const GeminiLiveEvent& event) { events.push_back(event); },
                            factory);
    const auto count_kind = [&](GeminiLiveEvent::Kind kind) {
        std::size_t count = 0;
        for (const auto& event : events) {
            if (event.kind == kind) {
                ++count;
            }
        }
        return count;
    };
    const auto pump_until = [&](GeminiLiveEvent::Kind kind, std::size_t at_least = 1) {
        for (int i = 0; i < 300; ++i) {
            if (count_kind(kind) >= at_least) {
                return true;
            }
            if (!client.pump(50) && count_kind(kind) < at_least) {
                break;
            }
        }
        return count_kind(kind) >= at_least;
    };

    std::string error;
    require(client.connect("auth_tokens/test-token_abc", error), "connect: " + error);
    require(pump_until(GeminiLiveEvent::Kind::SetupComplete), "setup complete event");
    require(client.setup_complete(), "client reports setup complete");
    for (int i = 0; i < 100 && client.resume_handle().empty(); ++i) {
        client.pump(50);
    }
    require(client.resume_handle() == "handle-xyz", "resumption handle captured (RAM only)");

    std::vector<std::uint8_t> pcm(3200);
    for (std::size_t i = 0; i < pcm.size(); ++i) {
        pcm[i] = static_cast<std::uint8_t>(i % 251);
    }
    require(client.send_audio_pcm16(pcm.data(), pcm.size(), error), "send audio: " + error);
    require(pump_until(GeminiLiveEvent::Kind::TurnComplete), "audio turn completes");
    bool saw_input = false;
    bool saw_output = false;
    bool saw_audio = false;
    bool saw_usage = false;
    for (const auto& event : events) {
        if (event.kind == GeminiLiveEvent::Kind::InputTranscription &&
            event.text == "hello gemini") {
            saw_input = true;
        }
        if (event.kind == GeminiLiveEvent::Kind::OutputTranscription &&
            event.text == "hi there") {
            saw_output = true;
        }
        if (event.kind == GeminiLiveEvent::Kind::AudioOutput && event.audio_pcm.size() == 480 &&
            event.audio_pcm[10] == 10) {
            saw_audio = true;
        }
        if (event.kind == GeminiLiveEvent::Kind::Usage && event.usage.prompt == 1734 &&
            event.usage.prompt_audio == 236) {
            saw_usage = true;
        }
    }
    require(saw_input, "input transcription event");
    require(saw_output, "output transcription event");
    require(saw_audio, "audio output decoded to raw pcm bytes");
    require(saw_usage, "usage event parsed");

    JsonValue::Object response_obj;
    response_obj.emplace_back("status", JsonValue("working"));
    require(client.send_tool_response("call-1", "ask_hermes",
                                      JsonValue(std::move(response_obj)), "SILENT", error),
            "send tool response: " + error);
    require(pump_until(GeminiLiveEvent::Kind::TurnComplete, 2), "tool turn completes");
    bool saw_working = false;
    for (const auto& event : events) {
        if (event.kind == GeminiLiveEvent::Kind::OutputTranscription &&
            event.text == "working on it") {
            saw_working = true;
        }
    }
    require(saw_working, "tool response turn transcribed");
    bool server_saw_silent = false;
    for (const auto& text : server.received()) {
        if (text.find("\"scheduling\":\"SILENT\"") != std::string::npos) {
            server_saw_silent = true;
        }
    }
    require(server_saw_silent, "server received SILENT scheduling");

    require(client.send_text_turn("ping", error), "send text turn: " + error);
    require(pump_until(GeminiLiveEvent::Kind::GoAway), "goAway event received");
    bool goaway_text = false;
    for (const auto& event : events) {
        if (event.kind == GeminiLiveEvent::Kind::GoAway && event.text == "0m5s") {
            goaway_text = true;
        }
    }
    require(goaway_text, "goAway timeLeft carried");

    client.close();
    for (int i = 0; i < 100 && !server.close_seen(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    require(server.close_seen(), "server saw clean close frame");
}

} // namespace

int main() {
    ::signal(SIGPIPE, SIG_IGN);
    test_setup_builder();
    test_frame_builders_and_usage();
    test_usage_and_close_classification();
    test_mint_with_fake_poster();
    test_client_against_fake_server();
    std::cout << "GeminiLiveClient tests passed (" << checks << " checks, "
              << failures << " failures)\n";
    return failures == 0 ? 0 : 1;
}
