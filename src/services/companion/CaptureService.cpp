#include "services/companion/CaptureService.hpp"

#include "screenshot/WaylandScreencopy.hpp"

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace realmheart::services::companion {
namespace {

using realmheart::screenshot::FrozenFrame;
using realmheart::screenshot::PixelRect;
using realmheart::screenshot::WaylandScreencopy;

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
    // The gateway only admits attachment files staged directly inside
    // the Hermes profile image cache (admit_attachments: parent dir
    // must equal get_image_cache_dir()) — PNGs anywhere else are
    // rejected invalid_params at submit. Stage there; the directory
    // is Hermes-owned, so never chmod it, and sweep only our own
    // capture-*.png files.
    const char* hermes_home = g_getenv("HERMES_HOME");
    const std::string dir = (hermes_home != nullptr && hermes_home[0] != '\0')
                                ? std::string(hermes_home) + "/cache/images"
                                : std::string(g_get_home_dir()) + "/.hermes/cache/images";
    // L-09: 0700 at CREATION time only (g_mkdir_with_parents never
    // chmods an existing dir — Hermes' cache keeps its own mode).
    // When Realmheart is the first to create the chain, staged PNG
    // names/contents stay private to the user instead of world-
    // traversable 0755.
    std::error_code ec;
    g_mkdir_with_parents(dir.c_str(), 0700);
    if (!std::filesystem::is_directory(dir, ec)) {
        return ""; // L-09: live empty check (was dead: always non-empty)
    }
    // Sweep stale captures (older than 24h) so PNGs do not accumulate.
    // In-flight/referenced files are far younger: the widget unlinks on
    // consume after bridge submit.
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
        // Always close: short-circuiting close on the error path
        // leaked the descriptor (HCW-019).
        const bool closed = ::close(fd) == 0;
        ok = ok && closed;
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

CaptureServiceOutcome run_capture(const CaptureServiceRequest& request) {
    CaptureServiceOutcome outcome;
    const auto fail = [&](const std::string& reason) {
        outcome.error = reason;
        return outcome;
    };

    const auto shot = WaylandScreencopy::capture_output(request.connector);
    if (!shot.ok) {
        return fail(shot.error.empty() ? "capture failed" : shot.error);
    }
    const FrozenFrame& frame = shot.frame;
    const PixelRect rect = request.fullscreen
                               ? PixelRect{0, 0, frame.width, frame.height}
                               : clamp_rect(request.crop, frame.width, frame.height);
    if (rect.width <= 0 || rect.height <= 0) {
        return fail("empty capture region");
    }

    const std::string dir = capture_dir();
    if (dir.empty()) {
        return fail("capture storage unavailable");
    }
    GdkPixbuf* pixbuf = pixbuf_from_frame(frame, rect);
    if (pixbuf == nullptr) {
        return fail("capture encode failed");
    }
    const std::string stamp = std::to_string(g_get_real_time());
    // L-09: random component — predictable epochµs names leaked
    // existence/timing metadata and let a local attacker pre-create
    // the candidate path to exhaust the O_EXCL retries (DoS).
    gchar* random_hex = g_strdup_printf("%08x", g_random_int());
    const std::string unique = stamp + "-" + random_hex;
    g_free(random_hex);
    const std::string suffix = request.fullscreen ? "-full" : "-crop";
    bool written = false;
    for (int attempt = 0; attempt < 4 && !written; ++attempt) {
        const std::string path = dir + "/capture-" + unique + suffix +
                                 (attempt == 0 ? "" : "-" + std::to_string(attempt)) + ".png";
        if (save_png(pixbuf, path)) {
            outcome.image_path = path;
            written = true;
        } else if (::access(path.c_str(), F_OK) != 0) {
            break; // real failure, not a stamp collision: do not retry
        }
    }
    g_object_unref(pixbuf);
    if (!written) {
        return fail("capture write failed");
    }
    outcome.ok = true;
    return outcome;
}

} // namespace realmheart::services::companion
