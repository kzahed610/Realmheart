#include "services/companion/CaptureService.hpp"

#include "screenshot/OcrEngine.hpp"
#include "screenshot/WaylandScreencopy.hpp"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace realmheart::services::companion {
namespace {

using realmheart::screenshot::FrozenFrame;
using realmheart::screenshot::OcrEngine;
using realmheart::screenshot::OcrResult;
using realmheart::screenshot::PixelRect;
using realmheart::screenshot::WaylandScreencopy;

std::string ocr_text_joined(const OcrResult& result) {
    std::string out;
    for (const auto& word : result.words) {
        if (!out.empty()) {
            out += ' ';
        }
        out += word.text;
    }
    return out;
}

// Copy a screencopy frame (or its sub-rectangle) into a GdkPixbuf.
GdkPixbuf* pixbuf_from_frame(const FrozenFrame& frame, const PixelRect& rect) {
    const int width = rect.width;
    const int height = rect.height;
    if (width <= 0 || height <= 0) {
        return nullptr;
    }
    GdkPixbuf* pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, TRUE, 8, width, height);
    if (pixbuf == nullptr) {
        return nullptr;
    }
    guint8* pixels = gdk_pixbuf_get_pixels(pixbuf);
    const int dst_stride = gdk_pixbuf_get_rowstride(pixbuf);
    const int copy_bytes = std::min(frame.stride, dst_stride);
    for (int row = 0; row < height; ++row) {
        const std::size_t src = static_cast<std::size_t>(rect.y + row) *
                                    static_cast<std::size_t>(frame.stride) +
                                static_cast<std::size_t>(rect.x) * 4;
        if (src + static_cast<std::size_t>(copy_bytes) > frame.rgba.size()) {
            g_object_unref(pixbuf);
            return nullptr;
        }
        std::memcpy(pixels + static_cast<std::size_t>(row) * dst_stride,
                    frame.rgba.data() + src, static_cast<std::size_t>(copy_bytes));
    }
    return pixbuf;
}

std::string capture_dir() {
    const std::string dir =
        std::string(g_get_user_cache_dir()) + "/realmheart/companion/captures";
    g_mkdir_with_parents(dir.c_str(), 0700);
    if (::chmod(dir.c_str(), 0700) != 0) {
        return ""; // fail closed: cannot tighten a pre-existing wider dir
    }
    // Sweep stale captures (older than 24h) so PNGs do not accumulate.
    // In-flight/referenced files are far younger: the widget unlinks on
    // consume after bridge submit, and pending overrides live minutes.
    std::error_code ec;
    const auto cutoff = std::filesystem::file_time_type::clock::now() - std::chrono::hours(24);
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (!name.starts_with("capture-") || !name.ends_with(".png")) {
            continue;
        }
        const auto written = entry.last_write_time(ec);
        if (!ec && written < cutoff) {
            std::filesystem::remove(entry.path(), ec);
        }
        ec.clear();
    }
    return dir;
}

bool save_png(GdkPixbuf* pixbuf, const std::string& path) {
    gchar* buffer = nullptr;
    gsize length = 0;
    GError* error = nullptr;
    if (gdk_pixbuf_save_to_buffer(pixbuf, &buffer, &length, "png", &error, nullptr) == FALSE) {
        if (error != nullptr) {
            g_error_free(error);
        }
        return false;
    }
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    bool ok = fd >= 0;
    if (ok) {
        std::size_t written = 0;
        while (written < length) {
            const ssize_t n =
                ::write(fd, buffer + written, length - written);
            if (n <= 0) {
                ok = false;
                break;
            }
            written += static_cast<std::size_t>(n);
        }
        ok = ok && ::close(fd) == 0;
        if (!ok) {
            ::unlink(path.c_str()); // never leave a truncated PNG behind
        }
    }
    g_free(buffer);
    return ok;
}

PixelRect clamp_rect(const PixelRect& rect, int frame_width, int frame_height) {
    PixelRect out = rect;
    out.x = std::clamp(out.x, 0, std::max(0, frame_width - 1));
    out.y = std::clamp(out.y, 0, std::max(0, frame_height - 1));
    out.width = std::clamp(out.width, 0, frame_width - out.x);
    out.height = std::clamp(out.height, 0, frame_height - out.y);
    return out;
}

} // namespace

CaptureServiceOutcome run_capture_gate(const CaptureServiceRequest& request) {
    CaptureServiceOutcome outcome;
    const auto deny = [&](const std::string& reason) {
        outcome.captured = false;
        outcome.decision = decide_capture_gate(CaptureGateInputs{true, true, false, request.initiator});
        outcome.decision.override_eligible = false; // infra denials never override-eligible
        outcome.decision.reason = reason;
        outcome.error = reason;
        return outcome;
    };

    const auto shot = WaylandScreencopy::capture_output(request.connector);
    if (!shot.ok) {
        return deny(shot.error.empty() ? "capture failed" : shot.error);
    }
    const FrozenFrame& frame = shot.frame;
    const PixelRect crop = clamp_rect(request.crop, frame.width, frame.height);
    if (crop.width <= 0 || crop.height <= 0) {
        return deny("empty capture region");
    }

    std::atomic_bool cancel{false};
    const PixelRect full_rect{0, 0, frame.width, frame.height};
    // Gate scans UNFILTERED words (min confidence 0): garbled low-confidence
    // tokens are exactly where secrets hide (Phase 0.3 decision).
    const OcrResult full_ocr = OcrEngine::recognize(frame, full_rect, &cancel, 0.0f);
    const OcrResult crop_ocr = OcrEngine::recognize(frame, crop, &cancel, 0.0f);
    // Typed no-text result, not a detector failure.
    const auto ocr_usable = [](const OcrResult& result) {
        return result.ok || result.no_text;
    };
    if (!ocr_usable(full_ocr) || !ocr_usable(crop_ocr)) {
        // Genuine OCR failure is a detector failure: fail closed through the tree.
        return deny("OCR failed");
    }
    outcome.captured = true;
    outcome.decision = decide_capture_gate(CaptureGateInputs{
        capture_text_has_secret(ocr_text_joined(full_ocr)),
        capture_text_has_secret(ocr_text_joined(crop_ocr)),
        request.blocked_context,
        request.initiator,
    });

    const std::string dir = capture_dir();
    if (dir.empty()) {
        return deny("capture storage unavailable");
    }
    const std::string stamp = std::to_string(g_get_real_time());
    // User-initiated denials may be explicitly overridden (§6.2): the crop
    // is written for the override decision; agent denials never write.
    const bool may_override = outcome.decision.override_eligible;
    bool write_failed = false;
    const auto append_png = [&](GdkPixbuf* pixbuf, const std::string& suffix) {
        if (pixbuf == nullptr) {
            write_failed = true;
            return;
        }
        for (int attempt = 0; attempt < 4; ++attempt) {
            const std::string path = dir + "/capture-" + stamp + suffix +
                                     (attempt == 0 ? "" : "-" + std::to_string(attempt)) + ".png";
            if (save_png(pixbuf, path)) {
                outcome.image_paths.push_back(path);
                return;
            }
            if (::access(path.c_str(), F_OK) != 0) {
                break; // real failure, not a stamp collision: do not retry
            }
        }
        write_failed = true;
    };
    if (outcome.decision.send_full) {
        GdkPixbuf* full = pixbuf_from_frame(frame, full_rect);
        append_png(full, "-full");
        if (full != nullptr) {
            g_object_unref(full);
        }
    }
    if (outcome.decision.send_crop || may_override) {
        GdkPixbuf* cropped = pixbuf_from_frame(frame, crop);
        const std::size_t before = outcome.image_paths.size();
        append_png(cropped, "-crop");
        if (cropped != nullptr) {
            g_object_unref(cropped);
        }
        if (may_override && outcome.image_paths.size() > before) {
            outcome.override_available = true;
            outcome.override_crop_path = outcome.image_paths.back();
            if (!outcome.decision.send_crop) {
                outcome.image_paths.pop_back(); // held for the override decision only
            }
        }
    }
    if (write_failed) {
        // Symmetric: any write failure voids the whole outcome (no silent
        // subset sends). Partial files are unlinked before returning.
        outcome.error = "capture write failed";
        for (const std::string& path : outcome.image_paths) {
            ::unlink(path.c_str());
        }
        if (!outcome.override_crop_path.empty()) {
            ::unlink(outcome.override_crop_path.c_str());
        }
        outcome.image_paths.clear();
        outcome.override_crop_path.clear();
        outcome.override_available = false;
        outcome.decision.override_eligible = false; // align with deny(): no dead override
        outcome.decision.verdict = CaptureVerdict::Deny;
        outcome.decision.send_full = false;
        outcome.decision.send_crop = false;
        outcome.captured = false;
    }
    return outcome;
}

} // namespace realmheart::services::companion
