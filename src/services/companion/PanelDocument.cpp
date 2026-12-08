#include "services/companion/PanelDocument.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <optional>
#include <utility>

namespace realmheart::services::companion {
namespace {

// ---------------------------------------------------------------- helpers

std::string lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool starts_with_icase(const std::string& s, const std::string& prefix) {
    if (s.size() < prefix.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

std::string trim_copy(const std::string& s) {
    std::size_t begin = 0;
    while (begin < s.size() && std::isspace(static_cast<unsigned char>(s[begin])) != 0) {
        ++begin;
    }
    std::size_t end = s.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1])) != 0) {
        --end;
    }
    return s.substr(begin, end - begin);
}

void append_utf8(std::string& out, unsigned int cp) {
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp <= 0x10FFFF) {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

std::string decode_entities(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        if (s[i] != '&') {
            out += s[i++];
            continue;
        }
        // Bounded scan: entities are short; never search past 12 bytes.
        std::size_t semi = std::string::npos;
        for (std::size_t k = i + 1; k < s.size() && k <= i + 12; ++k) {
            if (s[k] == ';') {
                semi = k;
                break;
            }
        }
        if (semi == std::string::npos) {
            out += s[i++];
            continue;
        }
        const std::string ent = s.substr(i + 1, semi - i - 1);
        bool decoded = true;
        if (ent == "amp") {
            out += '&';
        } else if (ent == "lt") {
            out += '<';
        } else if (ent == "gt") {
            out += '>';
        } else if (ent == "quot") {
            out += '"';
        } else if (ent == "apos" || ent == "#39") {
            out += '\'';
        } else if (ent == "nbsp") {
            out += ' ';
        } else if (!ent.empty() && ent[0] == '#') {
            unsigned int cp = 0;
            bool ok = ent.size() > 1;
            if (ok && (ent[1] == 'x' || ent[1] == 'X')) {
                if (ent.size() <= 2 || ent.size() - 2 > 6) {
                    ok = false;
                }
                cp = 0;
                for (std::size_t k = 2; ok && k < ent.size(); ++k) {
                    const char c = ent[k];
                    cp *= 16;
                    if (c >= '0' && c <= '9') {
                        cp += static_cast<unsigned int>(c - '0');
                    } else if (c >= 'a' && c <= 'f') {
                        cp += static_cast<unsigned int>(c - 'a' + 10);
                    } else if (c >= 'A' && c <= 'F') {
                        cp += static_cast<unsigned int>(c - 'A' + 10);
                    } else {
                        ok = false;
                    }
                }
            } else {
                if (ent.size() - 1 > 7) {
                    ok = false;
                }
                cp = 0;
                for (std::size_t k = 1; ok && k < ent.size(); ++k) {
                    if (std::isdigit(static_cast<unsigned char>(ent[k])) == 0) {
                        ok = false;
                    } else {
                        cp = cp * 10 + static_cast<unsigned int>(ent[k] - '0');
                    }
                }
            }
            if (ok && cp > 0 && cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF)) {
                append_utf8(out, cp);
            } else {
                decoded = false;
            }
        } else {
            decoded = false;
        }
        if (!decoded) {
            out += s.substr(i, semi - i + 1);
        }
        i = semi + 1;
    }
    return out;
}

std::optional<std::vector<std::uint8_t>> base64_decode(const std::string& input) {
    std::string clean;
    clean.reserve(input.size());
    for (char c : input) {
        if (std::isspace(static_cast<unsigned char>(c)) == 0) {
            clean += c;
        }
    }
    if (clean.empty() || clean.size() % 4 == 1) {
        return std::nullopt;
    }
    const auto value_of = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    std::vector<std::uint8_t> out;
    std::size_t i = 0;
    while (i < clean.size()) {
        const std::size_t remaining = clean.size() - i;
        if (remaining < 4) {
            // Unpadded tail of 2 or 3 chars is tolerated.
            int acc = 0;
            int count = 0;
            for (std::size_t k = 0; k < remaining; ++k) {
                const int v = value_of(clean[i + k]);
                if (v < 0) {
                    return std::nullopt;
                }
                acc = (acc << 6) | v;
                ++count;
            }
            acc <<= (4 - count) * 6;
            if (count >= 2) {
                out.push_back(static_cast<std::uint8_t>((acc >> 16) & 0xFF));
            }
            if (count >= 3) {
                out.push_back(static_cast<std::uint8_t>((acc >> 8) & 0xFF));
            }
            break;
        }
        int values[4] = {0, 0, 0, 0};
        int padding = 0;
        for (int k = 0; k < 4; ++k) {
            const char c = clean[i + static_cast<std::size_t>(k)];
            if (c == '=') {
                ++padding;
                values[k] = 0;
            } else {
                if (padding > 0) {
                    return std::nullopt;
                }
                const int v = value_of(c);
                if (v < 0) {
                    return std::nullopt;
                }
                values[k] = v;
            }
        }
        if (padding > 2) {
            return std::nullopt;
        }
        const unsigned int acc = (static_cast<unsigned int>(values[0]) << 18) |
                                 (static_cast<unsigned int>(values[1]) << 12) |
                                 (static_cast<unsigned int>(values[2]) << 6) |
                                 static_cast<unsigned int>(values[3]);
        out.push_back(static_cast<std::uint8_t>((acc >> 16) & 0xFF));
        if (padding < 2) {
            out.push_back(static_cast<std::uint8_t>((acc >> 8) & 0xFF));
        }
        if (padding < 1) {
            out.push_back(static_cast<std::uint8_t>(acc & 0xFF));
        }
        i += 4;
        if (padding > 0 && i < clean.size()) {
            return std::nullopt; // padding only valid at the very end
        }
    }
    return out;
}

std::string percent_decode(const std::string& s) {
    std::string out;
    const auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size()) {
            const int hi = hex(s[i + 1]);
            const int lo = hex(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out += static_cast<char>((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        out += s[i];
    }
    return out;
}

std::string url_scheme(const std::string& url) {
    const std::size_t colon = url.find(':');
    if (colon == std::string::npos || colon == 0) {
        return "";
    }
    for (std::size_t i = 0; i < colon; ++i) {
        const char c = url[i];
        const bool alpha = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        const bool digit = c >= '0' && c <= '9';
        if (!alpha && !digit && c != '+' && c != '-' && c != '.') {
            return "";
        }
        if (i == 0 && !alpha) {
            return "";
        }
    }
    return lower_ascii(url.substr(0, colon));
}

bool valid_link_url(const std::string& url) {
    const std::string scheme = url_scheme(url);
    if (scheme != "http" && scheme != "https" && scheme != "mailto") {
        return false;
    }
    if (url.size() <= scheme.size() + 1) {
        return false;
    }
    for (char c : url) {
        if (static_cast<unsigned char>(c) <= ' ' || c == '"' || c == '<' || c == '>') {
            return false;
        }
    }
    return true;
}

constexpr std::size_t kMaxPanelInputBytes = 1024 * 1024; // parser entry cap (§5.4 hardening)
constexpr std::size_t kMaxDataUriBytes = 2 * 1024 * 1024; // decoded data-URI cap

bool data_uri_mime_allowed(const std::string& mime) {
    // Raster formats only: SVG (image/svg+xml) never reaches an XML loader.
    static constexpr const char* kRaster[] = {"image/png", "image/jpeg", "image/gif", "image/webp",
                                              "image/bmp", "image/x-icon", "image/vnd.microsoft.icon"};
    for (const char* allowed : kRaster) {
        if (mime == allowed) {
            return true;
        }
    }
    return false;
}

bool local_image_path_allowed(const std::string& decoded) {
    if (decoded.empty() || decoded.find('\0') != std::string::npos) {
        return false;
    }
    std::size_t begin = 0;
    while (begin <= decoded.size()) {
        const std::size_t slash = decoded.find('/', begin);
        const std::string segment =
            decoded.substr(begin, slash == std::string::npos ? std::string::npos : slash - begin);
        if (segment == "..") {
            return false;
        }
        if (slash == std::string::npos) {
            break;
        }
        begin = slash + 1;
    }
    return true;
}

std::string resolve_local_image_path(const std::string& decoded) {
    // Canonicalize lexically and confine to the user's home directory:
    // absolute paths outside $HOME and escapes via ".." (already rejected
    // by the caller) never resolve. Symlink escapes are rechecked with
    // realpath at the file-read sink. Relative paths anchor at $HOME,
    // never the process cwd. Returns "" when confinement fails.
    const char* home_env = std::getenv("HOME");
    if (home_env == nullptr || home_env[0] == '\0') {
        return "";
    }
    const std::filesystem::path home(home_env);
    const std::filesystem::path candidate =
        (!decoded.empty() && decoded[0] == '/') ? std::filesystem::path(decoded) : home / decoded;
    std::error_code ec;
    const std::filesystem::path canonical = std::filesystem::weakly_canonical(candidate, ec);
    if (ec) {
        return "";
    }
    const std::string canon = canonical.string();
    const std::string home_str = std::filesystem::weakly_canonical(home, ec).string();
    if (ec || (canon != home_str && !canon.starts_with(home_str + "/"))) {
        return "";
    }
    return canon;
}

std::optional<PanelImage> classify_image_src(const std::string& raw_src, const std::string& alt) {
    const std::string src = trim_copy(raw_src);
    if (src.empty()) {
        return std::nullopt;
    }
    PanelImage image;
    image.alt = alt;
    if (starts_with_icase(src, "data:")) {
        const std::size_t comma = src.find(',');
        if (comma == std::string::npos) {
            return std::nullopt;
        }
        const std::string header = lower_ascii(src.substr(5, comma - 5));
        if (header.find("base64") == std::string::npos) {
            return std::nullopt; // percent-encoded data URIs are not decoded (v1)
        }
        const std::string mime = trim_copy(header.substr(0, header.find(';')));
        if (!data_uri_mime_allowed(mime)) {
            return std::nullopt; // raster allowlist; SVG/unknown degrade to alt text
        }
        auto bytes = base64_decode(src.substr(comma + 1));
        if (!bytes.has_value() || bytes->empty() || bytes->size() > kMaxDataUriBytes) {
            return std::nullopt;
        }
        image.bytes = std::move(*bytes);
        image.mime = mime;
        return image;
    }
    const std::string scheme = url_scheme(src);
    if (!scheme.empty()) {
        if (scheme != "file") {
            return std::nullopt; // remote/other schemes degrade to alt text
        }
        std::string rest = src.substr(src.find(':') + 1);
        if (starts_with_icase(rest, "//")) {
            rest = rest.substr(2);
            if (!rest.empty() && rest[0] != '/') {
                const std::size_t slash = rest.find('/');
                if (slash == std::string::npos) {
                    return std::nullopt;
                }
                rest = rest.substr(slash); // drop hostname segment (localhost etc.)
            }
        }
        const std::string decoded = percent_decode(rest);
        if (!local_image_path_allowed(decoded)) {
            return std::nullopt;
        }
        image.path = resolve_local_image_path(decoded);
        if (image.path.empty()) {
            return std::nullopt; // outside the HOME confinement root
        }
        return image;
    }
    // No scheme: a local (possibly relative) path.
    const std::string decoded = percent_decode(src);
    if (!local_image_path_allowed(decoded)) {
        return std::nullopt;
    }
    image.path = resolve_local_image_path(decoded);
    if (image.path.empty()) {
        return std::nullopt; // outside the HOME confinement root
    }
    return image;
}

// ---------------------------------------------------------------- run builder

struct InlineStyle {
    bool bold = false;
    bool italic = false;
    bool code = false;
    bool underline = false;
    std::string link;
};

class RunBuilder {
public:
    std::vector<PanelRun> runs;

    [[nodiscard]] bool empty() const { return runs.empty(); }

    void append(const std::string& text, const InlineStyle& style) {
        if (text.empty()) {
            return;
        }
        if (!runs.empty()) {
            PanelRun& last = runs.back();
            if (last.bold == style.bold && last.italic == style.italic && last.code == style.code &&
                last.underline == style.underline && last.link_url == style.link) {
                last.text += text;
                return;
            }
        }
        PanelRun run;
        run.text = text;
        run.bold = style.bold;
        run.italic = style.italic;
        run.code = style.code;
        run.underline = style.underline;
        run.link_url = style.link;
        runs.push_back(std::move(run));
    }

    // Append with whitespace collapsing (HTML text / markdown prose).
    void append_collapsed(const std::string& text, const InlineStyle& style) {
        std::string chunk;
        for (char c : text) {
            if (c == '\t' || c == '\r' || c == '\n' || c == ' ') {
                if (!last_was_space_) {
                    chunk += ' ';
                    last_was_space_ = true;
                }
            } else {
                chunk += c;
                last_was_space_ = false;
            }
        }
        append(chunk, style);
    }

    void append_newline(const InlineStyle& style) {
        append("\n", style);
        last_was_space_ = true;
    }

    void trim_edges() {
        std::size_t first_run = 0;
        while (first_run < runs.size()) {
            std::string& front = runs[first_run].text;
            const std::size_t first = front.find_first_not_of(" \t\r\n");
            if (first == std::string::npos) {
                ++first_run;
                continue;
            }
            if (first > 0) {
                front.erase(0, first);
            }
            break;
        }
        std::size_t last_run = runs.size();
        while (last_run > first_run) {
            std::string& back = runs[last_run - 1].text;
            const std::size_t last = back.find_last_not_of(" \t\r\n");
            if (last == std::string::npos) {
                --last_run;
                continue;
            }
            if (last + 1 < back.size()) {
                back.erase(last + 1);
            }
            break;
        }
        if (first_run > 0 || last_run < runs.size()) {
            runs.erase(runs.begin() + static_cast<long>(first_run),
                       runs.begin() + static_cast<long>(last_run));
        }
        last_was_space_ = false;
    }

    void reset() {
        runs.clear();
        last_was_space_ = true;
    }

private:
    bool last_was_space_ = true;
};

// ---------------------------------------------------------------- HTML subset

bool is_strip_tag(const std::string& name) {
    static constexpr const char* kStrip[] = {"script", "style",   "iframe", "object", "embed",
                                             "form",   "select",  "textarea", "svg",  "math",
                                             "template", "noscript", "button"};
    for (const char* tag : kStrip) {
        if (name == tag) {
            return true;
        }
    }
    return false;
}

bool is_void_tag(const std::string& name) {
    static constexpr const char* kVoid[] = {"area", "base", "br", "col", "embed", "hr", "img",
                                            "input", "link", "meta", "param", "source", "track", "wbr"};
    for (const char* tag : kVoid) {
        if (name == tag) {
            return true;
        }
    }
    return false;
}

struct HtmlTag {
    std::string name;                 // lowercased
    bool closing = false;
    bool self_closing = false;
    std::map<std::string, std::string> attrs; // lowercased names, entity-decoded values
};

// Parse one tag starting at html[pos] == '<'. Returns {tag, next_pos}; on a
// comment/declaration/PI returns an empty name with next_pos past it; on a
// stray '<' (not a tag) returns nullopt and next_pos = pos + 1.
std::optional<std::pair<HtmlTag, std::size_t>> parse_html_tag(const std::string& html, std::size_t pos) {
    const std::size_t n = html.size();
    std::size_t i = pos + 1;
    if (i >= n) {
        return std::nullopt;
    }
    if (html.compare(i, 3, "!--") == 0) {
        const std::size_t end = html.find("-->", i + 3);
        return std::pair<HtmlTag, std::size_t>{HtmlTag{}, end == std::string::npos ? n : end + 3};
    }
    if (html[i] == '!' || html[i] == '?') {
        const std::size_t end = html.find('>', i);
        return std::pair<HtmlTag, std::size_t>{HtmlTag{}, end == std::string::npos ? n : end + 1};
    }
    HtmlTag tag;
    if (html[i] == '/') {
        tag.closing = true;
        ++i;
    }
    const std::size_t name_begin = i;
    while (i < n && (std::isalnum(static_cast<unsigned char>(html[i])) != 0 || html[i] == '-')) {
        ++i;
    }
    if (i == name_begin) {
        return std::nullopt; // '<' followed by non-name: literal text
    }
    tag.name = lower_ascii(html.substr(name_begin, i - name_begin));
    // Scan to '>' respecting quotes; collect attributes on the way.
    bool in_single = false;
    bool in_double = false;
    std::size_t j = i;
    while (j < n) {
        const char c = html[j];
        if (in_single) {
            if (c == '\'') in_single = false;
        } else if (in_double) {
            if (c == '"') in_double = false;
        } else if (c == '\'') {
            in_single = true;
        } else if (c == '"') {
            in_double = true;
        } else if (c == '>') {
            break;
        }
        ++j;
    }
    const std::size_t content_end = j; // at '>' or EOF
    // Trailing '/' before '>' (ignoring whitespace) marks self-closing.
    std::size_t tail = content_end;
    while (tail > i && std::isspace(static_cast<unsigned char>(html[tail - 1])) != 0) {
        --tail;
    }
    if (tail > i && html[tail - 1] == '/') {
        tag.self_closing = true;
    }
    // Attributes between i and content_end.
    std::size_t k = i;
    while (k < content_end) {
        while (k < content_end &&
               (std::isspace(static_cast<unsigned char>(html[k])) != 0 || html[k] == '/')) {
            ++k;
        }
        if (k >= content_end) {
            break;
        }
        const std::size_t attr_begin = k;
        while (k < content_end &&
               (std::isalnum(static_cast<unsigned char>(html[k])) != 0 || html[k] == '-' ||
                html[k] == '_' || html[k] == ':')) {
            ++k;
        }
        if (k == attr_begin) {
            ++k;
            continue;
        }
        std::string attr_name = lower_ascii(html.substr(attr_begin, k - attr_begin));
        while (k < content_end && std::isspace(static_cast<unsigned char>(html[k])) != 0) {
            ++k;
        }
        std::string value;
        if (k < content_end && html[k] == '=') {
            ++k;
            while (k < content_end && std::isspace(static_cast<unsigned char>(html[k])) != 0) {
                ++k;
            }
            if (k < content_end && (html[k] == '"' || html[k] == '\'')) {
                const char quote = html[k++];
                const std::size_t value_begin = k;
                while (k < content_end && html[k] != quote) {
                    ++k;
                }
                value = html.substr(value_begin, k - value_begin);
                if (k < content_end) {
                    ++k; // closing quote
                }
            } else {
                const std::size_t value_begin = k;
                while (k < content_end && std::isspace(static_cast<unsigned char>(html[k])) == 0) {
                    ++k;
                }
                value = html.substr(value_begin, k - value_begin);
                if (k >= content_end && tag.self_closing && is_void_tag(tag.name) && !value.empty() &&
                    value.back() == '/') {
                    value.pop_back(); // trailing self-closing slash, not part of the value
                }
            }
        }
        if (tag.attrs.find(attr_name) == tag.attrs.end()) {
            tag.attrs[attr_name] = decode_entities(value);
        }
    }
    return std::pair<HtmlTag, std::size_t>{std::move(tag), j < n ? j + 1 : n};
}

class HtmlParser {
public:
    PanelDocument parse(const std::string& html) {
        std::size_t pos = 0;
        while (pos < html.size()) {
            const std::size_t lt = html.find('<', pos);
            if (lt == std::string::npos) {
                emit_text(html.substr(pos));
                break;
            }
            if (lt > pos) {
                emit_text(html.substr(pos, lt - pos));
            }
            auto parsed = parse_html_tag(html, lt);
            if (!parsed.has_value()) {
                emit_text("<");
                pos = lt + 1;
                continue;
            }
            HtmlTag tag = std::move(parsed->first);
            pos = parsed->second;
            if (tag.name.empty()) {
                continue; // comment / declaration / PI
            }
            handle_tag(tag, html, pos);
        }
        finish_block();
        return std::move(document_);
    }

private:
    enum class Mode { None, Paragraph, Heading, ListItem, Pre, Table };

    PanelDocument document_;
    Mode mode_ = Mode::None;
    int heading_level_ = 0;
    RunBuilder cur_; // paragraph / heading / current list item runs
    bool list_open_ = false;
    bool list_ordered_ = false;
    std::vector<std::vector<PanelRun>> list_items_;
    std::string pre_text_;
    // table state
    std::vector<std::vector<std::vector<PanelRun>>> table_rows_;
    std::vector<RunBuilder> row_cells_;
    bool cell_open_ = false;
    // inline style
    InlineStyle style_;
    struct StyleEntry {
        std::uint64_t seq = 0;
        InlineStyle saved;
    };
    // Per-tag stacks indexed by tag name: unmatched closes bail in O(1)
    // amortized instead of scanning the whole open-element history.
    std::map<std::string, std::vector<StyleEntry>> style_by_tag_;
    std::uint64_t style_seq_ = 0;
    // title capture
    bool in_title_ = false;
    std::string title_text_;

    void push_style(const std::string& tag, const InlineStyle& next) {
        style_by_tag_[tag].push_back(StyleEntry{++style_seq_, style_});
        style_ = next;
    }

    void pop_style(const std::string& tag) {
        auto it = style_by_tag_.find(tag);
        if (it == style_by_tag_.end() || it->second.empty()) {
            return; // unmatched close: O(1) bail
        }
        const StyleEntry entry = it->second.back();
        it->second.pop_back();
        style_ = entry.saved;
        // Elements opened after the closed one are implicitly closed too:
        // drop every entry at or after its sequence number (amortized O(1)
        // per entry; distinct inline tag names are few).
        for (auto& [name, entries] : style_by_tag_) {
            (void)name;
            while (!entries.empty() && entries.back().seq >= entry.seq) {
                entries.pop_back();
            }
        }
    }

    void emit_text(const std::string& raw) {
        const std::string text = decode_entities(raw);
        if (in_title_) {
            title_text_ += text;
            return;
        }
        if (mode_ == Mode::Pre) {
            pre_text_ += text;
            return;
        }
        if (mode_ == Mode::Table) {
            if (!cell_open_) {
                row_cells_.emplace_back();
                cell_open_ = true;
            }
            row_cells_.back().append_collapsed(text, style_);
            return;
        }
        if (mode_ == Mode::None) {
            mode_ = Mode::Paragraph;
        }
        cur_.append_collapsed(text, style_);
    }

    void finish_list_item() {
        cur_.trim_edges();
        if (!cur_.empty()) {
            list_items_.push_back(cur_.runs);
        }
        cur_.reset();
    }

    void finish_block() {
        switch (mode_) {
        case Mode::Paragraph:
        case Mode::Heading: {
            cur_.trim_edges();
            if (!cur_.empty()) {
                PanelBlock block;
                block.kind = mode_ == Mode::Heading ? PanelBlockKind::Heading : PanelBlockKind::Paragraph;
                block.level = heading_level_;
                block.runs = cur_.runs;
                document_.blocks.push_back(std::move(block));
            }
            break;
        }
        case Mode::ListItem: {
            finish_list_item();
            if (!list_items_.empty()) {
                PanelBlock block;
                block.kind = PanelBlockKind::List;
                block.ordered = list_ordered_;
                block.items = std::move(list_items_);
                document_.blocks.push_back(std::move(block));
            }
            list_open_ = false;
            break;
        }
        case Mode::Pre: {
            std::string text = pre_text_;
            while (!text.empty() &&
                   (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
                text.pop_back();
            }
            if (!trim_copy(text).empty()) {
                PanelBlock block;
                block.kind = PanelBlockKind::CodeBlock;
                block.code = std::move(text);
                document_.blocks.push_back(std::move(block));
            }
            pre_text_.clear();
            break;
        }
        case Mode::Table: {
            finish_row();
            if (!table_rows_.empty()) {
                PanelBlock block;
                block.kind = PanelBlockKind::Table;
                block.rows = std::move(table_rows_);
                document_.blocks.push_back(std::move(block));
            }
            break;
        }
        case Mode::None:
            break;
        }
        mode_ = Mode::None;
        heading_level_ = 0;
        cur_.reset();
        list_open_ = false;
        list_ordered_ = false;
        list_items_.clear();
        row_cells_.clear();
        cell_open_ = false;
    }

    void finish_cell() {
        if (cell_open_ && !row_cells_.empty()) {
            row_cells_.back().trim_edges();
        }
        cell_open_ = false;
    }

    void finish_row() {
        finish_cell();
        if (!row_cells_.empty()) {
            std::vector<std::vector<PanelRun>> row;
            row.reserve(row_cells_.size());
            for (auto& cell : row_cells_) {
                row.push_back(std::move(cell.runs));
            }
            // A row of one empty cell from stray text is still a row; keep it
            // only if any cell has content or the row came from real cells.
            bool any = false;
            for (const auto& cell_runs : row) {
                if (!cell_runs.empty()) {
                    any = true;
                    break;
                }
            }
            if (any) {
                table_rows_.push_back(std::move(row));
            }
            row_cells_.clear();
        }
    }

    void start_block(Mode mode) {
        finish_block();
        mode_ = mode;
        cur_.reset();
    }

    // Skip a stripped element's contents (same-name nesting aware).
    void skip_element(const std::string& name, const std::string& html, std::size_t& pos) {
        int depth = 1;
        while (pos < html.size() && depth > 0) {
            const std::size_t lt = html.find('<', pos);
            if (lt == std::string::npos) {
                pos = html.size();
                return;
            }
            auto parsed = parse_html_tag(html, lt);
            if (!parsed.has_value()) {
                pos = lt + 1;
                continue;
            }
            const HtmlTag& inner = parsed->first;
            pos = parsed->second;
            if (inner.name == name) {
                if (inner.closing) {
                    --depth;
                } else if (!inner.self_closing && !is_void_tag(inner.name)) {
                    ++depth;
                }
            }
        }
    }

    void handle_img(const HtmlTag& tag) {
        const auto alt_it = tag.attrs.find("alt");
        const std::string alt = alt_it != tag.attrs.end() ? alt_it->second : "";
        const auto src_it = tag.attrs.find("src");
        std::optional<PanelImage> image;
        if (src_it != tag.attrs.end()) {
            image = classify_image_src(src_it->second, alt);
        }
        if (mode_ == Mode::Pre) {
            if (!alt.empty()) {
                pre_text_ += alt;
            }
            return;
        }
        if (mode_ == Mode::Table) {
            // Images inside tables degrade to alt text (v1).
            if (!alt.empty()) {
                emit_text(alt);
            }
            return;
        }
        finish_block();
        if (image.has_value()) {
            PanelBlock block;
            block.kind = PanelBlockKind::Image;
            block.image = std::move(*image);
            document_.blocks.push_back(std::move(block));
        } else if (!trim_copy(alt).empty()) {
            PanelBlock block;
            block.kind = PanelBlockKind::Paragraph;
            PanelRun run;
            run.text = alt;
            block.runs.push_back(std::move(run));
            document_.blocks.push_back(std::move(block));
        }
    }

    void handle_tag(const HtmlTag& tag, const std::string& html, std::size_t& pos) {
        const std::string& name = tag.name;

        if (name == "title") {
            if (!tag.closing && !tag.self_closing) {
                in_title_ = true;
                title_text_.clear();
            } else if (tag.closing && in_title_) {
                in_title_ = false;
                if (document_.title.empty()) {
                    document_.title = trim_copy(title_text_);
                }
            }
            return;
        }

        if (mode_ == Mode::Pre && name != "pre") {
            if (!tag.closing && name == "br") {
                pre_text_ += '\n';
            }
            return; // all other tags inside <pre> are ignored markup
        }

        if (is_strip_tag(name)) {
            if (!tag.closing && !tag.self_closing && !is_void_tag(name)) {
                skip_element(name, html, pos);
            }
            return;
        }

        if (!tag.closing) {
            // Block-level starts.
            if (name == "p") {
                start_block(Mode::Paragraph);
                return;
            }
            if (name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6') {
                start_block(Mode::Heading);
                heading_level_ = name[1] - '0';
                return;
            }
            if (name == "ul" || name == "ol") {
                start_block(Mode::ListItem);
                list_open_ = true;
                list_ordered_ = name == "ol";
                return;
            }
            if (name == "li") {
                if (mode_ != Mode::ListItem) {
                    start_block(Mode::ListItem);
                    list_open_ = true;
                    list_ordered_ = false;
                } else {
                    finish_list_item();
                }
                return;
            }
            if (name == "pre") {
                start_block(Mode::Pre);
                pre_text_.clear();
                return;
            }
            if (name == "table") {
                start_block(Mode::Table);
                table_rows_.clear();
                row_cells_.clear();
                cell_open_ = false;
                return;
            }
            if (name == "tr") {
                if (mode_ == Mode::Table) {
                    finish_row();
                }
                return;
            }
            if (name == "td" || name == "th") {
                if (mode_ == Mode::Table) {
                    finish_cell();
                    row_cells_.emplace_back();
                    cell_open_ = true;
                }
                return;
            }
            if (name == "hr") {
                finish_block();
                PanelBlock block;
                block.kind = PanelBlockKind::HorizontalRule;
                document_.blocks.push_back(std::move(block));
                return;
            }
            if (name == "br") {
                if (mode_ == Mode::Table) {
                    emit_text("\n");
                    if (cell_open_ && !row_cells_.empty()) {
                        row_cells_.back().append_newline(style_);
                    }
                } else if (mode_ == Mode::None) {
                    mode_ = Mode::Paragraph;
                    cur_.append_newline(style_);
                } else {
                    cur_.append_newline(style_);
                }
                return;
            }
            if (name == "img") {
                handle_img(tag);
                return;
            }
            if (name == "div" || name == "section" || name == "article" || name == "main" ||
                name == "header" || name == "footer" || name == "blockquote" || name == "figure" ||
                name == "figcaption" || name == "address" || name == "fieldset" || name == "details" ||
                name == "summary" || name == "dt" || name == "dd" || name == "dl") {
                finish_block();
                return;
            }
            // Inline starts.
            if (name == "b" || name == "strong") {
                InlineStyle next = style_;
                next.bold = true;
                push_style(name, next);
                return;
            }
            if (name == "i" || name == "em") {
                InlineStyle next = style_;
                next.italic = true;
                push_style(name, next);
                return;
            }
            if (name == "code") {
                InlineStyle next = style_;
                next.code = true;
                push_style(name, next);
                return;
            }
            if (name == "u") {
                InlineStyle next = style_;
                next.underline = true;
                push_style(name, next);
                return;
            }
            if (name == "a") {
                InlineStyle next = style_;
                next.link.clear();
                const auto href = tag.attrs.find("href");
                if (href != tag.attrs.end() && valid_link_url(href->second)) {
                    next.link = href->second;
                }
                push_style(name, next);
                return;
            }
            return; // unknown/transparent inline tag: contents flow as text
        }

        // Closing tags.
        if (name == "p" || (name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6')) {
            finish_block();
            return;
        }
        if (name == "ul" || name == "ol") {
            if (mode_ == Mode::ListItem && list_open_) {
                finish_block();
            }
            return;
        }
        if (name == "li") {
            if (mode_ == Mode::ListItem) {
                finish_list_item();
            }
            return;
        }
        if (name == "pre") {
            if (mode_ == Mode::Pre) {
                finish_block();
            }
            return;
        }
        if (name == "table") {
            if (mode_ == Mode::Table) {
                finish_block();
            }
            return;
        }
        if (name == "tr") {
            if (mode_ == Mode::Table) {
                finish_row();
            }
            return;
        }
        if (name == "td" || name == "th") {
            if (mode_ == Mode::Table) {
                finish_cell();
            }
            return;
        }
        if (name == "div" || name == "section" || name == "article" || name == "main" ||
            name == "header" || name == "footer" || name == "blockquote" || name == "figure" ||
            name == "figcaption" || name == "address" || name == "fieldset" || name == "details" ||
            name == "summary" || name == "dt" || name == "dd" || name == "dl") {
            finish_block();
            return;
        }
        pop_style(name);
    }
};

// ---------------------------------------------------------------- markdown subset

void parse_md_inline_into(const std::string& s, const InlineStyle& base, RunBuilder& out, int depth);

void parse_md_inline_range(const std::string& s, std::size_t begin, std::size_t end,
                           const InlineStyle& base, RunBuilder& out, int depth) {
    if (depth > 8) {
        out.append_collapsed(s.substr(begin, end - begin), base);
        return;
    }
    std::size_t i = begin;
    std::string literal;
    // Memoized "no closer remains in [i, end)" flags: a failed find proves
    // every later find of the same marker fails too, so unterminated-marker
    // scans stay O(n) instead of O(n^2).
    bool dead_strong_star = false;
    bool dead_strong_under = false;
    bool dead_em_star = false;
    bool dead_em_under = false;
    bool dead_code = false;
    bool dead_bracket = false;
    bool dead_paren = false;
    std::optional<std::size_t> failed_label_pos; // ']' that already failed the '(' check
    std::optional<std::size_t> cached_bracket;   // next ']' position (proved nearest)
    const auto find_before = [&](char ch, std::size_t from) -> std::size_t {
        const std::size_t pos = s.find(ch, from);
        return (pos != std::string::npos && pos < end) ? pos : std::string::npos;
    };
    const auto find_bracket_from = [&](std::size_t from) -> std::size_t {
        if (cached_bracket.has_value() && from <= *cached_bracket) {
            return *cached_bracket;
        }
        const std::size_t pos = find_before(']', from);
        if (pos != std::string::npos) {
            cached_bracket = pos;
        }
        return pos;
    };
    const auto flush_literal = [&]() {
        if (!literal.empty()) {
            out.append(literal, base);
            literal.clear();
        }
    };
    while (i < end) {
        const char c = s[i];
        // Escaped literal.
        if (c == '\\' && i + 1 < end) {
            literal += s[i + 1];
            i += 2;
            continue;
        }
        // Strong: **x** / __x__
        if ((c == '*' || c == '_') && i + 1 < end && s[i + 1] == c) {
            bool& dead = c == '*' ? dead_strong_star : dead_strong_under;
            if (!dead) {
                const std::string marker(2, c);
                const std::size_t close = s.find(marker, i + 2);
                if (close == std::string::npos || close + 2 > end) {
                    dead = true;
                } else if (close > i + 2) {
                    flush_literal();
                    InlineStyle next = base;
                    next.bold = true;
                    parse_md_inline_range(s, i + 2, close, next, out, depth + 1);
                    i = close + 2;
                    continue;
                }
            }
        }
        // Emphasis: *x* / _x_
        if (c == '*' || c == '_') {
            bool& dead = c == '*' ? dead_em_star : dead_em_under;
            if (!dead) {
                const std::size_t close = find_before(c, i + 1);
                if (close == std::string::npos) {
                    dead = true;
                } else if (close < end && close > i + 1 && s[i + 1] != ' ' && s[close - 1] != ' ') {
                    flush_literal();
                    InlineStyle next = base;
                    next.italic = true;
                    parse_md_inline_range(s, i + 1, close, next, out, depth + 1);
                    i = close + 1;
                    continue;
                }
            }
        }
        // Code span: `x`
        if (c == '`' && !dead_code) {
            const std::size_t close = find_before('`', i + 1);
            if (close == std::string::npos) {
                dead_code = true;
            } else if (close < end) {
                flush_literal();
                InlineStyle next = base;
                next.code = true;
                out.append(s.substr(i + 1, close - i - 1), next);
                i = close + 1;
                continue;
            }
        }
        // Image (inline): only alt text surfaces here; block extraction
        // happens before inline parsing at paragraph level.
        if (c == '!' && i + 1 < end && s[i + 1] == '[' && !dead_bracket) {
            const std::size_t label_end = find_bracket_from(i + 2);
            if (label_end == std::string::npos) {
                dead_bracket = true;
            } else if (failed_label_pos.has_value() && *failed_label_pos == label_end) {
                // Known-dead label: fall through as literal text.
            } else if (label_end + 1 < end && s[label_end + 1] == '(') {
                if (!dead_paren) {
                    const std::size_t url_end = find_before(')', label_end + 2);
                    if (url_end == std::string::npos) {
                        dead_paren = true;
                    } else {
                        literal += s.substr(i + 2, label_end - i - 2);
                        i = url_end + 1;
                        continue;
                    }
                }
            } else {
                failed_label_pos = label_end;
            }
        }
        // Link: [text](url)
        if (c == '[' && !dead_bracket) {
            const std::size_t label_end = find_bracket_from(i + 1);
            if (label_end == std::string::npos) {
                dead_bracket = true;
            } else if (failed_label_pos.has_value() && *failed_label_pos == label_end) {
                // Known-dead label: fall through as literal text.
            } else if (label_end + 1 < end && s[label_end + 1] == '(') {
                if (!dead_paren) {
                    const std::size_t url_end = find_before(')', label_end + 2);
                    if (url_end == std::string::npos) {
                        dead_paren = true;
                    } else {
                        const std::string url = trim_copy(
                            s.substr(label_end + 2, url_end - label_end - 2));
                        flush_literal();
                        InlineStyle next = base;
                        if (valid_link_url(url)) {
                            next.link = url;
                        }
                        parse_md_inline_range(s, i + 1, label_end, next, out, depth + 1);
                        i = url_end + 1;
                        continue;
                    }
                }
            } else {
                failed_label_pos = label_end;
            }
        }
        literal += c;
        ++i;
    }
    flush_literal();
}

void parse_md_inline_into(const std::string& s, const InlineStyle& base, RunBuilder& out, int depth) {
    parse_md_inline_range(s, 0, s.size(), base, out, depth);
}

std::vector<PanelRun> md_runs(const std::string& text) {
    RunBuilder builder;
    parse_md_inline_into(trim_copy(text), InlineStyle{}, builder, 0);
    builder.trim_edges();
    return builder.runs;
}

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::size_t begin = 0;
    while (begin <= text.size()) {
        const std::size_t nl = text.find('\n', begin);
        std::string line = nl == std::string::npos ? text.substr(begin) : text.substr(begin, nl - begin);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(std::move(line));
        if (nl == std::string::npos) {
            break;
        }
        begin = nl + 1;
    }
    return lines;
}

std::string lstrip_copy(const std::string& s) {
    std::size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) {
        ++i;
    }
    return s.substr(i);
}

std::vector<std::string> split_table_row(const std::string& trimmed_line) {
    std::string line = trim_copy(trimmed_line);
    if (!line.empty() && line.front() == '|') {
        line.erase(line.begin());
    }
    if (!line.empty() && line.back() == '|') {
        line.pop_back();
    }
    std::vector<std::string> cells;
    std::size_t begin = 0;
    while (true) {
        const std::size_t pipe = line.find('|', begin);
        if (pipe == std::string::npos) {
            cells.push_back(trim_copy(line.substr(begin)));
            break;
        }
        cells.push_back(trim_copy(line.substr(begin, pipe - begin)));
        begin = pipe + 1;
    }
    return cells;
}

bool is_table_separator(const std::string& trimmed_line) {
    if (trimmed_line.find('|') == std::string::npos) {
        return false;
    }
    for (const std::string& cell : split_table_row(trimmed_line)) {
        if (cell.empty()) {
            return false;
        }
        bool any_dash = false;
        for (char c : cell) {
            if (c == '-') {
                any_dash = true;
            } else if (c != ':' && c != ' ') {
                return false;
            }
        }
        if (!any_dash) {
            return false;
        }
    }
    return true;
}

bool is_horizontal_rule(const std::string& trimmed_line) {
    if (trimmed_line.size() < 3) {
        return false;
    }
    const char c = trimmed_line[0];
    if (c != '-' && c != '*' && c != '_') {
        return false;
    }
    int count = 0;
    for (char ch : trimmed_line) {
        if (ch == c) {
            ++count;
        } else if (ch != ' ' && ch != '\t') {
            return false;
        }
    }
    return count >= 3;
}

// If the whole (trimmed) paragraph is exactly one image, classify it.
std::optional<PanelImage> md_whole_paragraph_image(const std::string& trimmed) {
    if (trimmed.size() < 4 || trimmed[0] != '!' || trimmed[1] != '[') {
        return std::nullopt;
    }
    const std::size_t label_end = trimmed.find(']');
    if (label_end == std::string::npos || label_end + 1 >= trimmed.size() || trimmed[label_end + 1] != '(') {
        return std::nullopt;
    }
    const std::size_t url_end = trimmed.find(')', label_end + 2);
    if (url_end == std::string::npos || url_end != trimmed.size() - 1) {
        return std::nullopt;
    }
    const std::string alt = trimmed.substr(2, label_end - 2);
    const std::string src = trim_copy(trimmed.substr(label_end + 2, url_end - label_end - 2));
    return classify_image_src(src, alt);
}

// Per-document image budget: at most 32 images and 8 MiB of decoded
// data-URI bytes; excess blocks degrade to their alt text. Path images
// are additionally deduped/capped at the render sink.
void enforce_image_budget(PanelDocument& document) {
    constexpr std::size_t kMaxImages = 32;
    constexpr std::size_t kMaxImageBytesTotal = 8 * 1024 * 1024;
    std::size_t count = 0;
    std::size_t bytes = 0;
    for (PanelBlock& block : document.blocks) {
        if (block.kind != PanelBlockKind::Image) {
            continue;
        }
        ++count;
        // Path images charge a nominal size against the aggregate budget
        // (their real size is only known at the read sink).
        constexpr std::size_t kPathImageNominalBytes = 512 * 1024;
        bytes += block.image.bytes.empty()
                     ? (block.image.path.empty() ? 0 : kPathImageNominalBytes)
                     : block.image.bytes.size();
        if (count > kMaxImages || bytes > kMaxImageBytesTotal) {
            PanelBlock degraded;
            degraded.kind = PanelBlockKind::Paragraph;
            if (!block.image.alt.empty()) {
                PanelRun run;
                run.text = block.image.alt;
                degraded.runs.push_back(std::move(run));
            }
            block = std::move(degraded);
        }
    }
}

} // namespace

PanelDocument parse_panel_html(const std::string& html) {
    HtmlParser parser;
    const std::string capped =
        html.size() > kMaxPanelInputBytes ? html.substr(0, kMaxPanelInputBytes) : html;
    PanelDocument document = parser.parse(capped);
    enforce_image_budget(document);
    return document;
}

std::optional<std::pair<unsigned int, unsigned int>> probe_panel_image_dimensions(
    const std::vector<std::uint8_t>& b) {
    using Dims = std::pair<unsigned int, unsigned int>;
    const auto be32 = [&b](std::size_t at) -> unsigned int {
        return (static_cast<unsigned int>(b[at]) << 24) | (static_cast<unsigned int>(b[at + 1]) << 16) |
               (static_cast<unsigned int>(b[at + 2]) << 8) | b[at + 3];
    };
    const auto le16 = [&b](std::size_t at) -> unsigned int {
        return static_cast<unsigned int>(b[at]) | (static_cast<unsigned int>(b[at + 1]) << 8);
    };
    const auto le32 = [&b](std::size_t at) -> unsigned int {
        return static_cast<unsigned int>(b[at]) | (static_cast<unsigned int>(b[at + 1]) << 8) |
               (static_cast<unsigned int>(b[at + 2]) << 16) |
               (static_cast<unsigned int>(b[at + 3]) << 24);
    };
    const auto png_dims_at = [&](std::size_t base) -> std::optional<Dims> {
        static constexpr std::uint8_t kSig[] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
        if (b.size() < base + 24 || std::memcmp(b.data() + base, kSig, sizeof(kSig)) != 0) {
            return std::nullopt;
        }
        return Dims{be32(base + 16), be32(base + 20)};
    };
    if (auto dims = png_dims_at(0)) {
        return dims;
    }
    if (b.size() >= 10 && b[0] == 'G' && b[1] == 'I' && b[2] == 'F' && b[3] == '8') {
        return Dims{le16(6), le16(8)};
    }
    if (b.size() >= 26 && b[0] == 'B' && b[1] == 'M') {
        unsigned int height = le32(22);
        if ((height & 0x80000000u) != 0) {
            height = 0u - height; // magnitude of a negative stored height (top-down)
        }
        return Dims{le32(18), height};
    }
    // ICO: pick the largest entry; embedded PNGs report their own dims.
    if (b.size() >= 6 && le16(2) == 1 && le16(4) >= 1 && le16(4) <= 16) {
        const unsigned int count = le16(4);
        std::optional<Dims> best;
        unsigned long long best_area = 0;
        for (unsigned int entry = 0; entry < count; ++entry) {
            const std::size_t at = 6 + static_cast<std::size_t>(entry) * 16;
            if (at + 16 > b.size()) {
                break;
            }
            Dims dims{0, 0};
            const unsigned int data_offset = le32(at + 12); // dwImageOffset (not dwBytesInRes at +8)
            const unsigned int data_size = le32(at + 8);
            if (data_offset > b.size() || data_size > b.size() - data_offset) {
                continue; // entry escapes the buffer: untrusted, skip
            }
            if (auto embedded = png_dims_at(data_offset)) {
                dims = *embedded;
            } else {
                dims = Dims{b[at] != 0 ? b[at] : 256u, b[at + 1] != 0 ? b[at + 1] : 256u};
            }
            const unsigned long long area =
                static_cast<unsigned long long>(dims.first) * dims.second;
            if (area > best_area) {
                best_area = area;
                best = dims;
            }
        }
        return best;
    }
    // WebP: VP8X canvas, VP8L packed, or VP8 lossy frame dims.
    if (b.size() >= 30 && b[8] == 'W' && b[9] == 'E' && b[10] == 'B' && b[11] == 'P' && b[12] == 'V' &&
        b[13] == 'P' && b[14] == '8') {
        if (b[15] == 'X') {
            const unsigned int width = (b[24] | (b[25] << 8) | (b[26] << 16)) + 1;
            const unsigned int height = (b[27] | (b[28] << 8) | (b[29] << 16)) + 1;
            return Dims{width, height};
        }
        if (b[15] == 'L' && b.size() >= 25) {
            const unsigned int bits = le32(21);
            return Dims{(bits & 0x3FFF) + 1, ((bits >> 14) & 0x3FFF) + 1};
        }
        if (b[15] == ' ' && b.size() >= 30) {
            // Lossy VP8: 3-byte frame tag, 9d 01 2a magic, then 14-bit dims.
            if (b[23] == 0x9D && b[24] == 0x01 && b[25] == 0x2A) {
                return Dims{le16(26) & 0x3FFF, le16(28) & 0x3FFF};
            }
        }
        return std::nullopt;
    }
    // JPEG: scan segments for a start-of-frame marker.
    if (b.size() >= 4 && b[0] == 0xFF && b[1] == 0xD8) {
        std::size_t p = 2;
        while (p + 4 <= b.size()) {
            if (b[p] != 0xFF) {
                ++p;
                continue;
            }
            while (p < b.size() && b[p] == 0xFF) {
                ++p;
            }
            if (p >= b.size()) {
                break;
            }
            const std::uint8_t marker = b[p++];
            if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
                continue; // TEM / RSTn: standalone markers carry no length field
            }
            if (marker == 0xD9 || marker == 0xDA) {
                break;
            }
            if (p + 2 > b.size()) {
                break;
            }
            const std::size_t seg_len = (static_cast<std::size_t>(b[p]) << 8) | b[p + 1];
            const bool is_sof = marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 &&
                                marker != 0xC8 && marker != 0xCC;
            if (is_sof && p + 7 <= b.size()) {
                const unsigned int height =
                    (static_cast<unsigned int>(b[p + 3]) << 8) | b[p + 4];
                const unsigned int width =
                    (static_cast<unsigned int>(b[p + 5]) << 8) | b[p + 6];
                return Dims{width, height};
            }
            if (seg_len < 2) {
                break;
            }
            p += seg_len;
        }
    }
    return std::nullopt;
}


bool panel_link_url_allowed(const std::string& url) {
    return valid_link_url(url);
}

PanelDocument parse_panel_markdown(const std::string& markdown) {
    PanelDocument document;
    const std::vector<std::string> lines =
        split_lines(markdown.size() > kMaxPanelInputBytes ? markdown.substr(0, kMaxPanelInputBytes)
                                                          : markdown);

    std::string paragraph;
    bool paragraph_open = false;
    bool list_open = false;
    bool list_ordered = false;
    std::vector<std::vector<PanelRun>> list_items;
    bool in_fence = false;
    std::string fence_text;

    const auto flush_paragraph = [&]() {
        if (!paragraph_open) {
            return;
        }
        paragraph_open = false;
        const std::string text = trim_copy(paragraph);
        paragraph.clear();
        if (text.empty()) {
            return;
        }
        if (auto image = md_whole_paragraph_image(text)) {
            PanelBlock block;
            block.kind = PanelBlockKind::Image;
            block.image = std::move(*image);
            document.blocks.push_back(std::move(block));
            return;
        }
        auto runs = md_runs(text);
        if (!runs.empty()) {
            PanelBlock block;
            block.kind = PanelBlockKind::Paragraph;
            block.runs = std::move(runs);
            document.blocks.push_back(std::move(block));
        }
    };

    const auto flush_list = [&]() {
        if (!list_open) {
            return;
        }
        list_open = false;
        if (!list_items.empty()) {
            PanelBlock block;
            block.kind = PanelBlockKind::List;
            block.ordered = list_ordered;
            block.items = std::move(list_items);
            list_items.clear();
            document.blocks.push_back(std::move(block));
        }
    };

    const auto flush_all = [&]() {
        flush_paragraph();
        flush_list();
    };

    for (std::size_t idx = 0; idx < lines.size(); ++idx) {
        const std::string& raw = lines[idx];
        const std::string lstripped = lstrip_copy(raw);
        const std::string trimmed = trim_copy(raw);

        if (in_fence) {
            if (starts_with_icase(lstripped, "```")) {
                in_fence = false;
                std::string text = fence_text;
                while (!text.empty() && text.back() == '\n') {
                    text.pop_back();
                }
                if (!text.empty()) {
                    PanelBlock block;
                    block.kind = PanelBlockKind::CodeBlock;
                    block.code = std::move(text);
                    document.blocks.push_back(std::move(block));
                }
                fence_text.clear();
            } else {
                fence_text += raw;
                fence_text += '\n';
            }
            continue;
        }

        if (starts_with_icase(lstripped, "```")) {
            flush_all();
            in_fence = true;
            fence_text.clear();
            continue;
        }

        if (trimmed.empty()) {
            flush_all();
            continue;
        }

        // ATX heading.
        {
            std::size_t hashes = 0;
            while (hashes < lstripped.size() && lstripped[hashes] == '#') {
                ++hashes;
            }
            if (hashes >= 1 && hashes <= 6 &&
                (hashes == lstripped.size() || lstripped[hashes] == ' ' || lstripped[hashes] == '\t')) {
                flush_all();
                PanelBlock block;
                block.kind = PanelBlockKind::Heading;
                block.level = static_cast<int>(hashes);
                block.runs = md_runs(lstripped.substr(std::min(hashes + 1, lstripped.size())));
                if (!block.runs.empty()) {
                    document.blocks.push_back(std::move(block));
                }
                continue;
            }
        }

        // Pipe table: header line + separator line.
        if (!trimmed.empty() && trimmed.front() == '|' && idx + 1 < lines.size() &&
            is_table_separator(trim_copy(lines[idx + 1]))) {
            flush_all();
            PanelBlock block;
            block.kind = PanelBlockKind::Table;
            const auto header = split_table_row(trimmed);
            std::vector<std::vector<PanelRun>> row;
            for (const std::string& cell : header) {
                row.push_back(md_runs(cell));
            }
            block.rows.push_back(std::move(row));
            idx += 2; // consume separator; idx now at first body row
            while (idx < lines.size()) {
                const std::string next = trim_copy(lines[idx]);
                if (next.empty() || next.front() != '|') {
                    break;
                }
                std::vector<std::vector<PanelRun>> body_row;
                for (const std::string& cell : split_table_row(next)) {
                    body_row.push_back(md_runs(cell));
                }
                block.rows.push_back(std::move(body_row));
                ++idx;
            }
            --idx; // outer ++idx lands on the first unconsumed line
            document.blocks.push_back(std::move(block));
            continue;
        }

        // Horizontal rule (only between blocks; inside a paragraph the line
        // is continuation text — setext headings are out of subset).
        if (!paragraph_open && is_horizontal_rule(trimmed)) {
            flush_all();
            PanelBlock block;
            block.kind = PanelBlockKind::HorizontalRule;
            document.blocks.push_back(std::move(block));
            continue;
        }

        // Lists.
        {
            bool unordered = false;
            bool ordered = false;
            std::string item_text;
            if ((lstripped.rfind("- ", 0) == 0 || lstripped.rfind("* ", 0) == 0 ||
                 lstripped.rfind("+ ", 0) == 0)) {
                unordered = true;
                item_text = lstripped.substr(2);
            } else {
                std::size_t digits = 0;
                while (digits < lstripped.size() &&
                       std::isdigit(static_cast<unsigned char>(lstripped[digits])) != 0) {
                    ++digits;
                }
                if (digits > 0 && digits + 1 < lstripped.size() && lstripped[digits] == '.' &&
                    lstripped[digits + 1] == ' ') {
                    ordered = true;
                    item_text = lstripped.substr(digits + 2);
                }
            }
            if (unordered || ordered) {
                flush_paragraph();
                if (list_open && list_ordered != ordered) {
                    flush_list();
                }
                list_open = true;
                list_ordered = ordered;
                auto runs = md_runs(item_text);
                list_items.push_back(std::move(runs));
                continue;
            }
        }

        // Blockquote: degrade to paragraph text with the marker stripped.
        std::string para_line = trimmed;
        if (para_line.rfind("> ", 0) == 0) {
            para_line = trim_copy(para_line.substr(2));
        } else if (para_line == ">") {
            flush_all();
            continue;
        }

        flush_list();
        if (paragraph_open) {
            paragraph += ' ';
        }
        paragraph += para_line;
        paragraph_open = true;
    }

    if (in_fence && !trim_copy(fence_text).empty()) {
        std::string text = fence_text;
        while (!text.empty() && text.back() == '\n') {
            text.pop_back();
        }
        PanelBlock block;
        block.kind = PanelBlockKind::CodeBlock;
        block.code = std::move(text);
        document.blocks.push_back(std::move(block));
    }
    flush_all();
    enforce_image_budget(document);
    return document;
}

} // namespace realmheart::services::companion
