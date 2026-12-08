#pragma once

#include <string>
#include <vector>

namespace realmheart::services::companion {

// Capture privacy gate (Architecture §6.2, normative decision tree).
// Pure logic: the OCR/screencopy machinery feeds secret booleans in,
// the gate decides what may leave the machine. Fail-closed by design:
// any detector inconsistency denies rather than guesses.

enum class CaptureInitiator {
    User,  // manual point-at: denial surfaces a user notice + explicit override button
    Agent, // agent-requested capture: any secret hit is an outright denial
};

enum class CaptureVerdict {
    SendBoth,
    SendCropOnly,
    Deny,
};

struct CaptureGateInputs {
    bool full_has_secret = false;
    bool crop_has_secret = false;
    bool blocked_context = false;
    CaptureInitiator initiator = CaptureInitiator::User;
};

struct CaptureGateDecision {
    CaptureVerdict verdict = CaptureVerdict::Deny;
    bool send_full = false;
    bool send_crop = false;
    bool needs_user_notice = false;
    // Explicit user override (widget "Send anyway") is offered only for
    // user-initiated secret denials — never blocked contexts, never Agent.
    bool override_eligible = false;
    std::string reason;
};

CaptureGateDecision decide_capture_gate(const CaptureGateInputs& inputs);

// Secret-pattern scan over OCR-joined text. Returns the category names
// that hit (empty = clean). Scans both the raw text and a
// whitespace-squashed variant so OCR-split tokens still match.
std::vector<std::string> capture_secret_categories(const std::string& text);
bool capture_text_has_secret(const std::string& text);

// Blocked-context heuristic (payment/PIN/password surfaces): case-insensitive
// substring match over window title + class against the deny list.
bool capture_context_is_blocked(const std::string& window_title, const std::string& window_class);

} // namespace realmheart::services::companion
