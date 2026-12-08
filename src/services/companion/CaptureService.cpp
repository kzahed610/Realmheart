#include "services/companion/CaptureService.hpp"

#include "screenshot/OcrEngine.hpp"
#include "screenshot/WaylandScreencopy.hpp"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib.h>

#include <atomic>
#include <cstdio>
#include <cstring>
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
    FILE* file = std::fopen(path.c_str(), "wb");
    bool ok = file != nullptr;
    if (ok) {
        ok = std::fwrite(buffer, 1, length, file) == length;
        ok = std::fclose(file) == 0 && ok;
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
        outcome.decision = decide_capture_gate(CaptureGateInputs{true, true, false, request.initiator});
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
    const OcrResult full_ocr = OcrEngine::recognize(frame, full_rect, &cancel);
    const OcrResult crop_ocr = OcrEngine::recognize(frame, crop, &cancel);
    // OcrEngine reports "no selectable text" as failure; for the gate that
    // is a clean empty read, not a detector failure.
    const auto ocr_usable = [](const OcrResult& result) {
        return result.ok || result.error.find("did not recognize") != std::string::npos;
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
    const auto stamp = std::to_string(g_get_real_time());
    const auto append_png = [&](GdkPixbuf* pixbuf, const std::string& suffix) {
        if (pixbuf == nullptr) {
            return;
        }
        const std::string path = dir + "/capture-" + stamp + suffix + ".png";
        if (save_png(pixbuf, path)) {
            outcome.image_paths.push_back(path);
        }
    };
    if (outcome.decision.send_full) {
        GdkPixbuf* full = pixbuf_from_frame(frame, full_rect);
        append_png(full, "-full");
        if (full != nullptr) {
            g_object_unref(full);
        }
    }
    if (outcome.decision.send_crop) {
        GdkPixbuf* cropped = pixbuf_from_frame(frame, crop);
        append_png(cropped, "-crop");
        if (cropped != nullptr) {
            g_object_unref(cropped);
        }
    }
    return outcome;
}

} // namespace realmheart::services::companion
