#include "services/companion/GeminiLiveClient.hpp"

#include <gio/gio.h>
#include <glib.h>
#include <poll.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>

namespace realmheart::services::companion {
namespace {

constexpr const char* kApiRoot = "https://generativelanguage.googleapis.com";
constexpr const char* kWsPath =
    "/ws/google.ai.generativelanguage.v1alpha.GenerativeService.BidiGenerateContentConstrained";

// Endpoint derivation (custom endpoint_root support): token mint is
// {root}/v1beta/auth_tokens; the Live WS swaps scheme http(s)->ws(s)
// on the same root and appends the BidiGenerateContent path.
[[nodiscard]] std::string gemini_api_root(const GeminiLiveConfig& config) {
    std::string root = config.endpoint_root.empty() ? kApiRoot : config.endpoint_root;
    while (!root.empty() && root.back() == '/') {
        root.pop_back();
    }
    return root;
}

[[nodiscard]] std::string gemini_token_url(const GeminiLiveConfig& config) {
    return gemini_api_root(config) + "/v1beta/auth_tokens";
}

[[nodiscard]] std::string gemini_ws_url(const GeminiLiveConfig& config) {
    std::string root = gemini_api_root(config);
    if (root.rfind("https://", 0) == 0) {
        root = "wss://" + root.substr(8);
    } else if (root.rfind("http://", 0) == 0) {
        root = "ws://" + root.substr(7);
    }
    return root + kWsPath;
}

using JsonObject = JsonValue::Object;

[[nodiscard]] std::string json_string_field(const JsonValue& object, const char* key) {
    const JsonValue* field = object.find(key);
    return field != nullptr ? field->as_string() : std::string{};
}

[[nodiscard]] long long json_int_field(const JsonValue& object, const char* key) {
    const JsonValue* field = object.find(key);
    return field != nullptr ? field->as_int(0) : 0;
}

[[nodiscard]] std::string scrub_secret(const std::string& text, const std::string& secret) {
    std::string out = text;
    if (!secret.empty()) {
        std::size_t pos = 0;
        while ((pos = out.find(secret, pos)) != std::string::npos) {
            out.replace(pos, secret.size(), "[redacted]");
            pos += 10;
        }
    }
    if (out.size() > 400) {
        out.resize(400);
    }
    return out;
}

[[nodiscard]] std::string iso_utc(std::time_t when) {
    std::tm tm{};
    gmtime_r(&when, &tm);
    char buffer[32];
    std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buffer;
}

[[nodiscard]] std::array<std::uint8_t, 4> random_mask() {
    std::array<std::uint8_t, 4> mask{};
    for (auto& byte : mask) {
        byte = static_cast<std::uint8_t>(g_random_int() & 0xFF);
    }
    return mask;
}

[[nodiscard]] std::string normalize_model(const std::string& model) {
    const std::string stripped =
        model.starts_with("models/") ? model.substr(7) : model;
    return stripped.empty() ? std::string("gemini-4-live") : stripped;
}

[[nodiscard]] bool contains_case_insensitive(const std::string& haystack,
                                             const std::string& needle) {
    if (needle.size() > haystack.size()) {
        return false;
    }
    const auto lower = [](char c) {
        return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    };
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j) {
            if (lower(haystack[i + j]) != lower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

// --- TLS byte stream (production transport) --------------------------------

class TlsByteStream final : public ByteStream {
public:
    TlsByteStream(GIOStream* stream, GSocket* socket)
        : stream_(stream), socket_(socket) {
        fd_ = socket_ != nullptr ? g_socket_get_fd(socket_) : -1;
        in_ = stream_ != nullptr ? g_io_stream_get_input_stream(stream_) : nullptr;
        out_ = stream_ != nullptr ? g_io_stream_get_output_stream(stream_) : nullptr;
    }
    ~TlsByteStream() override { close(); }

    void set_write_timeout_ms(int timeout_ms) override { write_timeout_ms_ = timeout_ms; }

    bool write_all(const std::uint8_t* data, std::size_t len, std::string& error) override {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(write_timeout_ms_);
        std::size_t sent = 0;
        while (sent < len) {
            if (std::chrono::steady_clock::now() >= deadline) {
                error = "tls write timed out";
                return false;
            }
            const bool writable =
                !G_IS_POLLABLE_OUTPUT_STREAM(out_) ||
                g_pollable_output_stream_is_writable(G_POLLABLE_OUTPUT_STREAM(out_));
            if (writable) {
                GError* gerror = nullptr;
                const gssize n = g_output_stream_write(
                    out_, data + sent, len - sent, nullptr, &gerror);
                if (n > 0) {
                    sent += static_cast<std::size_t>(n);
                    continue;
                }
                if (gerror != nullptr &&
                    g_error_matches(gerror, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK)) {
                    g_error_free(gerror);
                } else {
                    error = gerror != nullptr ? gerror->message : "tls write failed";
                    if (gerror != nullptr) {
                        g_error_free(gerror);
                    }
                    return false;
                }
            }
            pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLOUT;
            const int ready = ::poll(&pfd, 1, 100);
            if (ready == 0 && std::chrono::steady_clock::now() >= deadline) {
                error = "tls write timed out";
                return false;
            }
            if (ready < 0 && errno != EINTR) {
                error = std::string("poll failed: ") + std::strerror(errno);
                return false;
            }
        }
        return true;
    }

    std::optional<std::vector<std::uint8_t>> read_some(int timeout_ms) override {
        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline) {
            const bool readable =
                !G_IS_POLLABLE_INPUT_STREAM(in_) ||
                g_pollable_input_stream_is_readable(G_POLLABLE_INPUT_STREAM(in_));
            if (readable) {
                std::vector<std::uint8_t> buffer(65536);
                GError* gerror = nullptr;
                const gssize n = g_input_stream_read(in_, buffer.data(),
                                                     buffer.size(), nullptr, &gerror);
                if (n > 0) {
                    buffer.resize(static_cast<std::size_t>(n));
                    return buffer;
                }
                if (n == 0) {
                    return std::vector<std::uint8_t>{}; // EOF
                }
                if (gerror != nullptr &&
                    g_error_matches(gerror, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK)) {
                    g_error_free(gerror);
                    continue;
                }
                if (gerror != nullptr) {
                    g_error_free(gerror);
                }
                return std::vector<std::uint8_t>{}; // error surfaces as EOF
            }
            pollfd pfd{};
            pfd.fd = fd_;
            pfd.events = POLLIN;
            const long long remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                            deadline - std::chrono::steady_clock::now())
                                            .count();
            if (remaining <= 0) {
                break;
            }
            const int ready = ::poll(&pfd, 1, static_cast<int>(std::min<long long>(remaining, 100)));
            if (ready < 0 && errno != EINTR) {
                return std::vector<std::uint8_t>{};
            }
            if (ready > 0 &&
                (pfd.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) == 0) {
                return std::nullopt;
            }
        }
        return std::nullopt; // timeout
    }

    void close() override {
        if (stream_ != nullptr) {
            GError* gerror = nullptr;
            g_io_stream_close(stream_, nullptr, &gerror);
            if (gerror != nullptr) {
                g_error_free(gerror);
            }
            g_object_unref(stream_);
            stream_ = nullptr;
        }
        if (socket_ != nullptr) {
            g_object_unref(socket_);
            socket_ = nullptr;
        }
        fd_ = -1;
    }

private:
    GIOStream* stream_ = nullptr; // built-in TLS wrapper connection (owned)
    GInputStream* in_ = nullptr;  // borrowed from stream_
    GOutputStream* out_ = nullptr; // borrowed from stream_
    GSocket* socket_ = nullptr;
    int fd_ = -1;
    int write_timeout_ms_ = 10000;
};

std::unique_ptr<ByteStream> make_tls_transport(const std::string& host, int port,
                                               std::string& error) {
    GSocketClient* client = g_socket_client_new();
    g_socket_client_set_timeout(client, 10);
    // Built-in TLS: manual GTlsConnection wrapping fails against Google
    // front ends (verified 2026-12-26); GSocketClient's own TLS path
    // negotiates correctly. The returned GTcpWrapperConnection owns the
    // TLS stream; ownership transfers to TlsByteStream.
    g_socket_client_set_tls(client, TRUE);
    GError* gerror = nullptr;
    GSocketConnection* connection =
        g_socket_client_connect_to_host(client, host.c_str(), static_cast<guint16>(port),
                                        nullptr, &gerror);
    g_object_unref(client);
    if (connection == nullptr) {
        error = gerror != nullptr ? gerror->message : "socket connect failed";
        if (gerror != nullptr) {
            g_error_free(gerror);
        }
        return nullptr;
    }
    GSocket* socket_ref = g_socket_connection_get_socket(connection);
    if (socket_ref != nullptr) {
        g_object_ref(socket_ref);
    }
    return std::make_unique<TlsByteStream>(G_IO_STREAM(connection), socket_ref);
}

} // namespace

GeminiLiveUsage parse_gemini_live_usage(const JsonValue& usage_metadata) {
    GeminiLiveUsage usage;
    usage.prompt = json_int_field(usage_metadata, "promptTokenCount");
    usage.response = json_int_field(usage_metadata, "responseTokenCount");
    usage.total = json_int_field(usage_metadata, "totalTokenCount");
    usage.thoughts = json_int_field(usage_metadata, "thoughtsTokenCount");
    const auto modality_sum = [&](const char* key, const char* modality) {
        const JsonValue* field = usage_metadata.find(key);
        if (field == nullptr || !field->is_array()) {
            return 0LL;
        }
        long long sum = 0;
        for (const JsonValue& entry : *field->as_array()) {
            if (entry.is_object() && json_string_field(entry, "modality") == modality) {
                sum += json_int_field(entry, "tokenCount");
            }
        }
        return sum;
    };
    usage.prompt_text = modality_sum("promptTokensDetails", "TEXT");
    usage.prompt_audio = modality_sum("promptTokensDetails", "AUDIO");
    usage.response_text = modality_sum("responseTokensDetails", "TEXT");
    usage.response_audio = modality_sum("responseTokensDetails", "AUDIO");
    return usage;
}

GeminiLiveCloseInfo classify_gemini_close(int code, const std::string& reason) {
    GeminiLiveCloseInfo info;
    info.quota = contains_case_insensitive(reason, "quota") ||
                 contains_case_insensitive(reason, "rate limit") ||
                 contains_case_insensitive(reason, "resource exhausted") ||
                 contains_case_insensitive(reason, "resource_exhausted") ||
                 contains_case_insensitive(reason, "billing") ||
                 // Owner-hit 2026-12-28: Google closes setup with
                 // 1008 "Permission denied on the service" when the
                 // project's Live free quota is exhausted (mint/models
                 // still succeed; every model denied; same key/setup
                 // worked hours earlier). Treat as quota-degrade, not
                 // a bad-key error.
                 contains_case_insensitive(reason, "permission denied on the service");
    info.final = info.quota || code == 1008 || code == 1007;
    if (info.quota) {
        info.message =
            "Gemini denied Live service access (quota exhausted or access "
            "changed for this key). Check limits/permissions at "
            "aistudio.google.com \u2014 Standard voice works meanwhile.";
    } else if (code == 1008 &&
               (contains_case_insensitive(reason, "api key") ||
                contains_case_insensitive(reason, "permission") ||
                contains_case_insensitive(reason, "auth") ||
                contains_case_insensitive(reason, "token"))) {
        info.message = "Gemini rejected the key or token: " + reason;
    } else {
        info.message = reason.empty() ? "Gemini closed the call."
                                      : "Gemini closed the call: " + reason;
    }
    return info;
}

JsonValue gemini_tool_declarations() {
    const auto make_decl = [](const std::string& name, const std::string& description,
                              const std::vector<std::pair<std::string, std::string>>& args) {
        JsonObject decl;
        decl.emplace_back("name", JsonValue(name));
        decl.emplace_back("description", JsonValue(description));
        if (!args.empty()) {
            JsonObject properties;
            JsonValue::Array required;
            for (const auto& [arg_name, arg_desc] : args) {
                JsonObject field;
                field.emplace_back("type", JsonValue("STRING"));
                field.emplace_back("description", JsonValue(arg_desc));
                properties.emplace_back(arg_name, JsonValue(std::move(field)));
                required.push_back(JsonValue(arg_name));
            }
            JsonObject parameters;
            parameters.emplace_back("type", JsonValue("OBJECT"));
            parameters.emplace_back("properties", JsonValue(std::move(properties)));
            parameters.emplace_back("required", JsonValue(std::move(required)));
            decl.emplace_back("parameters", JsonValue(std::move(parameters)));
        }
        // Explicit async (owner direction + Live API async function
        // calling): the model keeps speaking (handoff/filler) while
        // Hermes works in the background; results return via
        // [Task result] turns, never by blocking the voice turn.
        decl.emplace_back("behavior", JsonValue("NON_BLOCKING"));
        return JsonValue(std::move(decl));
    };
    JsonValue::Array declarations;
    declarations.push_back(make_decl(
        "ask_hermes",
        "Hand the user's question or request to Hermes, the full agent with tools, the "
        "user's files, accounts, apps and memory, which answers it. Returns at once; "
        "Hermes works in the background.",
        {{"request", "The user's whole request restated completely: every name, number, "
                     "constraint and correction they gave, not just their last words."}}));
    declarations.push_back(make_decl(
        "steer_hermes",
        "Change, extend or redirect the task Hermes is already working on (\"actually "
        "make it Thursday\", \"also check the logs\") instead of starting a new one.",
        {{"message", "The user's change, restated completely."}}));
    declarations.push_back(make_decl(
        "cancel_hermes",
        "Stop the task Hermes is working on, only when the user wants it stopped with "
        "nothing in its place.",
        {}));
    return JsonValue(std::move(declarations));
}

JsonValue build_gemini_live_setup(const GeminiLiveConfig& config) {
    JsonObject speech_voice;
    {
        JsonObject prebuilt;
        prebuilt.emplace_back("voiceName", JsonValue(config.voice));
        speech_voice.emplace_back("prebuiltVoiceConfig", JsonValue(std::move(prebuilt)));
    }
    JsonObject speech_config;
    speech_config.emplace_back("voiceConfig", JsonValue(std::move(speech_voice)));
    JsonValue::Array modalities;
    modalities.push_back(JsonValue("AUDIO"));
    JsonObject generation;
    generation.emplace_back("responseModalities", JsonValue(std::move(modalities)));
    generation.emplace_back("speechConfig", JsonValue(std::move(speech_config)));

    JsonObject instruction_part;
    instruction_part.emplace_back("text", JsonValue(config.system_instruction));
    JsonValue::Array instruction_parts;
    instruction_parts.push_back(JsonValue(std::move(instruction_part)));
    JsonObject system_instruction;
    system_instruction.emplace_back("parts", JsonValue(std::move(instruction_parts)));

    JsonValue::Array tools;
    {
        JsonObject tool;
        tool.emplace_back("functionDeclarations", gemini_tool_declarations());
        tools.push_back(JsonValue(std::move(tool)));
    }
    if (config.google_search) {
        JsonObject tool;
        tool.emplace_back("googleSearch", JsonValue(JsonObject{}));
        tools.push_back(JsonValue(std::move(tool)));
    }

    JsonObject sliding;
    sliding.emplace_back("targetTokens",
                         JsonValue(static_cast<long long>(config.compression_target_tokens)));
    JsonObject compression;
    compression.emplace_back("triggerTokens",
                             JsonValue(static_cast<long long>(config.compression_trigger_tokens)));
    compression.emplace_back("slidingWindow", JsonValue(std::move(sliding)));

    JsonObject setup;
    setup.emplace_back("model", JsonValue("models/" + normalize_model(config.model)));
    setup.emplace_back("generationConfig", JsonValue(std::move(generation)));
    setup.emplace_back("systemInstruction", JsonValue(std::move(system_instruction)));
    setup.emplace_back("tools", JsonValue(std::move(tools)));
    setup.emplace_back("inputAudioTranscription", JsonValue(JsonObject{}));
    setup.emplace_back("outputAudioTranscription", JsonValue(JsonObject{}));
    setup.emplace_back("contextWindowCompression", JsonValue(std::move(compression)));
    if (!config.resume_handle.empty()) {
        JsonObject resumption;
        resumption.emplace_back("handle", JsonValue(config.resume_handle));
        setup.emplace_back("sessionResumption", JsonValue(std::move(resumption)));
    } else {
        setup.emplace_back("sessionResumption", JsonValue(JsonObject{}));
    }
    const std::string mode = config.turn_detection;
    if (mode == "patient" || mode == "snappy" || mode == "gated") {
        JsonObject detection;
        // Patient/gated lower START sensitivity: room noise / speaker
        // echo must not barge in over the model (live test 2026-12-26:
        // constant false interruptions on the built-in mic).
        // "gated" (Realmheart live default): the widget talk-over gate
        // now guards speech-overlap, so turn END goes back to HIGH +
        // 400ms — patient END_LOW/900ms added ~0.5s perceived lag.
        detection.emplace_back(
            "startOfSpeechSensitivity",
            JsonValue(mode == "snappy" ? "START_SENSITIVITY_HIGH" : "START_SENSITIVITY_LOW"));
        detection.emplace_back(
            "endOfSpeechSensitivity",
            JsonValue(mode == "patient" ? "END_SENSITIVITY_LOW" : "END_SENSITIVITY_HIGH"));
        detection.emplace_back(
            "silenceDurationMs",
            JsonValue(static_cast<long long>(mode == "patient" ? 900
                                       : mode == "gated" ? 400
                                                         : 350)));
        JsonObject automatic;
        automatic.emplace_back("automaticActivityDetection", JsonValue(std::move(detection)));
        setup.emplace_back("realtimeInputConfig", JsonValue(std::move(automatic)));
    }
    return JsonValue(std::move(setup));
}

std::string gemini_setup_frame(const std::string& model) {
    JsonObject setup;
    setup.emplace_back("model", JsonValue("models/" + normalize_model(model)));
    JsonObject root;
    root.emplace_back("setup", JsonValue(std::move(setup)));
    return JsonValue(std::move(root)).dump();
}

std::string gemini_base64_encode(const std::uint8_t* data, std::size_t len) {
    gchar* encoded = g_base64_encode(data, len);
    std::string out = encoded != nullptr ? encoded : "";
    g_free(encoded);
    return out;
}

std::string gemini_audio_frame(const std::uint8_t* pcm16, std::size_t bytes) {
    JsonObject audio;
    audio.emplace_back("data", JsonValue(gemini_base64_encode(pcm16, bytes)));
    audio.emplace_back("mimeType", JsonValue("audio/pcm;rate=16000"));
    JsonObject realtime;
    realtime.emplace_back("audio", JsonValue(std::move(audio)));
    JsonObject root;
    root.emplace_back("realtimeInput", JsonValue(std::move(realtime)));
    return JsonValue(std::move(root)).dump();
}

std::string gemini_audio_stream_end_frame() {
    JsonObject realtime;
    realtime.emplace_back("audioStreamEnd", JsonValue(true));
    JsonObject root;
    root.emplace_back("realtimeInput", JsonValue(std::move(realtime)));
    return JsonValue(std::move(root)).dump();
}

std::string gemini_client_content_frame(const std::string& text, bool turn_complete,
                                        const std::string& role) {
    JsonObject part;
    part.emplace_back("text", JsonValue(text));
    JsonValue::Array parts;
    parts.push_back(JsonValue(std::move(part)));
    JsonObject turn;
    turn.emplace_back("role", JsonValue(role));
    turn.emplace_back("parts", JsonValue(std::move(parts)));
    JsonValue::Array turns;
    turns.push_back(JsonValue(std::move(turn)));
    JsonObject content;
    content.emplace_back("turns", JsonValue(std::move(turns)));
    content.emplace_back("turnComplete", JsonValue(turn_complete));
    JsonObject root;
    root.emplace_back("clientContent", JsonValue(std::move(content)));
    return JsonValue(std::move(root)).dump();
}

std::string gemini_tool_response_frame(const std::string& id, const std::string& name,
                                       const JsonValue& response,
                                       const std::string& scheduling) {
    JsonObject fn;
    fn.emplace_back("id", JsonValue(id));
    fn.emplace_back("name", JsonValue(name));
    fn.emplace_back("response", response);
    if (!scheduling.empty()) {
        fn.emplace_back("scheduling", JsonValue(scheduling));
    }
    JsonValue::Array responses;
    responses.push_back(JsonValue(std::move(fn)));
    JsonObject tool_response;
    tool_response.emplace_back("functionResponses", JsonValue(std::move(responses)));
    JsonObject root;
    root.emplace_back("toolResponse", JsonValue(std::move(tool_response)));
    return JsonValue(std::move(root)).dump();
}

std::optional<std::string> mint_gemini_live_token(const GeminiLiveConfig& config,
                                                  const std::string& api_key,
                                                  const HttpPoster& poster,
                                                  std::string& error, int deadline_ms) {
    if (api_key.empty()) {
        error = "Gemini Live needs a Gemini API key (companion GEMINI_API_KEY)";
        return std::nullopt;
    }
    const std::time_t now = std::time(nullptr);
    JsonObject body;
    body.emplace_back("uses", JsonValue(static_cast<long long>(1)));
    body.emplace_back("expireTime", JsonValue(iso_utc(now + 30 * 60)));
    body.emplace_back("newSessionExpireTime", JsonValue(iso_utc(now + 2 * 60)));
    body.emplace_back("bidiGenerateContentSetup", build_gemini_live_setup(config));
    const std::vector<std::pair<std::string, std::string>> headers = {
        {"x-goog-api-key", api_key},
        {"Content-Type", "application/json"},
    };
    HttpPoster effective = poster ? poster : default_http_poster();
    std::string poster_error;
    const auto response = effective(gemini_token_url(config), headers, JsonValue(std::move(body)).dump(),
                                    deadline_ms, poster_error);
    if (!response.has_value()) {
        error = "Gemini Live token mint failed: " + scrub_secret(poster_error, api_key);
        return std::nullopt;
    }
    std::string parse_error;
    const auto parsed = JsonValue::parse(*response, &parse_error);
    if (!parsed.has_value() || !parsed->is_object()) {
        error = "Gemini token response unreadable";
        return std::nullopt;
    }
    const std::string token = json_string_field(*parsed, "name");
    if (token.empty()) {
        error = "Gemini did not return an ephemeral session token";
        return std::nullopt;
    }
    return token;
}

GeminiLiveClient::GeminiLiveClient(GeminiLiveConfig config, GeminiLiveCallback callback,
                                   ByteStreamFactory transport_factory, HttpPoster poster)
    : config_(std::move(config)),
      callback_(std::move(callback)),
      transport_factory_(transport_factory ? std::move(transport_factory)
                                            : ByteStreamFactory(&make_tls_transport)),
      poster_(std::move(poster)) {}

GeminiLiveClient::~GeminiLiveClient() { close(); }

bool GeminiLiveClient::mint_and_connect(const std::string& api_key, std::string& error) {
    const auto token = mint_gemini_live_token(config_, api_key, poster_, error);
    if (!token.has_value()) {
        last_error_ = error;
        return false;
    }
    return connect(*token, error);
}

bool GeminiLiveClient::connect(const std::string& token, std::string& error) {
    close();
    char* escaped = g_uri_escape_string(token.c_str(), nullptr, FALSE);
    const std::string url = gemini_ws_url(config_) + "?access_token=" +
                            (escaped != nullptr ? escaped : "");
    g_free(escaped);
    const auto parsed_url = parse_ws_url(url);
    if (!parsed_url.has_value()) {
        error = "invalid Gemini Live WebSocket URL";
        last_error_ = error;
        return false;
    }
    transport_ = transport_factory_(parsed_url->host, parsed_url->port, error);
    if (transport_ == nullptr) {
        last_error_ = error;
        return false;
    }
    transport_->set_write_timeout_ms(10000);
    decoder_ = WsDecoder{};
    assembler_ = WsMessageAssembler{};

    std::array<std::uint8_t, 16> nonce{};
    for (auto& byte : nonce) {
        byte = static_cast<std::uint8_t>(g_random_int() & 0xFF);
    }
    const std::string key = websocket_key_from_bytes(nonce);
    HandshakeRequestInput input;
    input.host = parsed_url->host;
    input.port = parsed_url->port;
    input.path = parsed_url->path;
    input.key_base64 = key;
    const std::string request = build_handshake_request(input);
    if (request.empty() || !transport_->write_all(
                               reinterpret_cast<const std::uint8_t*>(request.data()),
                               request.size(), error)) {
        if (error.empty()) {
            error = "invalid handshake fields";
        }
        last_error_ = error;
        return false;
    }
    std::string buffer;
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(config_.handshake_timeout_ms);
    while (buffer.find("\r\n\r\n") == std::string::npos) {
        if (std::chrono::steady_clock::now() >= deadline) {
            error = "Gemini handshake timed out";
            last_error_ = error;
            return false;
        }
        const auto chunk = transport_->read_some(250);
        if (!chunk.has_value()) {
            continue;
        }
        if (chunk->empty()) {
            error = "transport closed during Gemini handshake";
            last_error_ = error;
            return false;
        }
        buffer.append(reinterpret_cast<const char*>(chunk->data()), chunk->size());
        if (buffer.size() > 65536) {
            error = "Gemini handshake response too large";
            last_error_ = error;
            return false;
        }
    }
    const HandshakeResponse response = parse_handshake_response(buffer);
    if (!response.upgrade_ok) {
        error = "Gemini handshake refused (status " + std::to_string(response.status) + ")";
        last_error_ = error;
        return false;
    }
    if (response.accept != websocket_accept_key(key)) {
        error = "Gemini handshake accept mismatch";
        last_error_ = error;
        return false;
    }
    if (response.header_bytes < buffer.size()) {
        decoder_.feed(reinterpret_cast<const std::uint8_t*>(buffer.data()) + response.header_bytes,
                      buffer.size() - response.header_bytes);
    }
    handshake_done_ = true;
    dead_ = false;
    closed_ = false;
    return send_text_frame(gemini_setup_frame(config_.model), error);
}

void GeminiLiveClient::close() {
    if (transport_ != nullptr && !dead_ && !closed_) {
        std::string ignored;
        const auto frame = encode_ws_frame(true, kWsClose, std::string_view{}, random_mask());
        transport_->write_all(frame.data(), frame.size(), ignored);
    }
    closed_ = true;
    if (transport_ != nullptr) {
        transport_->close();
        transport_.reset();
    }
    decoder_ = WsDecoder{};
    assembler_ = WsMessageAssembler{};
    handshake_done_ = false;
    setup_done_ = false;
    dead_ = false;
}

void GeminiLiveClient::fail(const std::string& error) {
    last_error_ = error;
    dead_ = true;
}

bool GeminiLiveClient::send_text_frame(const std::string& text, std::string& error) {
    if (transport_ == nullptr || dead_ || closed_) {
        error = "Gemini Live transport not connected";
        last_error_ = error;
        return false;
    }
    const auto frame = encode_ws_frame(true, kWsText, std::string_view(text), random_mask());
    if (!transport_->write_all(frame.data(), frame.size(), error)) {
        fail(error);
        return false;
    }
    return true;
}

bool GeminiLiveClient::pump(int timeout_ms) {
    if (transport_ == nullptr || dead_) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (decoder_.error()) {
            fail(decoder_.error_message());
            return false;
        }
        while (auto frame = decoder_.next_frame()) {
            if (frame->opcode == kWsPing) {
                std::string ignored;
                const auto pong = encode_ws_frame(true, kWsPong, frame->payload.data(),
                                                  frame->payload.size(), random_mask());
                transport_->write_all(pong.data(), pong.size(), ignored);
                continue;
            }
            if (frame->opcode == kWsPong) {
                continue;
            }
            if (frame->opcode == kWsClose) {
                const auto echo = encode_ws_frame(true, kWsClose, frame->payload.data(),
                                                  frame->payload.size(), random_mask());
                std::string ignored;
                transport_->write_all(echo.data(), echo.size(), ignored);
                int code = 1005;
                std::string reason;
                if (frame->payload.size() >= 2) {
                    code = (static_cast<int>(frame->payload[0]) << 8) | frame->payload[1];
                    reason.assign(reinterpret_cast<const char*>(frame->payload.data()) + 2,
                                  frame->payload.size() - 2);
                }
                const GeminiLiveCloseInfo info = classify_gemini_close(code, reason);
                fail(info.message);
                if (callback_) {
                    GeminiLiveEvent event;
                    event.kind = GeminiLiveEvent::Kind::ErrorFrame;
                    event.text = info.message;
                    callback_(event);
                }
                return false;
            }
            auto message = assembler_.feed(*frame);
            if (assembler_.error()) {
                fail(assembler_.error_message());
                return false;
            }
            if (message.has_value()) {
                dispatch_message(std::string(message->payload.begin(), message->payload.end()));
                if (dead_) {
                    return false;
                }
            }
        }
        const long long remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        deadline - std::chrono::steady_clock::now())
                                        .count();
        if (remaining <= 0) {
            break;
        }
        const auto chunk = transport_->read_some(static_cast<int>(std::min<long long>(remaining, 250)));
        if (!chunk.has_value()) {
            continue;
        }
        if (chunk->empty()) {
            fail("Gemini Live transport closed");
            if (callback_) {
                GeminiLiveEvent event;
                event.kind = GeminiLiveEvent::Kind::ErrorFrame;
                event.text = last_error_;
                callback_(event);
            }
            return false;
        }
        decoder_.feed(chunk->data(), chunk->size());
    }
    return true;
}

void GeminiLiveClient::dispatch_message(const std::string& text) {
    std::string parse_error;
    const auto parsed = JsonValue::parse(text, &parse_error);
    if (!parsed.has_value() || !parsed->is_object()) {
        return; // unknown frame shape: ignore, never crash the pump
    }
    const auto emit = [&](GeminiLiveEvent event) {
        if (callback_) {
            callback_(event);
        }
    };
    if (parsed->find("setupComplete") != nullptr) {
        setup_done_ = true;
        GeminiLiveEvent event;
        event.kind = GeminiLiveEvent::Kind::SetupComplete;
        emit(event);
        return;
    }
    if (const JsonValue* update = parsed->find("sessionResumptionUpdate");
        update != nullptr && update->is_object()) {
        const bool resumable =
            update->find("resumable") != nullptr && update->find("resumable")->as_bool(false);
        const std::string handle = json_string_field(*update, "newHandle");
        if (resumable && !handle.empty()) {
            resume_handle_ = handle;
        }
        GeminiLiveEvent event;
        event.kind = GeminiLiveEvent::Kind::SessionResumption;
        event.text = handle;
        emit(event);
    }
    if (const JsonValue* go_away = parsed->find("goAway"); go_away != nullptr && go_away->is_object()) {
        GeminiLiveEvent event;
        event.kind = GeminiLiveEvent::Kind::GoAway;
        event.text = json_string_field(*go_away, "timeLeft");
        emit(event);
    }
    if (const JsonValue* error = parsed->find("error"); error != nullptr && error->is_object()) {
        GeminiLiveEvent event;
        event.kind = GeminiLiveEvent::Kind::ErrorFrame;
        event.text = json_string_field(*error, "message");
        emit(event);
    }
    if (const JsonValue* usage = parsed->find("usageMetadata");
        usage != nullptr && usage->is_object()) {
        GeminiLiveEvent event;
        event.kind = GeminiLiveEvent::Kind::Usage;
        event.usage = parse_gemini_live_usage(*usage);
        emit(event);
    }
    if (const JsonValue* call = parsed->find("toolCall"); call != nullptr && call->is_object()) {
        if (const JsonValue* calls = call->find("functionCalls");
            calls != nullptr && calls->is_array()) {
            for (const JsonValue& entry : *calls->as_array()) {
                if (!entry.is_object()) {
                    continue;
                }
                GeminiLiveEvent event;
                event.kind = GeminiLiveEvent::Kind::ToolCall;
                event.tool_id = json_string_field(entry, "id");
                event.tool_name = json_string_field(entry, "name");
                if (const JsonValue* args = entry.find("args"); args != nullptr) {
                    event.tool_args = *args;
                }
                emit(event);
            }
        }
    }
    if (const JsonValue* cancel = parsed->find("toolCallCancellation");
        cancel != nullptr && cancel->is_object()) {
        GeminiLiveEvent event;
        event.kind = GeminiLiveEvent::Kind::ToolCallCancellation;
        if (const JsonValue* ids = cancel->find("ids"); ids != nullptr && ids->is_array()) {
            for (const JsonValue& id : *ids->as_array()) {
                if (id.is_string()) {
                    event.cancelled_ids.push_back(id.as_string());
                }
            }
        }
        emit(event);
    }
    const JsonValue* content = parsed->find("serverContent");
    if (content == nullptr || !content->is_object()) {
        return;
    }
    if (content->find("interrupted") != nullptr && content->find("interrupted")->as_bool(false)) {
        GeminiLiveEvent event;
        event.kind = GeminiLiveEvent::Kind::Interrupted;
        emit(event);
    }
    if (const JsonValue* input = content->find("inputTranscription");
        input != nullptr && input->is_object()) {
        const std::string text_in = json_string_field(*input, "text");
        if (!text_in.empty()) {
            GeminiLiveEvent event;
            event.kind = GeminiLiveEvent::Kind::InputTranscription;
            event.text = text_in;
            emit(event);
        }
    }
    if (const JsonValue* output = content->find("outputTranscription");
        output != nullptr && output->is_object()) {
        const std::string text_out = json_string_field(*output, "text");
        if (!text_out.empty()) {
            GeminiLiveEvent event;
            event.kind = GeminiLiveEvent::Kind::OutputTranscription;
            event.text = text_out;
            emit(event);
        }
    }
    if (const JsonValue* turn = content->find("modelTurn");
        turn != nullptr && turn->is_object()) {
        if (const JsonValue* parts = turn->find("parts");
            parts != nullptr && parts->is_array()) {
            for (const JsonValue& part : *parts->as_array()) {
                if (!part.is_object()) {
                    continue;
                }
                const JsonValue* data = part.find("inlineData");
                if (data == nullptr || !data->is_object()) {
                    continue;
                }
                const std::string mime = json_string_field(*data, "mimeType");
                const std::string encoded = json_string_field(*data, "data");
                if (encoded.empty() || !mime.starts_with("audio/pcm")) {
                    continue;
                }
                {
                    // Playback assumes 24kHz s16le (all Live models per
                    // docs); warn once if the server ever says otherwise.
                    static bool rate_warned = false;
                    if (!rate_warned && mime.find("rate=") != std::string::npos &&
                        mime.find("rate=24000") == std::string::npos) {
                        rate_warned = true;
                        g_warning("companion live: unexpected output audio mime '%s' "
                                  "(playback assumes audio/pcm;rate=24000)",
                                  mime.c_str());
                    }
                }
                gsize decoded_len = 0;
                guchar* decoded = g_base64_decode(encoded.c_str(), &decoded_len);
                if (decoded == nullptr) {
                    continue;
                }
                GeminiLiveEvent event;
                event.kind = GeminiLiveEvent::Kind::AudioOutput;
                event.audio_pcm.assign(decoded, decoded + decoded_len);
                g_free(decoded);
                emit(std::move(event));
            }
        }
    }
    if (content->find("turnComplete") != nullptr && content->find("turnComplete")->as_bool(false)) {
        GeminiLiveEvent event;
        event.kind = GeminiLiveEvent::Kind::TurnComplete;
        emit(event);
    }
}

bool GeminiLiveClient::send_audio_pcm16(const std::uint8_t* data, std::size_t bytes,
                                        std::string& error) {
    if (bytes == 0) {
        return true;
    }
    return send_text_frame(gemini_audio_frame(data, bytes), error);
}

bool GeminiLiveClient::send_audio_stream_end(std::string& error) {
    return send_text_frame(gemini_audio_stream_end_frame(), error);
}

bool GeminiLiveClient::send_text_turn(const std::string& text, std::string& error) {
    return send_text_frame(gemini_client_content_frame(text, true), error);
}

bool GeminiLiveClient::send_client_note(const std::string& text, std::string& error) {
    return send_text_frame(gemini_client_content_frame(text, false), error);
}

bool GeminiLiveClient::send_client_content(const std::string& text, bool turn_complete,
                                           const std::string& role, std::string& error) {
    return send_text_frame(gemini_client_content_frame(text, turn_complete, role), error);
}

bool GeminiLiveClient::send_tool_response(const std::string& id, const std::string& name,
                                          const JsonValue& response,
                                          const std::string& scheduling, std::string& error) {
    return send_text_frame(gemini_tool_response_frame(id, name, response, scheduling), error);
}

} // namespace realmheart::services::companion
