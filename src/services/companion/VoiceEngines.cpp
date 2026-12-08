#include "services/companion/VoiceEngines.hpp"

#include "services/companion/GatewayProtocol.hpp"

#include <gio/gio.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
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
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return buffer.str();
}

[[nodiscard]] bool write_file_bytes(const std::string& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        return false;
    }
    out << bytes;
    return static_cast<bool>(out);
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
        const std::vector<std::string> argv = render_command_template(
            config_.local_command,
            {{"wav", wav_path}, {"model", expand_home(config_.local_model_path)}});
        if (argv.empty()) {
            return engine_error("stt: local command template is empty");
        }
        const core::CommandResult result = runner_(argv);
        if (!result.succeeded()) {
            return engine_error("stt: local engine failed: " +
                                core::command_failure_detail(result, "exit failure"));
        }
        std::string text = core::trim(result.output);
        // Transcribers may print banners; the transcript is the joined text lines.
        std::string joined;
        std::istringstream lines(text);
        std::string line;
        while (std::getline(lines, line)) {
            const std::string trimmed = core::trim(line);
            if (!trimmed.empty()) {
                if (!joined.empty()) {
                    joined += ' ';
                }
                joined += trimmed;
            }
        }
        EngineResult ok;
        ok.ok = true;
        ok.text = std::move(joined);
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
        const std::vector<std::string> argv = render_command_template(
            config_.local_command,
            {{"text_file", text_path},
             {"wav_out", wav_out_path},
             {"voice", config_.voice},
             {"model", expand_home(config_.local_model_path)},
             {"adapter", expand_home(config_.local_model_path)}});
        EngineResult result;
        if (argv.empty()) {
            result = engine_error("tts: local command template is empty");
        } else {
            const core::CommandResult run = runner_(argv);
            if (!run.succeeded()) {
                result = engine_error("tts: local engine failed: " +
                                      core::command_failure_detail(run, "exit failure"));
            } else if (!std::filesystem::exists(wav_out_path) ||
                       std::filesystem::file_size(wav_out_path) == 0) {
                result = engine_error("tts: local engine produced no audio");
            } else {
                result.ok = true;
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
        const std::optional<std::string> wav = read_file_bytes(wav_path);
        if (!wav.has_value()) {
            return engine_error("stt: cannot read wav file: " + wav_path);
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
        if (!key.empty()) {
            headers.emplace_back("Authorization", "Bearer " + key);
        }
        std::string error;
        const std::optional<std::string> response =
            poster_(config_.cloud_endpoint, headers, body, 120000, error);
        if (!response.has_value()) {
            return engine_error("stt: cloud request failed: " + error);
        }
        EngineResult ok;
        ok.ok = true;
        ok.text = extract_stt_text(*response);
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
        const std::string key = api_key_for(config_);
        if (!config_.cloud_api_key_env.empty() && key.empty()) {
            return engine_error("tts: api key env " + config_.cloud_api_key_env + " is not set");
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

[[nodiscard]] std::optional<ParsedUrl> parse_url(const std::string& url) {
    ParsedUrl out;
    std::string rest;
    if (url.rfind("https://", 0) == 0) {
        out.tls = true;
        out.port = 443;
        rest = url.substr(8);
    } else if (url.rfind("http://", 0) == 0) {
        rest = url.substr(7);
    } else {
        return std::nullopt;
    }
    const std::size_t slash = rest.find('/');
    const std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    out.path = slash == std::string::npos ? "/" : rest.substr(slash);
    const std::size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
        out.host = authority.substr(0, colon);
        out.port = std::atoi(authority.substr(colon + 1).c_str());
    } else {
        out.host = authority;
    }
    if (out.host.empty()) {
        return std::nullopt;
    }
    return out;
}

[[nodiscard]] std::string decode_chunked(const std::string& body) {
    std::string out;
    std::size_t pos = 0;
    while (pos < body.size()) {
        const std::size_t eol = body.find("\r\n", pos);
        if (eol == std::string::npos) {
            break;
        }
        const long chunk = std::strtol(body.substr(pos, eol - pos).c_str(), nullptr, 16);
        if (chunk <= 0) {
            break;
        }
        const std::size_t start = eol + 2;
        out.append(body, start, static_cast<std::size_t>(chunk));
        pos = start + static_cast<std::size_t>(chunk) + 2;
    }
    return out;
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
    auto finish = [&](std::optional<std::string> value) {
        g_object_unref(cancellable);
        return value;
    };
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
    request << "POST " << parsed->path << " HTTP/1.1\r\n"
            << "Host: " << parsed->host << "\r\n"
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
    if (head.find("\r\nTransfer-Encoding: chunked") != std::string::npos ||
        head.find("\nTransfer-Encoding: chunked") != std::string::npos) {
        payload = decode_chunked(payload);
    }
    if (status < 200 || status >= 300) {
        error = "http " + std::to_string(status) + ": " + payload.substr(0, 200);
        return finish(std::nullopt);
    }
    return finish(payload);
}

} // namespace

CommandRunner default_command_runner(int deadline_ms) {
    return [deadline_ms](const std::vector<std::string>& argv) {
        core::CommandOptions options;
        options.deadline = std::chrono::milliseconds(deadline_ms);
        options.max_output_bytes = 1024u * 1024u;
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

std::vector<std::string> render_command_template(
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
                if (close != std::string::npos) {
                    const std::string key = token.substr(pos + 1, close - pos - 1);
                    const auto it = values.find(key);
                    if (it != values.end()) {
                        rendered += expand_home(it->second);
                        pos = close + 1;
                        continue;
                    }
                }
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

std::string extract_stt_text(const std::string& json) {
    const auto parsed = JsonValue::parse(json);
    if (!parsed.has_value() || !parsed->is_object()) {
        return {};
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
    return {};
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
