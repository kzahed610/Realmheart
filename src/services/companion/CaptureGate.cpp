#include "services/companion/CaptureGate.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>

namespace realmheart::services::companion {
namespace {

std::string lower_ascii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

bool is_digit(char c) {
    return c >= '0' && c <= '9';
}

bool is_alnum(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) != 0;
}

// Luhn checksum over a digit string (12..19 digits; 12 only via Maestro windows).
bool luhn_valid(const std::string& digits) {
    if (digits.size() < 12 || digits.size() > 19) {
        return false;
    }
    int sum = 0;
    bool double_it = false;
    for (std::size_t i = digits.size(); i-- > 0;) {
        int d = digits[i] - '0';
        if (double_it) {
            d *= 2;
            if (d > 9) {
                d -= 9;
            }
        }
        sum += d;
        double_it = !double_it;
    }
    return sum % 10 == 0;
}

bool has_card_shape(const std::string& text) {
    // Boundary-anchored, group-aligned windows only: starts at the run
    // start or at a 4-digit group boundary that follows a separator, with
    // exact plausible lengths. (Unanchored sliding windows flag ~everything.)
    std::string run;
    std::vector<std::size_t> group_starts;
    bool seen_separator = false;
    const auto window_match = [&run, &group_starts]() {
        if (run.size() < 12) {
            return false;
        }
        const auto try_windows_at = [&](std::size_t start) {
            const auto iin_ok = [&](std::size_t len) {
                const std::string d = run.substr(start, len);
                const auto prefix2 = [&]() { return std::stoi(d.substr(0, 2)); };
                const auto maestro_iin = [&]() {
                    const int p4 = std::stoi(d.substr(0, 4));
                    if (p4 == 5018 || p4 == 5020 || p4 == 5038 || p4 == 5893 || p4 == 6304 ||
                        p4 == 6759 || p4 == 6761 || p4 == 6762 || p4 == 6763) {
                        return true;
                    }
                    return d.rfind("676770", 0) == 0 || d.rfind("676774", 0) == 0;
                };
                if (len == 12) {
                    return maestro_iin(); // 12-digit PANs exist only for Maestro
                }
                if (len == 13) {
                    return d[0] == '4' || maestro_iin();
                }
                if (len == 14) {
                    const int p3 = std::stoi(d.substr(0, 3));
                    return d.rfind("36", 0) == 0 || d.rfind("38", 0) == 0 || d.rfind("39", 0) == 0 ||
                           (p3 >= 300 && p3 <= 305) || maestro_iin();
                }
                if (len == 15) {
                    return d.rfind("34", 0) == 0 || d.rfind("37", 0) == 0 || maestro_iin();
                }
                if (len == 17 || len == 18) {
                    // Schemes with 17/18-digit PANs only (JCB, Diners,
                    // Discover, Maestro, UnionPay) — no Visa/MC blankets.
                    const int p2 = prefix2();
                    const int p4 = std::stoi(d.substr(0, 4));
                    if (p4 >= 3528 && p4 <= 3589) {
                        return true; // JCB
                    }
                    if (p4 == 3095 || p2 == 36 || p2 == 38 || p2 == 39 || p2 == 62 ||
                        p4 == 6011 || p2 == 65 || (p4 >= 6440 && p4 <= 6499)) {
                        return true; // Diners / Discover GN / UnionPay
                    }
                    if (maestro_iin()) {
                        return true;
                    }
                    const int p3 = std::stoi(d.substr(0, 3));
                    return p3 >= 300 && p3 <= 305;
                }
                if (len == 16) {
                    if (d[0] == '4' || d[0] == '6') {
                        return true;
                    }
                    const int p2 = prefix2();
                    if (p2 >= 51 && p2 <= 55) {
                        return true;
                    }
                    const int p4 = std::stoi(d.substr(0, 4));
                    if (p4 >= 2221 && p4 <= 2720) {
                        return true;
                    }
                    if (p4 >= 3528 && p4 <= 3589) {
                        return true; // JCB
                    }
                    if (p4 == 3095 || p2 == 36 || p2 == 38 || p2 == 39) {
                        return true; // Diners Club / Discover Global Network
                    }
                    if (p4 == 5018 || p4 == 5020 || p4 == 5038 || p4 == 5893 || p4 == 6304 ||
                        p4 == 6759 || p4 == 6761 || p4 == 6762 || p4 == 6763) {
                        return true; // Maestro
                    }
                    const int p3 = std::stoi(d.substr(0, 3));
                    return p3 >= 300 && p3 <= 305;
                }
                if (len == 19) {
                    if (d[0] == '4') {
                        return true; // Visa 19-digit
                    }
                    const int p2 = prefix2();
                    const int p4 = std::stoi(d.substr(0, 4));
                    if (p4 >= 3528 && p4 <= 3589) {
                        return true; // JCB 19-digit
                    }
                    if (p4 == 3095 || p2 == 36 || p2 == 38 || p2 == 39 || p2 == 62 ||
                        p4 == 6011 || p2 == 65 || (p4 >= 6440 && p4 <= 6499)) {
                        return true; // Diners / Discover / UnionPay
                    }
                    if (maestro_iin()) {
                        return true; // Maestro 19-digit (5018/5020/5038/5893/63xx/6759/676x)
                    }
                    const int p3 = std::stoi(d.substr(0, 3));
                    return p3 >= 300 && p3 <= 305;
                }
                return false;
            };
            for (std::size_t len : {12u, 13u, 14u, 15u, 16u, 17u, 18u, 19u}) {
                if (start + len <= run.size() && iin_ok(len) &&
                    luhn_valid(run.substr(start, len))) {
                    return true;
                }
            }
            return false;
        };
        if (try_windows_at(0)) {
            return true;
        }
        for (std::size_t at : group_starts) {
            if (try_windows_at(at)) {
                return true;
            }
        }
        return false;
    };
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (is_digit(c)) {
            run += c;
            continue;
        }
        if ((c == ' ' || c == '-' || c == '.') && !run.empty() && i + 1 < text.size() &&
            is_digit(text[i + 1])) {
            if (!seen_separator) {
                seen_separator = true;
            }
            if (run.size() % 4 == 0 && run.size() >= 4) {
                group_starts.push_back(run.size());
            }
            continue;
        }
        if (window_match()) {
            return true;
        }
        run.clear();
        group_starts.clear();
        seen_separator = false;
    }
    return window_match();
}

bool has_long_token(const std::string& text) {
    // High-entropy run: >=40 chars spanning >=3 classes, or a >=32-char
    // pure-hex run (2 classes but the classic API-key shape).
    std::size_t run_start = 0;
    const auto is_hex = [](char c) {
        return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    };
    // Any maximal hex subrun >=32 anywhere (key=<hex>, <hex>zz suffixes):
    // scan independently of token-run boundaries. Exact 32/40/64-char
    // boundary-delimited hex (MD5/SHA-1/SHA-256 shapes from ordinary code
    // OCR) is exempt; glued forms are not (privacy FN/FP tradeoff, known).
    std::size_t hex_run = 0;
    std::size_t hex_start = 0;
    const auto is_token_char = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '+' || c == '/' ||
               c == '=' || c == '_' || c == '-';
    };
    for (std::size_t i = 0; i <= text.size(); ++i) {
        const bool hex_char = i < text.size() && is_hex(text[i]);
        if (hex_char) {
            if (hex_run == 0) {
                hex_start = i;
            }
            ++hex_run;
            continue;
        }
        if (hex_run >= 32) {
            const bool boundary_before = hex_start == 0 || !is_token_char(text[hex_start - 1]);
            const bool boundary_after = i >= text.size() || !is_token_char(text[i]);
            const bool checksum_shape =
                boundary_before && boundary_after &&
                (hex_run == 32 || hex_run == 40 || hex_run == 64);
            if (!checksum_shape) {
                return true;
            }
        }
        hex_run = 0;
    }
    const auto classes_of = [](const std::string& run) {
        bool upper = false;
        bool lower = false;
        bool digit = false;
        for (char c : run) {
            if (c >= 'A' && c <= 'Z') {
                upper = true;
            } else if (c >= 'a' && c <= 'z') {
                lower = true;
            } else if (is_digit(c)) {
                digit = true;
            }
        }
        return (upper ? 1 : 0) + (lower ? 1 : 0) + (digit ? 1 : 0);
    };
    for (std::size_t i = 0; i <= text.size(); ++i) {
        const bool token_char =
            i < text.size() && (is_alnum(text[i]) || text[i] == '+' || text[i] == '/' ||
                                text[i] == '=' || text[i] == '_' || text[i] == '-');
        if (!token_char) {
            if (i - run_start >= 40 && classes_of(text.substr(run_start, i - run_start)) >= 3) {
                return true;
            }
            run_start = i + 1;
        }
    }
    return false;
}

std::string squash_whitespace(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (std::isspace(static_cast<unsigned char>(c)) == 0) {
            out += c;
        }
    }
    return out;
}

void scan_into(const std::string& text, std::set<std::string>& categories, bool full_detectors) {
    const std::string lower = lower_ascii(text);
    if (contains(lower, "-----begin") && contains(lower, "private key-----")) {
        categories.insert("private-key");
    }
    static constexpr const char* kPrefixes[] = {"nvapi-", "sk-proj-", "sk-ant-", "sk-", "ghp_",
                                                "github_pat_", "xoxb-", "xoxp-", "xoxa-", "xoxr-",
                                                "aiza", "akia"};
    for (const char* prefix : kPrefixes) {
        if (contains(lower, prefix)) {
            categories.insert("known-token-prefix");
            break;
        }
    }
    // AKIA-style access key id shape (16 upper/digit after AKIA).
    for (std::size_t at = lower.find("akia"); at != std::string::npos;
         at = lower.find("akia", at + 1)) {
        bool shape = at + 20 <= text.size();
        for (std::size_t k = at + 4; shape && k < at + 20; ++k) {
            const char c = text[k];
            if (!((c >= 'A' && c <= 'Z') || is_digit(c))) {
                shape = false;
            }
        }
        if (shape) {
            categories.insert("aws-access-key");
            break;
        }
    }
    // JWT shape: eyJ....eyJ........
    if (contains(text, "eyJ")) {
        std::size_t first = text.find("eyJ");
        std::size_t second = first == std::string::npos ? std::string::npos
                                                        : text.find("eyJ", first + 3);
        std::size_t dot = first == std::string::npos ? std::string::npos
                                                     : text.find('.', first + 3);
        if (second != std::string::npos && dot != std::string::npos && dot < second) {
            categories.insert("jwt");
        }
    }
    // password/secret assignment with a value.
    static constexpr const char* kAssignKeys[] = {"password", "passwd", "api_key", "apikey",
                                                  "api-key", "secret", "access_token", "auth_token"};
    for (const char* key : kAssignKeys) {
        std::size_t at = lower.find(key);
        while (at != std::string::npos) {
            std::size_t p = at + std::strlen(key);
            while (p < lower.size() && (lower[p] == ' ' || lower[p] == '\t')) {
                ++p;
            }
            if (p < lower.size() && (lower[p] == ':' || lower[p] == '=')) {
                ++p;
                while (p < lower.size() && (lower[p] == ' ' || lower[p] == '\t')) {
                    ++p;
                }
                std::size_t value_end = p;
                while (value_end < lower.size() &&
                       std::isspace(static_cast<unsigned char>(lower[value_end])) == 0) {
                    ++value_end;
                }
                if (value_end - p >= 4) {
                    categories.insert("credential-assignment");
                    break;
                }
            }
            at = lower.find(key, at + 1);
        }
    }
    if (full_detectors && has_card_shape(text)) {
        categories.insert("card-number");
    }
    if (full_detectors && has_long_token(text)) {
        categories.insert("long-token");
    }
}

} // namespace

CaptureGateDecision decide_capture_gate(const CaptureGateInputs& inputs) {
    CaptureGateDecision decision;
    if (inputs.blocked_context) {
        decision.verdict = CaptureVerdict::Deny;
        decision.needs_user_notice = inputs.initiator == CaptureInitiator::User;
        decision.override_eligible = false; // blocked contexts never send, override or not
        decision.reason = "blocked context (payment/sign-in surface): capture never sent";
        return decision;
    }
    const bool any_secret = inputs.full_has_secret || inputs.crop_has_secret;
    if (inputs.initiator == CaptureInitiator::Agent) {
        if (any_secret) {
            decision.verdict = CaptureVerdict::Deny;
            decision.needs_user_notice = false;
            decision.reason = "secret detected in agent-requested capture: denied";
            return decision;
        }
        decision.verdict = CaptureVerdict::SendBoth;
        decision.send_full = true;
        decision.send_crop = true;
        decision.reason = "clean (agent capture)";
        return decision;
    }
    // User-initiated: the §6.2 table. Denials carry needs_user_notice so
    // the widget can offer the explicit user override (never for Agent).
    if (!inputs.full_has_secret && !inputs.crop_has_secret) {
        decision.verdict = CaptureVerdict::SendBoth;
        decision.send_full = true;
        decision.send_crop = true;
        decision.reason = "clean";
    } else if (inputs.full_has_secret && !inputs.crop_has_secret) {
        decision.verdict = CaptureVerdict::SendCropOnly;
        decision.send_crop = true;
        decision.reason = "secret in full frame; crop only";
    } else {
        // clean/secret (inconsistent detector) or secret/secret: deny.
        decision.verdict = CaptureVerdict::Deny;
        decision.needs_user_notice = true;
        decision.override_eligible = true; // user-only override (§6.2 row)
        decision.reason = inputs.full_has_secret ? "secret detected in capture: denied"
                                                 : "secret in crop only (detector inconsistency): denied";
    }
    return decision;
}

std::vector<std::string> capture_secret_categories(const std::string& text) {
    std::set<std::string> categories;
    scan_into(text, categories, true);
    // Squashed variant only for token-joining patterns (prefixes,
    // assignments, JWT): card/long-token detectors run on raw text only,
    // where squashing merges prose into false-positive runs.
    scan_into(squash_whitespace(text), categories, false);
    return {categories.begin(), categories.end()};
}

bool capture_text_has_secret(const std::string& text) {
    return !capture_secret_categories(text).empty();
}

bool capture_context_is_blocked(const std::string& window_title, const std::string& window_class) {
    const std::string haystack = lower_ascii(window_title + "\n" + window_class);
    static constexpr const char* kBlocked[] = {"payment", "checkout", "billing", "bank",
                                                "1password", "bitwarden", "keepass", "password",
                                                "sign in", "sign-in", "log in", "log-in", "login",
                                                "passkey", "two-factor", "verification code", "wallet"};
    for (const char* needle : kBlocked) {
        if (contains(haystack, needle)) {
            return true;
        }
    }
    // Short tokens need non-alphanumeric boundaries ("pin" must not fire
    // inside "shipping", "cvv" inside a random id, "2fa" inside "a2fab").
    static constexpr const char* kBounded[] = {"pin", "2fa", "cvv"};
    for (const char* needle : kBounded) {
        const std::size_t len = std::strlen(needle);
        for (std::size_t at = haystack.find(needle); at != std::string::npos;
             at = haystack.find(needle, at + 1)) {
            const bool before_ok = at == 0 || !std::isalnum(static_cast<unsigned char>(haystack[at - 1]));
            const bool after_ok =
                at + len >= haystack.size() ||
                !std::isalnum(static_cast<unsigned char>(haystack[at + len]));
            if (before_ok && after_ok) {
                return true;
            }
        }
    }
    return false;
}

} // namespace realmheart::services::companion
