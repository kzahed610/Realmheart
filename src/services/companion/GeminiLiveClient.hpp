#pragma once

#include "services/companion/GatewayProtocol.hpp"
#include "services/companion/SessionBridge.hpp"
#include "services/companion/VoiceEngines.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace realmheart::services::companion {

// Gemini Live (BidiGenerateContentConstrained) client for the Live voice
// mode (PLAN-2026-12-25-live-duplex Phase 2). Realmheart-owned: token
// minting with the companion .env key (never logged), locked setup inside
// the ephemeral token, 16kHz PCM in / 24kHz PCM out, transcriptions,
// async function calls (ask/steer/cancel), usage metadata, goAway and
// session-resumption updates (handles are RAM-only by plan decision D12 —
// callers must not persist them; fresh-seed rotation is the mechanism).
//
// Threading: owner-thread confined (pump/send/close from one thread, the
// future widget live worker). No internal thread, no GTK.

struct GeminiLiveConfig {
    std::string model = "gemini-4-live";
    std::string voice = "Kore";
    // Optional custom Gemini API root (e.g. https://proxy.example.com);
    // empty = Google default. Token + WS URLs derive from it.
    std::string endpoint_root;
    std::string system_instruction; // persona + profile (built by caller)
    // Server-side compression (owner 2026-12-29): trigger 40k ->
    // retained target 15k (fewer mid-conversation compressions; the
    // 10k verbatim seed still leaves ~28k headroom at epoch start).
    long long compression_trigger_tokens = 40000;
    long long compression_target_tokens = 15000;
    bool google_search = false; // plan D10: off in v1
    std::string turn_detection; // "" (balanced) | "patient" | "snappy"
    std::string resume_handle;  // optional RAM-only handle for reconnects
    int handshake_timeout_ms = 15000;
};

struct GeminiLiveUsage {
    long long prompt = 0;
    long long response = 0;
    long long total = 0;
    long long thoughts = 0;
    long long prompt_text = 0;
    long long prompt_audio = 0;
    long long response_audio = 0;
    long long response_text = 0;
};

[[nodiscard]] GeminiLiveUsage parse_gemini_live_usage(const JsonValue& usage_metadata);

struct GeminiLiveCloseInfo {
    bool final = false; // do not auto-reconnect (quota/auth/policy)
    bool quota = false;
    std::string message;
};

// Mirror of the Hermes Desktop close classification: quota regex wins,
// 1008 (auth/policy incl. 120s inactivity) and 1007 are final.
[[nodiscard]] GeminiLiveCloseInfo classify_gemini_close(int code, const std::string& reason);

// Pure wire builders (unit-tested without network).
[[nodiscard]] JsonValue gemini_tool_declarations();
[[nodiscard]] JsonValue build_gemini_live_setup(const GeminiLiveConfig& config);
[[nodiscard]] std::string gemini_setup_frame(const std::string& model);
[[nodiscard]] std::string gemini_base64_encode(const std::uint8_t* data, std::size_t len);
[[nodiscard]] std::string gemini_audio_frame(const std::uint8_t* pcm16,
                                             std::size_t bytes);
[[nodiscard]] std::string gemini_audio_stream_end_frame();
[[nodiscard]] std::string gemini_client_content_frame(const std::string& text,
                                                      bool turn_complete,
                                                      const std::string& role = "user");
[[nodiscard]] std::string gemini_tool_response_frame(
    const std::string& id, const std::string& name, const JsonValue& response,
    const std::string& scheduling = "");

// Mint a single-use ephemeral token with the setup locked server-side.
// The API key travels only in the x-goog-api-key header and is scrubbed
// from every error string. An empty poster selects the production HTTP
// poster (VoiceEngines default_http_poster).
[[nodiscard]] std::optional<std::string> mint_gemini_live_token(
    const GeminiLiveConfig& config, const std::string& api_key, const HttpPoster& poster,
    std::string& error, int deadline_ms = 20000);

struct GeminiLiveEvent {
    enum class Kind {
        SetupComplete,
        SessionResumption, // text = new handle (RAM-only, never persist)
        GoAway,            // text = timeLeft
        InputTranscription,
        OutputTranscription,
        AudioOutput, // audio_pcm = decoded 24kHz s16le
        TurnComplete,
        Interrupted,
        ToolCall, // tool_id/tool_name/tool_args
        ToolCallCancellation,
        Usage,
        ErrorFrame, // text = server error message
    };

    Kind kind = Kind::SetupComplete;
    std::string text;
    std::string tool_id;
    std::string tool_name;
    JsonValue tool_args;
    std::vector<std::string> cancelled_ids;
    std::vector<std::uint8_t> audio_pcm;
    GeminiLiveUsage usage;
};

using GeminiLiveCallback = std::function<void(const GeminiLiveEvent&)>;

class GeminiLiveClient {
public:
    GeminiLiveClient(GeminiLiveConfig config, GeminiLiveCallback callback,
                     ByteStreamFactory transport_factory = {},
                     HttpPoster poster = {});
    ~GeminiLiveClient();

    GeminiLiveClient(const GeminiLiveClient&) = delete;
    GeminiLiveClient& operator=(const GeminiLiveClient&) = delete;

    // Mint (poster + api_key) then connect. Token name is never logged.
    bool mint_and_connect(const std::string& api_key, std::string& error);
    // Dial + handshake + send the constrained setup frame. The token is
    // the ephemeral auth-token name from mint_gemini_live_token.
    bool connect(const std::string& token, std::string& error);
    void close();

    // Drive IO once; events dispatch synchronously to the callback.
    // Returns false when the transport closed/died.
    bool pump(int timeout_ms);
    [[nodiscard]] bool connected() const { return transport_ != nullptr && handshake_done_; }
    [[nodiscard]] bool setup_complete() const { return setup_done_; }
    [[nodiscard]] const std::string& resume_handle() const { return resume_handle_; }
    [[nodiscard]] const std::string& last_error() const { return last_error_; }

    bool send_audio_pcm16(const std::uint8_t* data, std::size_t bytes, std::string& error);
    bool send_audio_stream_end(std::string& error);
    bool send_text_turn(const std::string& text, std::string& error);
    bool send_client_note(const std::string& text, std::string& error);
    // Full clientContent control (seed turns with explicit roles).
    bool send_client_content(const std::string& text, bool turn_complete,
                             const std::string& role, std::string& error);
    bool send_tool_response(const std::string& id, const std::string& name,
                            const JsonValue& response, const std::string& scheduling,
                            std::string& error);

private:
    bool send_text_frame(const std::string& text, std::string& error);
    void dispatch_message(const std::string& text);
    void fail(const std::string& error);

    GeminiLiveConfig config_;
    GeminiLiveCallback callback_;
    ByteStreamFactory transport_factory_; // empty = production TLS factory
    HttpPoster poster_;

    std::unique_ptr<ByteStream> transport_;
    WsDecoder decoder_;
    WsMessageAssembler assembler_;
    bool handshake_done_ = false;
    bool setup_done_ = false;
    bool dead_ = false;
    bool closed_ = false;
    std::string resume_handle_;
    std::string last_error_;
};

} // namespace realmheart::services::companion
