#include "services/companion/VoiceEngines.hpp"

#include "services/companion/GatewayProtocol.hpp"

#include <gio/gio.h>

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>
#include <unistd.h>

namespace realmheart::services::companion {
namespace {

[[nodiscard]] std::string expand_home(const std::string& value) {
    if (value.rfind("~/", 0) == 0) {
        if (const char* home = std::getenv("HOME"); home != nullptr && home[0] != '\0') {
            return std::string(home) + value.substr(1);
        }
    }
    return value;
}

[[nodiscard]] std::optional<std::string> read_file_bytes(const std::string& path) {
    std::error_code ec;
    const auto status = std::filesystem::symlink_status(path, ec);
    if (ec || !std::filesystem::is_regular_file(status)) {
        return std::nullopt;
    }
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > 64ull * 1024 * 1024) {
        return std::nullopt;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    if (in.bad()) {
        return std::nullopt;
    }
    return buffer.str();
}

[[nodiscard]] bool write_file_bytes(const std::string& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out << bytes;
    out.flush();
    if (!out) {
        return false;
    }
    out.close();
    return static_cast<bool>(out);
}

[[nodiscard]] bool contains_control_chars(const std::string& value) {
    for (const unsigned char ch : value) {
        if (ch < 0x20 || ch == 0x7f) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::string api_key_for(const VoiceEngineConfig& config) {
    if (config.cloud_api_key_env.empty()) {
        return {};
    }
    const char* value = std::getenv(config.cloud_api_key_env.c_str());
    return value != nullptr ? std::string(value) : std::string{};
}

[[nodiscard]] EngineResult engine_error(std::string message) {
    EngineResult result;
    result.error = std::move(message);
    return result;
}

class CommandSttEngine final : public ISttEngine {
public:
    CommandSttEngine(VoiceEngineConfig config, CommandRunner runner)
        : config_(std::move(config)), runner_(std::move(runner)) {}

    [[nodiscard]] EngineResult transcribe(const std::string& wav_path) override {
        const auto rendered = render_command_template(
            config_.local_command,
            {{"wav", wav_path}, {"model", expand_home(config_.local_model_path)}});
        if (!rendered.has_value()) {
            return engine_error(
                "stt: local command template has an empty or unknown placeholder");
        }
        const std::vector<std::string>& argv = *rendered;
        if (argv.empty()) {
            return engine_error("stt: local command template is empty");
        }
        const core::CommandResult result = runner_(argv);
        if (!result.succeeded()) {
            return engine_error("stt: local engine failed: " +
                                core::command_failure_detail(result, "exit failure"));
        }
        const std::string trimmed = core::trim(result.output);
        EngineResult ok;
        const std::size_t json_start = trimmed.find('{');
        if (json_start != std::string::npos) {
            const std::optional<std::string> text =
                extract_stt_text(trimmed.substr(json_start));
            if (!text.has_value()) {
                return engine_error("stt: local engine JSON output has no transcript text");
            }
            ok.ok = true;
            ok.text = *text;
            return ok;
        }
        // Plain-text transcribers: the transcript is the last non-empty line
        // (earlier lines are banners/progress, never transcript content).
        std::string last;
        std::istringstream lines(trimmed);
        std::string line;
        while (std::getline(lines, line)) {
            const std::string candidate = core::trim(line);
            if (!candidate.empty()) {
                last = candidate;
            }
        }
        if (last.empty()) {
            return engine_error("stt: local engine produced no transcript (empty output)");
        }
        ok.ok = true;
        ok.text = std::move(last);
        return ok;
    }

private:
    VoiceEngineConfig config_;
    CommandRunner runner_;
};

class CommandTtsEngine final : public ITtsEngine {
public:
    CommandTtsEngine(VoiceEngineConfig config, CommandRunner runner)
        : config_(std::move(config)), runner_(std::move(runner)) {}

    [[nodiscard]] EngineResult synthesize(const std::string& text,
                                          const std::string& wav_out_path) override {
        // The text goes through a temp file so shell-sensitive prose never
        // lands on an argv (and templates stay uniform across engines).
        char tmpl[] = "/tmp/realmheart-companion-tts-XXXXXX";
        const int fd = g_mkstemp(tmpl);
        if (fd < 0) {
            return engine_error("tts: cannot create temp text file");
        }
        const std::string text_path = tmpl;
        {
            std::ofstream out(text_path, std::ios::trunc);
            out << text;
            if (!out) {
                ::close(fd);
                std::remove(text_path.c_str());
                return engine_error("tts: cannot write temp text file");
            }
        }
        ::close(fd);
        const auto rendered = render_command_template(
            config_.local_command,
            {{"text_file", text_path},
             {"text", text},
             {"wav_out", wav_out_path},
             {"voice", config_.voice},
             {"model", expand_home(config_.local_model_path)},
             {"adapter", expand_home(config_.local_model_path)}});
        EngineResult result;
        if (!rendered.has_value()) {
            result = engine_error(
                "tts: local command template has an empty or unknown placeholder");
        } else if (rendered->empty()) {
            result = engine_error("tts: local command template is empty");
        } else {
            const core::CommandResult run = runner_(*rendered);
            if (!run.succeeded()) {
                result = engine_error("tts: local engine failed: " +
                                      core::command_failure_detail(run, "exit failure"));
            } else {
                std::error_code ec;
                const auto size = std::filesystem::file_size(wav_out_path, ec);
                if (ec || size == 0) {
                    result = engine_error("tts: local engine produced no audio");
                } else {
                    result.ok = true;
                }
            }
        }
        std::remove(text_path.c_str());
        return result;
    }

private:
    VoiceEngineConfig config_;
    CommandRunner runner_;
};

class CloudSttEngine final : public ISttEngine {
public:
    CloudSttEngine(VoiceEngineConfig config, HttpPoster poster)
        : config_(std::move(config)), poster_(std::move(poster)) {}

    [[nodiscard]] EngineResult transcribe(const std::string& wav_path) override {
        if (config_.cloud_endpoint.empty()) {
            return engine_error("stt: cloud endpoint is not configured");
        }
        if (contains_control_chars(config_.cloud_endpoint) ||
            contains_control_chars(config_.cloud_model)) {
            return engine_error("stt: cloud endpoint/model contains control characters");
        }
        const std::optional<std::string> wav = read_file_bytes(wav_path);
        if (!wav.has_value()) {
            return engine_error("stt: cannot read wav file (missing, not regular, or over 64 MiB): " +
                                wav_path);
        }
        const std::string boundary = "realmheart-voice-boundary";
        const std::string body = build_multipart_body(
            boundary, {{"model", config_.cloud_model}}, "file", "audio.wav", "audio/wav", *wav);
        std::vector<std::pair<std::string, std::string>> headers{
            {"Content-Type", "multipart/form-data; boundary=" + boundary}};
        const std::string key = api_key_for(config_);
        if (!config_.cloud_api_key_env.empty() && key.empty()) {
            return engine_error("stt: api key env " + config_.cloud_api_key_env + " is not set");
        }
        if (contains_control_chars(key)) {
            return engine_error("stt: api key contains control characters");
        }
        if (!key.empty()) {
            headers.emplace_back("Authorization", "Bearer " + key);
        }
        std::string error;
        const std::optional<std::string> response =
            poster_(config_.cloud_endpoint, headers, body, 120000, error);
        if (!response.has_value()) {
            return engine_error("stt: cloud request failed: " + error);
        }
        const std::optional<std::string> text = extract_stt_text(*response);
        if (!text.has_value()) {
            return engine_error("stt: cloud response has no transcript text field");
        }
        EngineResult ok;
        ok.ok = true;
        ok.text = *text;
        return ok;
    }

private:
    VoiceEngineConfig config_;
    HttpPoster poster_;
};

class CloudTtsEngine final : public ITtsEngine {
public:
    CloudTtsEngine(VoiceEngineConfig config, HttpPoster poster)
        : config_(std::move(config)), poster_(std::move(poster)) {}

    [[nodiscard]] EngineResult synthesize(const std::string& text,
                                          const std::string& wav_out_path) override {
        if (config_.cloud_endpoint.empty()) {
            return engine_error("tts: cloud endpoint is not configured");
        }
        if (contains_control_chars(config_.cloud_endpoint) ||
            contains_control_chars(config_.cloud_model) ||
            contains_control_chars(config_.voice)) {
            return engine_error("tts: cloud endpoint/model/voice contains control characters");
        }
        const std::string key = api_key_for(config_);
        if (!config_.cloud_api_key_env.empty() && key.empty()) {
            return engine_error("tts: api key env " + config_.cloud_api_key_env + " is not set");
        }
        if (contains_control_chars(key)) {
            return engine_error("tts: api key contains control characters");
        }
        std::vector<std::pair<std::string, std::string>> headers{
            {"Content-Type", "application/json"}};
        if (!key.empty()) {
            headers.emplace_back("Authorization", "Bearer " + key);
        }
        std::string error;
        const std::optional<std::string> response = poster_(
            config_.cloud_endpoint, headers,
            build_tts_json_body(config_.cloud_model, text, config_.voice), 120000, error);
        if (!response.has_value()) {
            return engine_error("tts: cloud request failed: " + error);
        }
        if (response->empty() || !write_file_bytes(wav_out_path, *response)) {
            return engine_error("tts: cloud engine returned no audio");
        }
        EngineResult ok;
        ok.ok = true;
        return ok;
    }

private:
    VoiceEngineConfig config_;
    HttpPoster poster_;
};

// --- Minimal HTTP/1.1 client over GIO sockets (no new dependency) ---

struct ParsedUrl {
    bool tls = false;
    std::string host;
    int port = 80;
    std::string path = "/";
};

// Decoded path/query must never carry controls or spaces into a request
// line (GUri percent-decodes %0d%0a/%20 into literal bytes).
[[nodiscard]] bool path_safe(const std::string& value) {
    for (const unsigned char ch : value) {
        if (ch <= 0x20 || ch == 0x7f) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] std::optional<ParsedUrl> parse_url(const std::string& url) {
    if (contains_control_chars(url)) {
        return std::nullopt;
    }
    GError* gerror = nullptr;
    GUri* uri = g_uri_parse(url.c_str(), G_URI_FLAGS_NONE, &gerror);
    if (uri == nullptr) {
        if (gerror != nullptr) {
            g_error_free(gerror);
        }
        return std::nullopt;
    }
    ParsedUrl out;
    const char* scheme = g_uri_get_scheme(uri);
    if (scheme != nullptr && std::string(scheme) == "https") {
        out.tls = true;
        out.port = 443;
    } else if (scheme != nullptr && std::string(scheme) == "http") {
        out.port = 80;
    } else {
        g_uri_unref(uri);
        return std::nullopt;
    }
    const char* host = g_uri_get_host(uri);
    if (host == nullptr || host[0] == '\0' || g_uri_get_user(uri) != nullptr) {
        g_uri_unref(uri);
        return std::nullopt;
    }
    out.host = host;
    // L-10: the decoded host goes into the Host: header verbatim —
    // run it through the same control/space rejection as path/query
    // (GUri percent-decoding can smuggle %0d%0a into the host).
    if (!path_safe(out.host)) {
        g_uri_unref(uri);
        return std::nullopt;
    }
    const int port = g_uri_get_port(uri);
    if (port != -1) {
        if (port < 1 || port > 65535) {
            g_uri_unref(uri);
            return std::nullopt;
        }
        out.port = port;
    }
    const char* path = g_uri_get_path(uri);
    out.path = path != nullptr && path[0] != '\0' ? path : "/";
    if (!path_safe(out.path)) {
        g_uri_unref(uri);
        return std::nullopt;
    }
    if (const char* query = g_uri_get_query(uri); query != nullptr) {
        if (!path_safe(query)) {
            g_uri_unref(uri);
            return std::nullopt;
        }
        out.path += "?";
        out.path += query;
    }
    g_uri_unref(uri);
    return out;
}

[[nodiscard]] std::optional<std::string> decode_chunked(const std::string& body) {
    std::string out;
    std::size_t pos = 0;
    while (true) {
        const std::size_t eol = body.find("\r\n", pos);
        if (eol == std::string::npos) {
            return std::nullopt;
        }
        const std::string size_line = body.substr(pos, eol - pos);
        const std::string size_hex = size_line.substr(0, size_line.find(';'));
        if (size_hex.empty()) {
            return std::nullopt;
        }
        for (const char ch : size_hex) {
            if (!std::isxdigit(static_cast<unsigned char>(ch))) {
                return std::nullopt;
            }
        }
        const long chunk = std::strtol(size_hex.c_str(), nullptr, 16);
        const std::size_t start = eol + 2;
        if (chunk == 0) {
            // Optional trailers, terminated by an empty line.
            std::size_t tpos = start;
            while (true) {
                const std::size_t teol = body.find("\r\n", tpos);
                if (teol == std::string::npos) {
                    return std::nullopt;
                }
                if (teol == tpos) {
                    return out;
                }
                tpos = teol + 2;
            }
        }
        if (start + static_cast<std::size_t>(chunk) + 2 > body.size() ||
            body.compare(start + static_cast<std::size_t>(chunk), 2, "\r\n") != 0) {
            return std::nullopt;
        }
        out.append(body, start, static_cast<std::size_t>(chunk));
        pos = start + static_cast<std::size_t>(chunk) + 2;
    }
}

[[nodiscard]] std::optional<std::size_t> content_length_of(const std::string& head) {
    std::istringstream lines(head);
    std::string line;
    while (std::getline(lines, line)) {
        std::string lowered = line;
        for (char& ch : lowered) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        const std::string prefix = "content-length:";
        if (lowered.rfind(prefix, 0) == 0) {
            const std::string value = core::trim(line.substr(prefix.size()));
            if (value.empty()) {
                return std::nullopt;
            }
            for (const char ch : value) {
                if (!std::isdigit(static_cast<unsigned char>(ch))) {
                    return std::nullopt;
                }
            }
            return static_cast<std::size_t>(std::strtoull(value.c_str(), nullptr, 10));
        }
    }
    return std::nullopt;
}

[[nodiscard]] bool header_is_chunked(const std::string& head) {
    std::istringstream lines(head);
    std::string line;
    while (std::getline(lines, line)) {
        std::string lowered = line;
        for (char& ch : lowered) {
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        }
        if (lowered.rfind("transfer-encoding:", 0) == 0 &&
            lowered.find("chunked") != std::string::npos) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] std::optional<std::string> gio_http_post(
    const std::string& url, const std::vector<std::pair<std::string, std::string>>& headers,
    const std::string& body, int deadline_ms, std::string& error) {
    const std::optional<ParsedUrl> parsed = parse_url(url);
    if (!parsed.has_value()) {
        error = "unsupported or malformed URL";
        return std::nullopt;
    }
    GCancellable* cancellable = g_cancellable_new();
    // Overall deadline enforced by a timer THREAD (the calling thread is
    // blocked in synchronous IO and never pumps the GLib main context, so
    // g_timeout_add would never fire). The timer wakes in slices so the
    // join in finish() stays prompt.
    auto deadline_done = std::make_shared<std::atomic<bool>>(false);
    std::thread deadline_thread([cancellable, deadline_done, deadline_ms]() {
        const auto until = std::chrono::steady_clock::now() +
                           std::chrono::milliseconds(deadline_ms > 0 ? deadline_ms : 1);
        while (!deadline_done->load()) {
            if (std::chrono::steady_clock::now() >= until) {
                g_cancellable_cancel(cancellable);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
    });
    auto finish = [&](std::optional<std::string> value) {
        deadline_done->store(true);
        deadline_thread.join();
        g_object_unref(cancellable);
        return value;
    };
    for (const auto& [name, value] : headers) {
        if (contains_control_chars(name) || contains_control_chars(value)) {
            error = "header contains control characters";
            return finish(std::nullopt);
        }
    }
    GSocketClient* client = g_socket_client_new();
    g_socket_client_set_timeout(client, deadline_ms / 1000 > 0 ? deadline_ms / 1000 : 1);
    GError* gerror = nullptr;
    GSocketConnection* raw = g_socket_client_connect_to_host(
        client, parsed->host.c_str(), static_cast<guint16>(parsed->port), cancellable, &gerror);
    if (raw == nullptr) {
        error = gerror != nullptr ? gerror->message : "connect failed";
        if (gerror != nullptr) {
            g_error_free(gerror);
        }
        g_object_unref(client);
        return finish(std::nullopt);
    }
    GIOStream* stream = G_IO_STREAM(raw);
    GTlsConnection* tls = nullptr;
    if (parsed->tls) {
        GSocketConnectable* identity =
            g_network_address_new(parsed->host.c_str(), static_cast<guint>(parsed->port));
        GTlsClientConnection* client_tls =
            G_TLS_CLIENT_CONNECTION(g_tls_client_connection_new(stream, identity, &gerror));
        g_object_unref(identity);
        if (client_tls == nullptr) {
            error = gerror != nullptr ? gerror->message : "tls connection creation failed";
            if (gerror != nullptr) {
                g_error_free(gerror);
            }
            g_object_unref(client);
            g_object_unref(raw);
            return finish(std::nullopt);
        }
        tls = G_TLS_CONNECTION(client_tls);
        if (!g_tls_connection_handshake(tls, cancellable, &gerror)) {
            error = gerror != nullptr ? gerror->message : "tls handshake failed";
            if (gerror != nullptr) {
                g_error_free(gerror);
            }
            g_object_unref(client);
            g_object_unref(tls);
            g_object_unref(raw);
            return finish(std::nullopt);
        }
        stream = G_IO_STREAM(tls);
    }
    std::ostringstream request;
    const bool default_port =
        (!parsed->tls && parsed->port == 80) || (parsed->tls && parsed->port == 443);
    const std::string host_header =
        (parsed->host.find(':') != std::string::npos ? "[" + parsed->host + "]"
                                                     : parsed->host) +
        (default_port ? std::string{} : ":" + std::to_string(parsed->port));
    request << "POST " << parsed->path << " HTTP/1.1\r\n"
            << "Host: " << host_header << "\r\n"
            << "Content-Length: " << body.size() << "\r\n"
            << "Connection: close\r\n";
    for (const auto& [name, value] : headers) {
        request << name << ": " << value << "\r\n";
    }
    request << "\r\n" << body;
    const std::string request_text = request.str();
    GOutputStream* out_stream = g_io_stream_get_output_stream(stream);
    if (!g_output_stream_write_all(out_stream, request_text.data(), request_text.size(),
                                   nullptr, cancellable, &gerror)) {
        error = gerror != nullptr ? gerror->message : "write failed";
        if (gerror != nullptr) {
            g_error_free(gerror);
        }
        g_object_unref(client);
        if (tls != nullptr) {
            g_object_unref(tls);
        }
        g_object_unref(raw);
        return finish(std::nullopt);
    }
    std::string response;
    char buffer[16384];
    GInputStream* in_stream = g_io_stream_get_input_stream(stream);
    while (true) {
        const gssize read = g_input_stream_read(in_stream, buffer, sizeof(buffer),
                                                cancellable, &gerror);
        if (read < 0) {
            error = gerror != nullptr ? gerror->message : "read failed";
            if (gerror != nullptr) {
                g_error_free(gerror);
            }
            g_object_unref(client);
            if (tls != nullptr) {
                g_object_unref(tls);
            }
            g_object_unref(raw);
            return finish(std::nullopt);
        }
        if (read == 0) {
            break;
        }
        response.append(buffer, static_cast<std::size_t>(read));
        if (response.size() > 64u * 1024u * 1024u) {
            error = "response exceeds 64 MiB cap";
            g_object_unref(client);
            if (tls != nullptr) {
                g_object_unref(tls);
            }
            g_object_unref(raw);
            return finish(std::nullopt);
        }
    }
    g_object_unref(client);
    if (tls != nullptr) {
        g_object_unref(tls);
    }
    g_object_unref(raw);

    const std::size_t split = response.find("\r\n\r\n");
    if (split == std::string::npos) {
        error = "malformed HTTP response";
        return finish(std::nullopt);
    }
    const std::string head = response.substr(0, split);
    std::string payload = response.substr(split + 4);
    int status = 0;
    std::sscanf(head.c_str(), "HTTP/%*s %d", &status);
    if (header_is_chunked(head)) {
        const std::optional<std::string> decoded = decode_chunked(payload);
        if (!decoded.has_value()) {
            error = "malformed chunked response";
            return finish(std::nullopt);
        }
        payload = *decoded;
    } else if (const std::optional<std::size_t> expected = content_length_of(head);
               expected.has_value() && payload.size() != *expected) {
        error = "truncated response: content-length mismatch";
        return finish(std::nullopt);
    }
    if (status < 200 || status >= 300) {
        error = "http " + std::to_string(status) + ": " + payload.substr(0, 200);
        return finish(std::nullopt);
    }
    return finish(payload);
}

} // namespace

bool voice_endpoint_valid(const std::string& url) {
    return parse_url(url).has_value();
}

// L-10: plaintext-http cloud endpoints send audio + the Bearer key
// unencrypted. Loopback endpoints (local dev servers) are exempt —
// everything else must warn in status/configure surfaces.
bool cloud_endpoint_plaintext_warning(const VoiceEngineConfig& engine) {
    if (engine.backend != VoiceBackend::Cloud) {
        return false;
    }
    const auto parsed = parse_url(engine.cloud_endpoint);
    if (!parsed.has_value() || parsed->tls) {
        return false;
    }
    std::string host = parsed->host;
    std::transform(host.begin(), host.end(), host.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return host != "localhost" && host != "127.0.0.1" && host != "::1";
}

CommandRunner default_command_runner(int deadline_ms) {
    return [deadline_ms](const std::vector<std::string>& argv) {
        core::CommandOptions options;
        options.deadline = std::chrono::milliseconds(deadline_ms);
        options.max_output_bytes = 1024u * 1024u;
        options.separate_stderr = true; // engine banners must not pollute stdout transcripts
        return core::run_capture(argv, options);
    };
}

HttpPoster default_http_poster() {
    return [](const std::string& url,
              const std::vector<std::pair<std::string, std::string>>& headers,
              const std::string& body, int deadline_ms, std::string& error) {
        return gio_http_post(url, headers, body, deadline_ms, error);
    };
}

std::optional<std::vector<std::string>> render_command_template(
    const std::string& templ, const std::map<std::string, std::string>& values) {
    std::vector<std::string> argv;
    std::istringstream tokens(templ);
    std::string token;
    while (tokens >> token) {
        std::string rendered;
        std::size_t pos = 0;
        while (pos < token.size()) {
            if (token[pos] == '{') {
                const std::size_t close = token.find('}', pos);
                if (close == std::string::npos) {
                    return std::nullopt;
                }
                const std::string key = token.substr(pos + 1, close - pos - 1);
                const auto it = values.find(key);
                if (it == values.end() || it->second.empty()) {
                    return std::nullopt;
                }
                rendered += expand_home(it->second);
                pos = close + 1;
                continue;
            }
            rendered += token[pos];
            ++pos;
        }
        if (!rendered.empty()) {
            argv.push_back(std::move(rendered));
        }
    }
    return argv;
}

std::string build_multipart_body(
    const std::string& boundary, const std::vector<std::pair<std::string, std::string>>& fields,
    const std::string& file_field, const std::string& filename, const std::string& content_type,
    const std::string& file_bytes) {
    std::string body;
    for (const auto& [name, value] : fields) {
        body += "--" + boundary + "\r\nContent-Disposition: form-data; name=\"" + name +
                "\"\r\n\r\n" + value + "\r\n";
    }
    body += "--" + boundary +
            "\r\nContent-Disposition: form-data; name=\"" + file_field + "\"; filename=\"" +
            filename + "\"\r\nContent-Type: " + content_type + "\r\n\r\n";
    body += file_bytes;
    body += "\r\n--" + boundary + "--\r\n";
    return body;
}

std::string build_tts_json_body(const std::string& model, const std::string& text,
                                const std::string& voice) {
    JsonValue::Object root;
    root.emplace_back("model", JsonValue(model));
    root.emplace_back("input", JsonValue(text));
    if (!voice.empty()) {
        root.emplace_back("voice", JsonValue(voice));
    }
    return JsonValue(std::move(root)).dump();
}

std::optional<std::string> extract_stt_text(const std::string& json) {
    const auto parsed = JsonValue::parse(json);
    if (!parsed.has_value() || !parsed->is_object()) {
        return std::nullopt;
    }
    if (const JsonValue* text = parsed->find("text"); text != nullptr && text->is_string()) {
        return text->as_string();
    }
    if (const JsonValue* text = parsed->find("transcript");
        text != nullptr && text->is_string()) {
        return text->as_string();
    }
    if (const JsonValue* choices = parsed->find("choices");
        choices != nullptr && choices->as_array() != nullptr &&
        !choices->as_array()->empty()) {
        const JsonValue& first = choices->as_array()->front();
        if (const JsonValue* text = first.find("text");
            text != nullptr && text->is_string()) {
            return text->as_string();
        }
    }
    return std::nullopt;
}

std::vector<std::string> voice_speak_chunks(const std::string& text) {
    constexpr std::size_t kMaxChunk = 200;
    // Light markdown strip: **bold**, `code`, links keep their label.
    std::string cleaned;
    cleaned.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        if (text.compare(i, 2, "**") == 0 || text.compare(i, 2, "__") == 0) {
            i += 2;
            continue;
        }
        if (text[i] == '`' || text[i] == '*') {
            ++i;
            continue;
        }
        if (text[i] == '[') {
            const std::size_t close = text.find(']', i);
            if (close != std::string::npos && close + 1 < text.size() &&
                text[close + 1] == '(') {
                const std::size_t end = text.find(')', close);
                if (end != std::string::npos) {
                    cleaned.append(text, i + 1, close - i - 1);
                    i = end + 1;
                    continue;
                }
            }
        }
        cleaned += text[i];
        ++i;
    }

    std::vector<std::string> chunks;
    std::string current;
    const auto push_current = [&]() {
        std::string trimmed = core::trim(current);
        if (!trimmed.empty()) {
            chunks.push_back(std::move(trimmed));
        }
        current.clear();
    };
    const auto append_piece = [&](const std::string& piece) {
        if (current.empty()) {
            current = piece;
            return;
        }
        if (current.size() + 1 + piece.size() > kMaxChunk) {
            push_current();
            current = piece;
            return;
        }
        current += ' ';
        current += piece;
    };

    std::size_t pos = 0;
    while (pos < cleaned.size()) {
        // Find the next sentence/clause boundary.
        std::size_t boundary = std::string::npos;
        bool hard = false;
        for (std::size_t i = pos; i < cleaned.size(); ++i) {
            const char ch = cleaned[i];
            if (ch == '\n') {
                boundary = i;
                hard = true;
                break;
            }
            if (ch == '.' || ch == '!' || ch == '?') {
                std::size_t next = i + 1;
                while (next < cleaned.size() && cleaned[next] == ' ') {
                    ++next;
                }
                if (next >= cleaned.size() ||
                    std::isupper(static_cast<unsigned char>(cleaned[next])) ||
                    std::isdigit(static_cast<unsigned char>(cleaned[next])) ||
                    cleaned[next] == '"' || cleaned[next] == '(') {
                    boundary = i + 1;
                    hard = true;
                    break;
                }
            }
            if ((ch == ',' || ch == ';' || ch == ':') && i > pos) {
                boundary = i + 1;
                break;
            }
            if (i - pos >= kMaxChunk) {
                boundary = i;
                break;
            }
        }
        if (boundary == std::string::npos) {
            boundary = cleaned.size();
        }
        const std::string piece = core::trim(cleaned.substr(pos, boundary - pos));
        if (!piece.empty()) {
            if (hard) {
                append_piece(piece);
                push_current();
            } else {
                append_piece(piece);
            }
        }
        pos = boundary;
        while (pos < cleaned.size() &&
               (cleaned[pos] == ' ' || cleaned[pos] == '\n' || cleaned[pos] == '\r')) {
            ++pos;
        }
    }
    push_current();
    return chunks;
}

std::unique_ptr<ISttEngine> make_stt_engine(const VoiceEngineConfig& config,
                                            CommandRunner runner, HttpPoster poster) {
    if (config.backend == VoiceBackend::Cloud) {
        return std::make_unique<CloudSttEngine>(
            config, poster ? std::move(poster) : default_http_poster());
    }
    return std::make_unique<CommandSttEngine>(
        config, runner ? std::move(runner) : default_command_runner());
}

std::unique_ptr<ITtsEngine> make_tts_engine(const VoiceEngineConfig& config,
                                            CommandRunner runner, HttpPoster poster) {
    if (config.backend == VoiceBackend::Cloud) {
        return std::make_unique<CloudTtsEngine>(
            config, poster ? std::move(poster) : default_http_poster());
    }
    return std::make_unique<CommandTtsEngine>(
        config, runner ? std::move(runner) : default_command_runner());
}

} // namespace realmheart::services::companion
