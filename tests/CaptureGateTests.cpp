#include "services/companion/CaptureGate.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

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

CaptureGateInputs inputs(bool full, bool crop, bool blocked, CaptureInitiator who) {
    return CaptureGateInputs{full, crop, blocked, who};
}

void test_decision_table_user() {
    auto d = decide_capture_gate(inputs(false, false, false, CaptureInitiator::User));
    require(d.verdict == CaptureVerdict::SendBoth && d.send_full && d.send_crop, "user clean/clean");
    d = decide_capture_gate(inputs(true, false, false, CaptureInitiator::User));
    require(d.verdict == CaptureVerdict::SendCropOnly && !d.send_full && d.send_crop &&
                !d.override_eligible,
            "user secret/clean sends crop only");
    d = decide_capture_gate(inputs(false, true, false, CaptureInitiator::User));
    require(d.verdict == CaptureVerdict::Deny && d.needs_user_notice && d.override_eligible,
            "user clean/secret denies with override");
    d = decide_capture_gate(inputs(true, true, false, CaptureInitiator::User));
    require(d.verdict == CaptureVerdict::Deny && d.needs_user_notice && d.override_eligible,
            "user secret/secret denies with override");
    d = decide_capture_gate(inputs(false, false, true, CaptureInitiator::User));
    require(d.verdict == CaptureVerdict::Deny && !d.send_full && !d.send_crop &&
                !d.override_eligible,
            "user blocked context denies WITHOUT override");
}

void test_decision_table_agent() {
    auto d = decide_capture_gate(inputs(false, false, false, CaptureInitiator::Agent));
    require(d.verdict == CaptureVerdict::SendBoth, "agent clean sends both");
    d = decide_capture_gate(inputs(true, false, false, CaptureInitiator::Agent));
    require(d.verdict == CaptureVerdict::Deny && !d.override_eligible && !d.needs_user_notice,
            "agent full-secret denies without override or notice");
    d = decide_capture_gate(inputs(false, true, false, CaptureInitiator::Agent));
    require(d.verdict == CaptureVerdict::Deny && !d.override_eligible,
            "agent crop-secret denies without override");
    d = decide_capture_gate(inputs(false, false, true, CaptureInitiator::Agent));
    require(d.verdict == CaptureVerdict::Deny && !d.override_eligible,
            "agent blocked context denies without override");
}

void test_secret_categories() {
    require(capture_text_has_secret("-----BEGIN RSA PRIVATE KEY-----"), "secret: private key header");
    require(capture_text_has_secret("key is nvapi-abcdef1234567890"), "secret: nvapi prefix");
    require(capture_text_has_secret("ghp_0123456789abcdefghij"), "secret: ghp_ prefix");
    require(capture_text_has_secret("AKIAIOSFODNN7EXAMPLE"), "secret: AKIA shape");
    require(capture_text_has_secret("password: hunter2value"), "secret: password assignment");
    require(capture_text_has_secret("api_key=Ab3dEf6hIjKlMnOpQrStUv"), "secret: api_key assignment");
    require(capture_text_has_secret("4111 1111 1111 1111"), "secret: luhn-valid card");
    require(capture_text_has_secret("4111.1111.1111.1111"), "secret: dotted card");
    require(capture_text_has_secret("4222222222222"), "secret: 13-digit Visa");
    require(capture_text_has_secret("3530111333300000"), "secret: JCB 16-digit");
    require(capture_text_has_secret("3000000000000004"), "secret: true Diners 16-digit");
    require(capture_text_has_secret("35280000000000007"), "secret: JCB 17-digit");
    require(capture_text_has_secret("352800000000000007"), "secret: JCB 18-digit");
    require(capture_text_has_secret("5018000000000009"), "secret: Maestro 16-digit");
    require(capture_text_has_secret("5018000000007"), "secret: Maestro 13-digit");
    require(capture_text_has_secret("50180000000009"), "secret: Maestro 14-digit");
    require(capture_text_has_secret("501800000000007"), "secret: Maestro 15-digit");
    require(!capture_text_has_secret("40000000000000006"), "clean: Visa-17 shape not a scheme");
    require(!capture_text_has_secret("55000000000000004"), "clean: Mastercard-17 shape not a scheme");
    require(capture_text_has_secret("60110000000000001"), "secret: Discover 17-digit");
    require(capture_text_has_secret("601100000000000004"), "secret: Discover 18-digit");
    require(capture_text_has_secret("65000000000000003"), "secret: Discover 65xx 17-digit");
    require(capture_text_has_secret("644000000000000005"), "secret: Discover 644x 18-digit");
    require(capture_text_has_secret("501800000009"), "secret: Maestro 12-digit");
    require(!capture_text_has_secret("5500000000000000004"), "clean: Mastercard-19 shape not a scheme");
    require(!capture_text_has_secret("6600000000000000001"), "clean: non-scheme 6-start 19-digit");
    require(capture_text_has_secret("3000000000000000007"), "secret: Diners 19-digit");
    require(capture_text_has_secret("3530111333300000001"), "secret: JCB 19-digit");
    require(capture_text_has_secret("3095000000000000"), "secret: Discover Global Network 16-digit");
    require(capture_text_has_secret("5500005555555559"), "secret: Mastercard 16-digit");
    require(!capture_text_has_secret("DA39A3EE5E6B4B0D3255BFEF95601890AFD80709"),
            "clean: uppercase SHA-1 boundary shape excluded");
    require(!capture_text_has_secret(
                "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"),
            "clean: SHA-256 boundary shape excluded");
    require(capture_text_has_secret(
                "9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08zz"),
            "secret: glued hex suffix still flags");
    require(!capture_text_has_secret("4111 1111 111"), "clean: too-short digit run");
    require(capture_text_has_secret("eyJhbGciOiJIUzI1NiJ9.eyJzdWIiOiIxIn0.signature"), "secret: jwt");
    require(capture_text_has_secret(
                "key=9f86d081884c7d659a2feaa0c55ad015a3bf4f1b2b0b822cd15d6c15b0f00a08"),
            "secret: glued hex token");
    require(!capture_text_has_secret("7877893287921742180"),
            "clean: 19-digit run with no anchored luhn window");
    require(!capture_text_has_secret("da39a3ee5e6b4b0d3255bfef95601890afd80709"),
            "clean: SHA-1 shaped hex excluded");
    require(!capture_text_has_secret(
                "token 9F86D081884C7D659A2FEAA0C55AD015A3BF4F1B2B0B822CD15D6C15B0F00A08"),
            "clean: boundary-delimited 64-hex reads as checksum shape (accepted tradeoff)");
    require(!capture_text_has_secret("4111 1111 1111 1112"),
            "clean: luhn-invalid card shape (anchored windows only)");
    // OCR-split token still caught via the squashed variant.
    require(capture_text_has_secret("nvapi - abcdef 1234567890"), "secret: space-split token");
    require(!capture_text_has_secret("order 4111 items shipped"), "clean: short digit run in prose");
    require(!capture_text_has_secret("The quick brown fox jumps over the lazy dog"),
            "clean: ordinary prose");
    require(!capture_text_has_secret("password is required to continue"), "clean: password prose");
    require(!capture_text_has_secret(""), "clean: empty");
    const auto cats = capture_secret_categories("token: abcdefghijklmnopqrstuvwxyz0123456789ABCD");
    require(!cats.empty(), "secret: categories reported");
}

void test_blocked_contexts() {
    require(capture_context_is_blocked("Checkout - Pay now", "firefox"), "blocked: checkout title");
    require(capture_context_is_blocked("1Password", "1Password"), "blocked: 1password");
    require(capture_context_is_blocked("", "bitwarden"), "blocked: class match");
    require(!capture_context_is_blocked("My Document - Writer", "libreoffice"),
            "clean: editor window");
    require(!capture_context_is_blocked("Thoughts - notes app", "notes"),
            "clean: notes window");
    require(capture_context_is_blocked("Bank of thoughts - notes", "notes"),
            "blocked list is substring-based: bank substring also blocks (accepted FP)");
}

} // namespace

int main() {
    test_decision_table_user();
    test_decision_table_agent();
    test_secret_categories();
    test_blocked_contexts();
    std::cout << "CaptureGate tests passed (" << g_checks << " checks)\n";
    return 0;
}
