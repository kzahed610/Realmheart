#include "ui/companion/CompanionPanel.hpp"

#include "ui/LayerSurface.hpp"
#include "ui/sidebar/VerticalRevealClip.hpp"
#include "ui/AssetResolver.hpp"
#include "ui/bar/widgets/ThemedSvgIcon.hpp"

#include "services/companion/VoiceSetup.hpp"

#include <gtk-layer-shell/gtk-layer-shell.h>

#include <gdk/gdk.h>
#include <gdk-pixbuf/gdk-pixbuf.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include <filesystem>
#include <thread>

#include <poll.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <cerrno>
#include <chrono>

namespace realmheart::ui::companion {
namespace {

using services::companion::PanelBlock;
using services::companion::PanelBlockKind;
using services::companion::PanelDocument;
using services::companion::PanelImage;
using services::companion::PanelChart;
using services::companion::PanelChartSeries;
using services::companion::PanelDiagram;
using services::companion::PanelEdge;
using services::companion::PanelNode;
using services::companion::PanelDiagramLayout;
using services::companion::panel_diagram_layers;
using services::companion::PanelRun;
using services::companion::panel_link_url_allowed;

// Panel <-> dot morph length. Short on purpose: the owner asked for
// "quick and nice" (12-16) then "better and more aesthetic" (12-18).
constexpr double kCollapseTransitionMs = 190.0;

double morph_clamp01(double v) { return std::clamp(v, 0.0, 1.0); }

double morph_lerp(double a, double b, double t) { return a + (b - a) * t; }

double morph_ease_in(double t) { return t * t * t; }

double morph_ease_out(double t) {
    const double u = 1.0 - t;
    return 1.0 - u * u * u;
}

void morph_round_rect(cairo_t* cr, double x, double y, double w, double h,
                      double r) {
    const double radius = std::min(r, std::min(w, h) / 2.0);
    constexpr double kPi = 3.14159265358979323846;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - radius, y + radius, radius, -kPi / 2.0, 0.0);
    cairo_arc(cr, x + w - radius, y + h - radius, radius, 0.0, kPi / 2.0);
    cairo_arc(cr, x + radius, y + h - radius, radius, kPi / 2.0, kPi);
    cairo_arc(cr, x + radius, y + radius, radius, kPi, 3.0 * kPi / 2.0);
    cairo_close_path(cr);
}

GtkTextTag* ensure_tag(GtkTextTagTable* table, const char* name) {
    if (GtkTextTag* tag = gtk_text_tag_table_lookup(table, name)) {
        return tag;
    }
    GtkTextTag* tag = gtk_text_tag_new(name);
    gtk_text_tag_table_add(table, tag);
    g_object_unref(tag); // the table becomes the sole owner
    return tag;
}

void set_tag_property(GtkTextTag* tag, const char* property, const GValue* value) {
    g_object_set_property(G_OBJECT(tag), property, value);
}

void tag_int(GtkTextTag* tag, const char* property, gint value) {
    GValue v = G_VALUE_INIT;
    g_value_init(&v, G_TYPE_INT);
    g_value_set_int(&v, value);
    set_tag_property(tag, property, &v);
    g_value_unset(&v);
}

void tag_double(GtkTextTag* tag, const char* property, gdouble value) {
    GValue v = G_VALUE_INIT;
    g_value_init(&v, G_TYPE_DOUBLE);
    g_value_set_double(&v, value);
    set_tag_property(tag, property, &v);
    g_value_unset(&v);
}

void tag_string(GtkTextTag* tag, const char* property, const char* value) {
    GValue v = G_VALUE_INIT;
    g_value_init(&v, G_TYPE_STRING);
    g_value_set_string(&v, value);
    set_tag_property(tag, property, &v);
    g_value_unset(&v);
}

GtkTextTag* make_link_tag(GtkTextTagTable* table, const std::string& url, bool& created) {
    const std::string name = "link:" + url;
    if (GtkTextTag* existing = gtk_text_tag_table_lookup(table, name.c_str())) {
        created = false;
        return existing;
    }
    GtkTextTag* tag = gtk_text_tag_new(name.c_str());
    tag_int(tag, "underline", PANGO_UNDERLINE_SINGLE);
    tag_string(tag, "foreground", "#c4c0ff");
    gtk_text_tag_table_add(table, tag);
    g_object_unref(tag); // the table becomes the sole owner; callers borrow
    created = true;
    return tag;
}

// Shared run inserter for the panel buffer and per-cell table buffers.
// Link tags are created only for policy-allowed URLs (sink re-validation);
// when owned_link_tags is non-null, newly created tags are tracked there
// so the panel can remove them on the next render instead of leaking.
void insert_runs_into(GtkTextBuffer* buffer, GtkTextIter* iter, GtkTextTagTable* table,
                      const std::vector<PanelRun>& runs, std::vector<GtkTextTag*>* owned_link_tags) {
    GtkTextTag* bold = ensure_tag(table, "panel-bold");
    tag_int(bold, "weight", PANGO_WEIGHT_BOLD);
    GtkTextTag* italic = ensure_tag(table, "panel-italic");
    tag_int(italic, "style", PANGO_STYLE_ITALIC);
    GtkTextTag* code = ensure_tag(table, "panel-code");
    tag_string(code, "font", "monospace");
    GtkTextTag* underline = ensure_tag(table, "panel-underline");
    tag_int(underline, "underline", PANGO_UNDERLINE_SINGLE);
    for (const PanelRun& run : runs) {
        if (run.text.empty()) {
            continue;
        }
        const int start_offset = gtk_text_iter_get_offset(iter);
        gtk_text_buffer_insert(buffer, iter, run.text.data(), static_cast<int>(run.text.size()));
        GtkTextIter start;
        gtk_text_buffer_get_iter_at_offset(buffer, &start, start_offset);
        GtkTextIter end = *iter;
        if (run.bold) {
            gtk_text_buffer_apply_tag(buffer, bold, &start, &end);
        }
        if (run.italic) {
            gtk_text_buffer_apply_tag(buffer, italic, &start, &end);
        }
        if (run.code) {
            gtk_text_buffer_apply_tag(buffer, code, &start, &end);
        }
        if (run.underline) {
            gtk_text_buffer_apply_tag(buffer, underline, &start, &end);
        }
        if (!run.link_url.empty() && panel_link_url_allowed(run.link_url)) {
            bool created = false;
            GtkTextTag* tag = make_link_tag(table, run.link_url, created);
            gtk_text_buffer_apply_tag(buffer, tag, &start, &end);
            if (created && owned_link_tags != nullptr) {
                owned_link_tags->push_back(tag);
            }
        }
    }
}

void launch_link_at_iter(GtkTextIter* iter) {
    GSList* tags = gtk_text_iter_get_tags(iter);
    for (GSList* node = tags; node != nullptr; node = node->next) {
        auto* tag = GTK_TEXT_TAG(node->data);
        gchar* name = nullptr;
        g_object_get(tag, "name", &name, nullptr);
        if (name != nullptr && std::string(name).starts_with("link:")) {
            const std::string url = std::string(name).substr(5);
            if (!panel_link_url_allowed(url)) {
                g_warning("companion-panel: blocked disallowed link target");
            } else {
                GError* error = nullptr;
                if (!g_app_info_launch_default_for_uri(url.c_str(), nullptr, &error) && error != nullptr) {
                    g_warning("companion-panel: could not open link: %s", error->message);
                    g_error_free(error);
                }
            }
            g_free(name);
            break;
        }
        g_free(name);
    }
    g_slist_free(tags);
}

// GTK4 has no activate-link signal: clicks are resolved manually through
// the iter at the press location. Links never navigate in-panel (§5.4).
void panel_text_clicked(GtkGestureClick* gesture, gint /*n_press*/, gdouble x, gdouble y,
                        gpointer /*data*/) {
    GtkWidget* widget = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    if (!GTK_IS_TEXT_VIEW(widget)) {
        return;
    }
    GtkTextIter iter;
    // Gesture coordinates are widget coords; the iter API wants
    // buffer coords (HCW-030: scrolled/bordered views mis-hit).
    gint bx = static_cast<gint>(x);
    gint by = static_cast<gint>(y);
    gtk_text_view_window_to_buffer_coords(GTK_TEXT_VIEW(widget),
                                          GTK_TEXT_WINDOW_TEXT,
                                          bx, by, &bx, &by);
    if (!gtk_text_view_get_iter_at_location(GTK_TEXT_VIEW(widget), &iter, bx, by)) {
        return;
    }
    launch_link_at_iter(&iter);
}

void panel_text_motion(GtkEventControllerMotion* controller, double x, double y,
                       gpointer /*data*/) {
    GtkWidget* widget = gtk_event_controller_get_widget(
        GTK_EVENT_CONTROLLER(controller));
    if (!GTK_IS_TEXT_VIEW(widget)) {
        return;
    }
    gint bx = static_cast<gint>(x);
    gint by = static_cast<gint>(y);
    gtk_text_view_window_to_buffer_coords(GTK_TEXT_VIEW(widget),
                                          GTK_TEXT_WINDOW_TEXT, bx, by, &bx, &by);
    GtkTextIter iter;
    bool over_link = false;
    if (gtk_text_view_get_iter_at_location(GTK_TEXT_VIEW(widget), &iter, bx, by)) {
        GSList* tags = gtk_text_iter_get_tags(&iter);
        for (GSList* node = tags; node != nullptr && !over_link; node = node->next) {
            auto* tag = GTK_TEXT_TAG(node->data);
            gchar* name = nullptr;
            g_object_get(tag, "name", &name, nullptr);
            over_link = name != nullptr && std::string(name).starts_with("link:");
            g_free(name);
        }
        g_slist_free(tags);
    }
    gtk_widget_set_cursor_from_name(widget, over_link ? "pointer" : "default");
}

void add_link_click_gesture(GtkWidget* view) {
    auto* click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_PRIMARY);
    g_signal_connect(click, "pressed", G_CALLBACK(panel_text_clicked), nullptr);
    gtk_widget_add_controller(view, GTK_EVENT_CONTROLLER(click));
    auto* motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "motion", G_CALLBACK(panel_text_motion), nullptr);
    gtk_widget_add_controller(view, GTK_EVENT_CONTROLLER(motion));
}

bool raster_format_allowed(const char* name) {
    if (name == nullptr) {
        return false;
    }
    static constexpr const char* kRaster[] = {"png", "jpeg", "gif", "webp", "bmp", "ico"};
    for (const char* allowed : kRaster) {
        if (std::strcmp(name, allowed) == 0) {
            return true;
        }
    }
    return false;
}

constexpr std::size_t kMaxImageDimension = 8192;
constexpr long long kMaxImagePixels = 16LL * 1024 * 1024;
constexpr std::size_t kMaxImageFileBytes = 16 * 1024 * 1024;

// --- chart + diagram drawing (predefined layout; theming is a later pass) ---

// Warm, gold-led palette that sits inside the Realmheart theme (the
// generic pastel set read as AI-generated). First entry is the taskbar
// gold used by the panel frame and dot.
const double kChartPalette[8][4] = {
    {1.00, 0.84, 0.42, 1.0}, // gold
    {0.77, 0.75, 1.00, 1.0}, // periwinkle
    {0.92, 0.73, 0.82, 1.0}, // rose
    {0.71, 0.83, 0.73, 1.0}, // sage
    {1.00, 0.72, 0.42, 1.0}, // amber
    {0.56, 0.78, 0.91, 1.0}, // sky
    {0.84, 0.66, 1.00, 1.0}, // violet
    {1.00, 0.71, 0.67, 1.0}, // coral
};

constexpr double kGold[3] = {1.00, 0.84, 0.42};
constexpr double kChartMuted[4] = {0.78, 0.77, 0.82, 0.85};
constexpr double kTau = 6.283185307179586;
constexpr double kHalfPi = 1.5707963267948966;
constexpr double kPi = 3.1415926535897932;

void rounded_rect_path(cairo_t* cr, double x, double y, double w, double h,
                       double r) {
    r = std::min(r, std::min(w, h) / 2.0);
    cairo_new_path(cr);
    cairo_move_to(cr, x + r, y);
    cairo_line_to(cr, x + w - r, y);
    cairo_arc(cr, x + w - r, y + r, r, -kHalfPi, 0.0);
    cairo_line_to(cr, x + w, y + h - r);
    cairo_arc(cr, x + w - r, y + h - r, r, 0.0, kHalfPi);
    cairo_line_to(cr, x + r, y + h);
    cairo_arc(cr, x + r, y + h - r, r, kHalfPi, kPi);
    cairo_line_to(cr, x, y + r);
    cairo_arc(cr, x + r, y + r, r, kPi, 3.0 * kHalfPi);
    cairo_close_path(cr);
}

// Minimal panel icons: project SVGs rasterised once into premultiplied
// cairo surfaces. Glyphs are drawn dark on the gold badge disc; block
// title icons use ThemedSvgIcon and pick up the theme colour themselves.
struct PanelIconCache {
    std::map<std::string, cairo_surface_t*> surfaces;
    ~PanelIconCache() {
        for (auto& [key, surface] : surfaces) {
            (void)key;
            cairo_surface_destroy(surface);
        }
    }
};

cairo_surface_t* panel_icon_surface(const std::string& name, int pixels,
                                    const char* ink) {
    static PanelIconCache cache;
    const std::string key =
        name + ":" + std::to_string(pixels) + ":" + ink;
    if (const auto found = cache.surfaces.find(key);
        found != cache.surfaces.end()) {
        return found->second;
    }
    auto asset =
        realmheart::ui::open_project_asset("Realmheart-Icons/" + name);
    if (!asset.has_value()) {
        return nullptr;
    }
    auto source = asset->read_all(1U << 20U);
    if (!source.has_value()) {
        return nullptr;
    }
    std::string svg = std::move(*source);
    const std::string token = "currentColor";
    std::size_t at = 0;
    while ((at = svg.find(token, at)) != std::string::npos) {
        svg.replace(at, token.size(), ink);
        at += std::strlen(ink);
    }

    GError* error = nullptr;
    GdkPixbufLoader* loader = gdk_pixbuf_loader_new_with_type("svg", &error);
    if (loader == nullptr) {
        g_clear_error(&error);
        return nullptr;
    }
    gdk_pixbuf_loader_set_size(loader, pixels, pixels);
    gboolean ok = gdk_pixbuf_loader_write(
        loader, reinterpret_cast<const guchar*>(svg.data()), svg.size(),
        &error);
    if (ok) {
        ok = gdk_pixbuf_loader_close(loader, &error);
    }
    if (!ok) {
        g_clear_error(&error);
        g_object_unref(loader);
        return nullptr;
    }
    GdkPixbuf* pixbuf = gdk_pixbuf_loader_get_pixbuf(loader);
    if (pixbuf == nullptr) {
        g_object_unref(loader);
        return nullptr;
    }
    const int w = gdk_pixbuf_get_width(pixbuf);
    const int h = gdk_pixbuf_get_height(pixbuf);
    const int channels = gdk_pixbuf_get_n_channels(pixbuf);
    const int rowstride = gdk_pixbuf_get_rowstride(pixbuf);
    const guchar* input = gdk_pixbuf_read_pixels(pixbuf);
    cairo_surface_t* surface =
        input != nullptr && w > 0 && h > 0 &&
                (channels == 3 || channels == 4)
            ? cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h)
            : nullptr;
    if (surface != nullptr) {
        const int stride = cairo_image_surface_get_stride(surface);
        std::uint32_t* out = reinterpret_cast<std::uint32_t*>(
            cairo_image_surface_get_data(surface));
        for (int y = 0; y < h; ++y) {
            const guchar* row = input + static_cast<std::size_t>(y) * rowstride;
            for (int x = 0; x < w; ++x) {
                const guchar* p = row + static_cast<std::size_t>(x) * channels;
                const std::uint32_t alpha = channels == 4 ? p[3] : 255U;
                const auto mix = [alpha](guchar value) {
                    return (static_cast<std::uint32_t>(value) * alpha + 127U) /
                           255U;
                };
                out[static_cast<std::size_t>(y) * stride / 4U + x] =
                    (alpha << 24U) | (mix(p[0]) << 16U) | (mix(p[1]) << 8U) |
                    mix(p[2]);
            }
        }
        cairo_surface_mark_dirty(surface);
    }
    g_object_unref(loader);
    if (surface == nullptr) {
        return nullptr;
    }
    cache.surfaces.emplace(key, surface);
    return surface;
}

// Element icons are FIXED in code, keyed by the element itself — never
// by the data inside it. Titles, labels and ids are arbitrary
// agent-supplied text: deriving an icon from them can mismatch the
// context (a card about a "disk watch" is not a CPU) and lets the
// agent change the icon indirectly. To restyle an element's icon,
// change this mapping; nothing in a document can. Kinds with no icon
// place (heading, paragraph, list, table, HR) return nullptr.
const char* panel_element_icon(PanelBlockKind kind) {
    switch (kind) {
        case PanelBlockKind::Card:
            return "companion-card.svg";
        case PanelBlockKind::Chart:
            return "companion-chart.svg";
        case PanelBlockKind::Diagram:
            return "companion-diagram.svg";
        case PanelBlockKind::CodeBlock:
            return "run-command.svg";
        case PanelBlockKind::Image:
            return "companion-image.svg";
        default:
            return nullptr;
    }
}

// GTK-side element icon for the fixed mapping above. Returns nullopt
// for element kinds that carry no icon.
std::optional<realmheart::ui::bar::widgets::ThemedSvgIcon>
panel_element_icon_widget(PanelBlockKind kind, int pixels) {
    const char* name = panel_element_icon(kind);
    if (name == nullptr) {
        return std::nullopt;
    }
    return std::optional<realmheart::ui::bar::widgets::ThemedSvgIcon>(
        std::in_place, std::string("Realmheart-Icons/") + name, pixels);
}

// Diagram node badges are keyed by the node's structural role only
// (decision diamond vs process/terminal node) — never by its label
// or id, for the same reason as the element mapping above.
const char* panel_node_icon(bool decision) {
    return decision ? "companion-branch.svg" : "companion-node.svg";
}

// Rounded corners on one side only (bar tops above the baseline,
// bottoms for negative bars).
void bar_path(cairo_t* cr, double x, double y, double w, double h,
              double r, bool up) {
    r = std::min({r, w / 2.0, h});
    cairo_new_sub_path(cr);
    if (up) {
        cairo_arc(cr, x + w - r, y + r, r, -kHalfPi, 0.0);
        cairo_line_to(cr, x + w, y + h);
        cairo_line_to(cr, x, y + h);
        cairo_line_to(cr, x, y + r);
        cairo_arc(cr, x + r, y + r, r, kPi, 3.0 * kHalfPi);
    } else {
        cairo_line_to(cr, x + w, y);
        cairo_arc(cr, x + w - r, y + h - r, r, 0.0, kHalfPi);
        cairo_line_to(cr, x + r, y + h);
        cairo_arc(cr, x + r, y + h - r, r, kHalfPi, kPi);
        cairo_line_to(cr, x, y);
    }
    cairo_close_path(cr);
}

// Catmull-Rom through the points, emitted as cubic beziers.
void smooth_path(cairo_t* cr, const std::vector<std::pair<double, double>>& p) {
    if (p.empty()) {
        return;
    }
    cairo_move_to(cr, p[0].first, p[0].second);
    for (std::size_t i = 0; i + 1 < p.size(); ++i) {
        const auto& p0 = p[i == 0 ? 0 : i - 1];
        const auto& p1 = p[i];
        const auto& p2 = p[i + 1];
        const auto& p3 = p[i + 2 < p.size() ? i + 2 : p.size() - 1];
        cairo_curve_to(cr, p1.first + (p2.first - p0.first) / 6.0,
                       p1.second + (p2.second - p0.second) / 6.0,
                       p2.first - (p3.first - p1.first) / 6.0,
                       p2.second - (p3.second - p1.second) / 6.0, p2.first,
                       p2.second);
    }
}

std::string chart_format_value(double value) {
    char buffer[32];
    if (std::isfinite(value) && std::abs(value) < 1.0e15 &&
        value == static_cast<double>(static_cast<long long>(value))) {
        std::snprintf(buffer, sizeof(buffer), "%lld", static_cast<long long>(value));
    } else {
        std::snprintf(buffer, sizeof(buffer), "%.4g", value);
    }
    return buffer;
}

// 1/2/2.5/5 x 10^k step so axis labels read as round numbers.
double nice_step(double rough) {
    if (!(rough > 0.0) || !std::isfinite(rough)) {
        return 1.0;
    }
    const double mag = std::pow(10.0, std::floor(std::log10(rough)));
    const double norm = rough / mag;
    double nice = 10.0;
    if (norm <= 1.0) {
        nice = 1.0;
    } else if (norm <= 2.0) {
        nice = 2.0;
    } else if (norm <= 2.5) {
        nice = 2.5;
    } else if (norm <= 5.0) {
        nice = 5.0;
    }
    return nice * mag;
}

void draw_pie_chart(cairo_t* cr, const PanelChart& chart, int width, int height) {
    const PanelChartSeries& series = chart.series.front();
    double total = 0.0;
    for (double v : series.values) {
        total += std::abs(v);
    }
    if (series.values.empty() || total <= 0.0 || !std::isfinite(total)) {
        return;
    }
    // Donut + legend as one centred group beside the ring, the
    // legend measured to its content (owner review: the old legend
    // was pinned to the far edge with a dead gap after the donut
    // and its text was small). The hole carries the total.
    const bool has_legend = width >= 360;
    double legend_label_w = 0.0;
    double legend_value_w = 0.0;
    if (has_legend) {
        cairo_text_extents_t lext{};
        cairo_set_font_size(cr, 14.0);
        for (std::size_t i = 0; i < series.values.size(); ++i) {
            const std::string label =
                i < chart.categories.size() ? chart.categories[i] : series.label;
            cairo_text_extents(cr, label.c_str(), &lext);
            legend_label_w = std::max(legend_label_w, lext.width);
            const std::string value = chart_format_value(series.values[i]);
            cairo_select_font_face(cr, "Google Sans Flex", CAIRO_FONT_SLANT_NORMAL,
                                   CAIRO_FONT_WEIGHT_BOLD);
            cairo_set_font_size(cr, 14.0);
            cairo_text_extents(cr, value.c_str(), &lext);
            legend_value_w = std::max(legend_value_w, lext.width);
            cairo_select_font_face(cr, "Google Sans Flex", CAIRO_FONT_SLANT_NORMAL,
                                   CAIRO_FONT_WEIGHT_NORMAL);
            cairo_set_font_size(cr, 14.0);
        }
    }
    const double legend_gap = 40.0;
    const double legend_w =
        has_legend ? 12.0 + 8.0 + legend_label_w + 14.0 + legend_value_w : 0.0;
    const double radius = std::max(
        24.0, std::min(height / 2.0 - 28.0,
                       (width - legend_w - legend_gap) / 2.0 - 10.0));
    const double group_w =
        radius * 2.0 + (has_legend ? legend_gap + legend_w : 0.0);
    const double cx = (width - group_w) / 2.0 + radius;
    const double cy = height / 2.0;
    const double inner = radius * 0.62;
    const double legend_x = cx + radius + legend_gap;
    double angle = -kHalfPi;
    constexpr double kGap = 0.014;
    for (std::size_t i = 0; i < series.values.size(); ++i) {
        const double sweep = std::abs(series.values[i]) / total * kTau;
        if (sweep > kGap * 2.0) {
            const double* color = kChartPalette[i % 8];
            cairo_set_source_rgba(cr, color[0], color[1], color[2], 0.95);
            cairo_new_path(cr);
            cairo_arc(cr, cx, cy, radius, angle + kGap / 2, angle + sweep - kGap / 2);
            cairo_arc_negative(cr, cx, cy, inner, angle + sweep - kGap / 2,
                               angle + kGap / 2);
            cairo_close_path(cr);
            cairo_fill(cr);
        }
        angle += sweep;
    }

    cairo_text_extents_t ext{};
    const std::string total_text = chart_format_value(total);
    cairo_set_font_size(cr, 18.0);
    cairo_text_extents(cr, total_text.c_str(), &ext);
    cairo_set_source_rgba(cr, kGold[0], kGold[1], kGold[2], 1.0);
    cairo_move_to(cr, cx - ext.width / 2.0 - ext.x_bearing, cy - 2.0);
    cairo_show_text(cr, total_text.c_str());
    cairo_set_font_size(cr, 9.5);
    cairo_text_extents(cr, "total", &ext);
    cairo_set_source_rgba(cr, kChartMuted[0], kChartMuted[1], kChartMuted[2], 0.7);
    cairo_move_to(cr, cx - ext.width / 2.0, cy + 14.0);
    cairo_show_text(cr, "total");

    if (!has_legend) {
        return;
    }
    const double row_h = 28.0;
    const auto max_rows = static_cast<std::size_t>(
        std::max(1.0, (height - 16.0) / row_h));
    const std::size_t rows = std::min(series.values.size(), max_rows);
    double ly = cy - static_cast<double>(rows) * row_h / 2.0;
    cairo_set_font_size(cr, 14.0);
    for (std::size_t i = 0; i < rows; ++i) {
        const double* color = kChartPalette[i % 8];
        cairo_set_source_rgba(cr, color[0], color[1], color[2], 0.95);
        rounded_rect_path(cr, legend_x, ly + 4.0, 11.0, 11.0, 3.0);
        cairo_fill(cr);
        const std::string label =
            i < chart.categories.size() ? chart.categories[i] : series.label;
        cairo_set_source_rgba(cr, kChartMuted[0], kChartMuted[1], kChartMuted[2],
                             kChartMuted[3]);
        cairo_move_to(cr, legend_x + 20.0, ly + 15.0);
        cairo_show_text(cr, label.c_str());
        const std::string value = chart_format_value(series.values[i]);
        cairo_select_font_face(cr, "Google Sans Flex", CAIRO_FONT_SLANT_NORMAL,
                               CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 14.0);
        cairo_set_source_rgba(cr, kGold[0], kGold[1], kGold[2], 0.95);
        // Values form one column right after the widest label, next
        // to the ring — not pushed to the far edge of the chart.
        cairo_move_to(cr, legend_x + 20.0 + legend_label_w + 14.0, ly + 15.0);
        cairo_show_text(cr, value.c_str());
        cairo_select_font_face(cr, "Google Sans Flex", CAIRO_FONT_SLANT_NORMAL,
                               CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 14.0);
        ly += row_h;
    }
}

void draw_axes_chart(cairo_t* cr, const PanelChart& chart, int width, int height) {
    const bool is_line = chart.chart_type == "line";
    const double margin_left = 44.0;
    const double margin_right = 14.0;
    const double margin_top = chart.series.size() > 1 ? 34.0 : 18.0;
    const double margin_bottom = 30.0;
    const double plot_w = std::max(10.0, width - margin_left - margin_right);
    const double plot_h = std::max(10.0, height - margin_top - margin_bottom);

    double vmin = 0.0;
    double vmax = 0.0;
    std::size_t points = chart.categories.size();
    bool any = false;
    for (const PanelChartSeries& series : chart.series) {
        points = std::max(points, series.values.size());
        for (double v : series.values) {
            if (!std::isfinite(v)) {
                continue;
            }
            vmin = any ? std::min(vmin, v) : v;
            vmax = any ? std::max(vmax, v) : v;
            any = true;
        }
    }
    if (points == 0 || !any) {
        return;
    }
    if (is_line) {
        const double pad = (vmax - vmin) > 0 ? (vmax - vmin) * 0.12
                                            : std::max(1.0, std::abs(vmax) * 0.12);
        vmin -= pad;
        vmax += pad;
    } else {
        // Bars are grounded at zero.
        vmin = std::min(0.0, vmin);
        vmax = std::max(0.0, vmax);
    }
    if (vmax == vmin) {
        vmax = vmin + 1.0;
    }
    // Round the axis to nice tick values instead of raw padded extremes.
    const double step = nice_step((vmax - vmin) / 4.0);
    vmin = std::floor(vmin / step) * step;
    vmax = std::ceil(vmax / step) * step;
    if (vmax - vmin < step) {
        vmax = vmin + step;
    }
    const int grid_lines =
        std::clamp(static_cast<int>(std::lround((vmax - vmin) / step)), 1, 8);
    const double span = vmax - vmin;
    const auto y_for = [&](double v) {
        return margin_top + plot_h * (1.0 - (v - vmin) / span);
    };
    const double group_w = plot_w / static_cast<double>(points);
    const double baseline_y = y_for(0.0);

    // Faint gold grid + right-aligned value labels.
    cairo_set_font_size(cr, 10.0);
    for (int i = 0; i <= grid_lines; ++i) {
        const double v = vmin + step * i;
        const double y = y_for(v);
        const bool zero_line = std::abs(v) < step * 0.01;
        cairo_set_line_width(cr, 1.0);
        cairo_set_source_rgba(cr, kGold[0], kGold[1], kGold[2],
                             zero_line ? 0.22 : 0.07);
        cairo_move_to(cr, margin_left, y);
        cairo_line_to(cr, margin_left + plot_w, y);
        cairo_stroke(cr);
        const std::string label = chart_format_value(v);
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, label.c_str(), &ext);
        cairo_set_source_rgba(cr, kChartMuted[0], kChartMuted[1], kChartMuted[2],
                             0.65);
        cairo_move_to(cr, margin_left - ext.width - 8.0, y + ext.height / 2.0);
        cairo_show_text(cr, label.c_str());
    }

    // Legend for multi-series charts.
    if (chart.series.size() > 1) {
        cairo_set_font_size(cr, 10.0);
        double lx = margin_left;
        for (std::size_t s = 0; s < chart.series.size(); ++s) {
            const double* color = kChartPalette[s % 8];
            cairo_set_source_rgba(cr, color[0], color[1], color[2], 0.95);
            cairo_arc(cr, lx + 4.0, 12.0, 4.0, 0.0, kTau);
            cairo_fill(cr);
            cairo_set_source_rgba(cr, kChartMuted[0], kChartMuted[1],
                                 kChartMuted[2], 0.85);
            cairo_move_to(cr, lx + 13.0, 16.0);
            cairo_show_text(cr, chart.series[s].label.c_str());
            cairo_text_extents_t ext{};
            cairo_text_extents(cr, chart.series[s].label.c_str(), &ext);
            lx += ext.width + 34.0;
        }
    }

    // Category labels under the plot (skipped when they cannot fit).
    for (std::size_t i = 0; i < points; ++i) {
        std::string label =
            i < chart.categories.size() ? chart.categories[i] : std::to_string(i + 1);
        if (label.size() > 14) {
            label = label.substr(0, 13) + "\u2026";
        }
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, label.c_str(), &ext);
        if (ext.width > group_w - 6.0) {
            continue;
        }
        const double cx = margin_left + group_w * (static_cast<double>(i) + 0.5);
        cairo_set_source_rgba(cr, kChartMuted[0], kChartMuted[1], kChartMuted[2],
                             0.65);
        cairo_move_to(cr, cx - ext.width / 2.0, margin_top + plot_h + 16.0);
        cairo_show_text(cr, label.c_str());
    }

    if (is_line) {
        for (std::size_t s = 0; s < chart.series.size(); ++s) {
            const PanelChartSeries& series = chart.series[s];
            const double* color = kChartPalette[s % 8];
            const std::size_t n = series.values.size();
            if (n == 0) {
                continue;
            }
            std::vector<std::pair<double, double>> pts;
            pts.reserve(n);
            for (std::size_t i = 0; i < n; ++i) {
                const double x =
                    n == 1 ? margin_left + plot_w / 2.0
                           : margin_left + plot_w * static_cast<double>(i) /
                                              static_cast<double>(n - 1);
                pts.emplace_back(x, y_for(series.values[i]));
            }
            if (n > 1) {
                // Soft area under the curve.
                smooth_path(cr, pts);
                cairo_line_to(cr, pts.back().first, margin_top + plot_h);
                cairo_line_to(cr, pts.front().first, margin_top + plot_h);
                cairo_close_path(cr);
                cairo_pattern_t* grad = cairo_pattern_create_linear(
                    0, margin_top, 0, margin_top + plot_h);
                cairo_pattern_add_color_stop_rgba(grad, 0.0, color[0], color[1],
                                                 color[2], 0.22);
                cairo_pattern_add_color_stop_rgba(grad, 1.0, color[0], color[1],
                                                 color[2], 0.0);
                cairo_set_source(cr, grad);
                cairo_fill(cr);
                cairo_pattern_destroy(grad);
            }
            // Glow, then the core stroke.
            smooth_path(cr, pts);
            cairo_set_line_width(cr, 6.0);
            cairo_set_source_rgba(cr, color[0], color[1], color[2], 0.14);
            cairo_stroke(cr);
            smooth_path(cr, pts);
            cairo_set_line_width(cr, 2.0);
            cairo_set_source_rgba(cr, color[0], color[1], color[2], 1.0);
            cairo_stroke(cr);
            // Ringed point markers.
            for (const auto& pt : pts) {
                cairo_arc(cr, pt.first, pt.second, 3.2, 0.0, kTau);
                cairo_set_source_rgba(cr, color[0], color[1], color[2], 1.0);
                cairo_fill(cr);
                cairo_arc(cr, pt.first, pt.second, 1.5, 0.0, kTau);
                cairo_set_source_rgba(cr, 0.07, 0.07, 0.09, 1.0);
                cairo_fill(cr);
            }
        }
        return;
    }

    // Bars: gradient fill, rounded top, thin glint.
    const double series_count =
        static_cast<double>(std::max<std::size_t>(chart.series.size(), 1));
    const double group_inner = group_w * 0.68;
    const double bar_gap = 2.0;
    const double bar_w =
        std::max(2.0, (group_inner - bar_gap * (series_count - 1)) / series_count);
    for (std::size_t s = 0; s < chart.series.size(); ++s) {
        const PanelChartSeries& series = chart.series[s];
        const double* color = kChartPalette[s % 8];
        for (std::size_t i = 0; i < series.values.size() && i < points; ++i) {
            const double v = series.values[i];
            if (!std::isfinite(v)) {
                continue;
            }
            const double x = margin_left + group_w * static_cast<double>(i) +
                             (group_w - group_inner) / 2.0 +
                             static_cast<double>(s) * (bar_w + bar_gap);
            const double y = y_for(v);
            const double top = std::min(y, baseline_y);
            const double h = std::max(1.5, std::abs(baseline_y - y));
            cairo_pattern_t* grad =
                cairo_pattern_create_linear(0, top, 0, top + h);
            cairo_pattern_add_color_stop_rgba(grad, 0.0, color[0], color[1],
                                             color[2], 0.98);
            cairo_pattern_add_color_stop_rgba(grad, 1.0, color[0] * 0.45,
                                             color[1] * 0.45, color[2] * 0.45,
                                             0.92);
            cairo_set_source(cr, grad);
            bar_path(cr, x, top, bar_w, h, std::min(5.0, bar_w / 2.0), v >= 0.0);
            cairo_fill(cr);
            cairo_pattern_destroy(grad);
            if (v >= 0.0 && h > 4.0) {
                cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.18);
                cairo_set_line_width(cr, 1.0);
                cairo_move_to(cr, x + 1.5, top + 1.0);
                cairo_line_to(cr, x + bar_w - 1.5, top + 1.0);
                cairo_stroke(cr);
            }
        }
    }
}

void draw_chart_block(GtkDrawingArea* /*area*/, cairo_t* cr, int width,
                      int height, gpointer data) {
    const auto* block = static_cast<const PanelBlock*>(data);
    const PanelChart& chart = block->chart;
    cairo_set_antialias(cr, CAIRO_ANTIALIAS_BEST);
    cairo_select_font_face(cr, "Google Sans Flex", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 11.0);
    if (chart.series.empty()) {
        return;
    }
    if (chart.chart_type == "pie") {
        draw_pie_chart(cr, chart, width, height);
    } else {
        draw_axes_chart(cr, chart, width, height);
    }
}

// Node heights shared by the canvas-height request and the painter, so
// the plate the allocation promises is the plate the painter fills:
// a decision diamond is tall, a two-line node is standard, and a bare
// mermaid node (label only) is shorter and denser.
double diagram_max_node_height(const PanelDiagram& diagram) {
    std::map<std::string, int> out_degree;
    for (const PanelEdge& edge : diagram.edges) {
        ++out_degree[edge.from];
    }
    bool any_subtitle = false;
    for (const PanelNode& node : diagram.nodes) {
        if (out_degree[node.id] >= 2) {
            return 112.0;
        }
        any_subtitle = any_subtitle || !node.subtitle.empty();
    }
    return any_subtitle ? 68.0 : 58.0;
}

// Minimum comfortable column width for horizontal bands (node plus
// its arrow gap). Shared by the height request and the painter so
// both agree on the band count. Fewer, wider columns means more
// bands, and the plate height scales with the band count (owner
// review: long chains were crammed into too many columns with
// squashed inter-band gaps).
constexpr int kDiagramBandColMinWidth = 200;

// Banded canvas height for horizontal diagrams: layers pack into
// bands of fitting width and stack (owner 12-16 wrap flow). Heights
// derive from the real node height + arrow gap, so a band is exactly
// as tall as its packed rows instead of a guess that left the plate
// half empty (vertical) or overlapped rows (horizontal). Each band
// also carries 56px of vertical breathing room (28px pads), which
// is the space the snake-turn arrow and its label travel through
// between bands.
int diagram_height_for_width(const PanelBlock& block, int width) {
    const PanelDiagramLayout layout = panel_diagram_layers(block.diagram);
    const bool horizontal =
        block.diagram.direction == "LR" || block.diagram.direction == "RL";
    const double max_h = diagram_max_node_height(block.diagram);
    if (!horizontal) {
        const double step = max_h + 58.0; // arrow shaft between layers
        const double h = 48.0 + max_h +
                         std::max(0, layout.layer_count - 1) * step;
        return static_cast<int>(std::clamp(h, 200.0, 3200.0));
    }
    const int cols_per_band = std::clamp(
        (width - 48) / kDiagramBandColMinWidth, 1, std::max(1, layout.layer_count));
    const int bands =
        (layout.layer_count + cols_per_band - 1) / cols_per_band;
    const double band_h = 56.0 + max_h +
                          std::max(0, layout.max_layer_size - 1) * (max_h + 20.0);
    return static_cast<int>(
        std::clamp(bands * band_h, 140.0, 4000.0));
}

void draw_diagram_block(GtkDrawingArea* /*area*/, cairo_t* cr, int width, int height, gpointer data) {
    const auto* block = static_cast<const PanelBlock*>(data);
    const PanelDiagram& diagram = block->diagram;
    const PanelDiagramLayout layout = panel_diagram_layers(diagram);
    const bool horizontal =
        diagram.direction == "LR" || diagram.direction == "RL";
    const bool flip_main =
        diagram.direction == "RL" || diagram.direction == "BT";
    cairo_set_antialias(cr, CAIRO_ANTIALIAS_BEST);
    cairo_select_font_face(cr, "Google Sans Flex", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 15.0);

    // Approved direction E: gold family, role-based silhouettes (terminal
    // pills, process rounded nodes, decision diamond), two-line labels,
    // solid arrows with connector ports. No arrow glow, no chips.
    constexpr double kInk[3] = {1.0, 0.96, 0.87};

    struct EdgeLabel {
        double x;
        double y;
        bool centered;
        std::string text;
    };
    std::map<std::string, std::pair<double, double>> center;
    std::map<std::string, std::pair<double, double>> box_size;
    std::map<int, int> next_slot;
    std::map<std::string, int> out_degree;
    // First and last nodes of the document order are the terminal pills;
    // everything else is a process node (rounded rectangle). Decisions keep
    // the diamond. All derived from document order — no schema flag needed.
    std::map<std::string, bool> terminal;
    std::vector<EdgeLabel> edge_labels;
    // Shrink text to fit its node; if it still doesn't fit at the
    // floor size, ellipsise it. The old floor-only behaviour let
    // long subtitles/labels spill past the node rim under density
    // (owner review: "text doesn't fit inside the nodes"). Returns
    // the string to actually draw.
    const auto fit_text = [&](const std::string& text, double available,
                              double base) -> std::string {
        cairo_set_font_size(cr, base);
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, text.c_str(), &ext);
        if (ext.width <= available || ext.width <= 0.0) {
            return text;
        }
        cairo_set_font_size(
            cr, std::max(7.5, base * available / ext.width));
        cairo_text_extents(cr, text.c_str(), &ext);
        if (ext.width <= available) {
            return text;
        }
        cairo_set_font_size(cr, 7.5);
        const auto fits = [&](const std::string& candidate) {
            cairo_text_extents_t e{};
            cairo_text_extents(cr, candidate.c_str(), &e);
            return e.width <= available;
        };
        std::string out = text;
        while (!out.empty() && !fits(out + "…")) {
            while (!out.empty() &&
                   (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) {
                out.pop_back();
            }
            if (!out.empty()) {
                out.pop_back();
            }
        }
        return out.empty() ? text : out + "…";
    };
    for (const PanelEdge& edge : diagram.edges) {
        ++out_degree[edge.from];
    }

    // Vertical layer pitch comes from the geometry contract above
    // (tallest node + a 58px arrow shaft), not from stretching the
    // allocation: the plate height request already accounted for it.
    const double max_node_h = diagram_max_node_height(diagram);
    const double row_step = max_node_h + 58.0;
    const double col_step =
        std::clamp((width - 48.0) / std::max(1, layout.layer_count), 18.0, 210.0);
    // L-05: layers beyond the fit floor are counted, never drawn off-canvas.
    // F-08: the vertical fit uses the REAL row pitch (was an 18px
    // floor — deep chains drew past the canvas bottom invisibly
    // while the caption undercounted the loss).
    const int fit_main = horizontal
                             ? std::max(1, layout.layer_count)
                             : std::max(1, static_cast<int>((height - 48.0) / row_step));
    const int cols_per_band =
        horizontal ? std::clamp((width - 48) / kDiagramBandColMinWidth, 1,
                                std::max(1, layout.layer_count))
                   : 1;
    const int band_count =
        horizontal ? (layout.layer_count + cols_per_band - 1) / cols_per_band : 1;
    const double band_h =
        horizontal ? height / static_cast<double>(std::max(1, band_count)) : height;
    const double band_col_step =
        horizontal ? std::clamp((width - 48.0) / cols_per_band, 18.0, 210.0)
                   : col_step;
    const double band_offset =
        horizontal ? (width - (cols_per_band - 1) * band_col_step) / 2.0 : 0.0;

    int skipped_nodes = 0;
    std::size_t node_idx = 0;
    for (const PanelNode& node : diagram.nodes) {
        const bool is_terminal =
            node_idx == 0 || node_idx + 1 == diagram.nodes.size();
        ++node_idx;
        terminal[node.id] = is_terminal;
        const int layer = layout.layer_of.at(node.id);
        const int slot = next_slot[layer]++;
        const int eff_layer = flip_main ? (layout.layer_count - 1 - layer) : layer;
        if (eff_layer >= fit_main) {
            ++skipped_nodes;
            continue;
        }
        const bool decision = out_degree[node.id] >= 2;

        // Size the node from its measured text (bold label + subtitle),
        // not from a fixed cap: short labels stopped shrinking to fit
        // 146px, and long subtitles no longer spill. The column slot
        // caps the width so nodes never collide across a layer, and a
        // centred single column (mermaid chains) gets a substantial
        // minimum width instead of a lost little pill.
        const int layer_size = std::max(
            1, layout.layer_sizes.count(layer) != 0
                   ? layout.layer_sizes.at(layer)
                   : 1);
        cairo_select_font_face(cr, "Google Sans Flex", CAIRO_FONT_SLANT_NORMAL,
                               CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 15.0);
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, node.label.c_str(), &ext);
        cairo_select_font_face(cr, "Google Sans Flex", CAIRO_FONT_SLANT_NORMAL,
                               CAIRO_FONT_WEIGHT_NORMAL);
        cairo_set_font_size(cr, 11.5);
        cairo_text_extents_t sext{};
        if (!node.subtitle.empty()) {
            cairo_text_extents(cr, node.subtitle.c_str(), &sext);
        }
        cairo_set_font_size(cr, 15.0);
        const double slot_w = horizontal
                                  ? band_col_step
                                  : width / static_cast<double>(layer_size + 1);
        // Horizontal chains reserve more of the column for the arrow
        // shaft: at the old 30px reserve the wider nodes nearly
        // touched and the arrowhead swallowed the shaft entirely.
        const double gap_reserve = horizontal ? 52.0 : 30.0;
        const double max_w =
            std::max(120.0, std::min(340.0, slot_w - gap_reserve));
        const auto clamp_bw = [max_w](double desired, double lo) {
            return std::clamp(desired, std::min(lo, max_w), max_w);
        };
        double bw = 0.0;
        double bh = 0.0;
        if (decision) {
            // The diamond tapers: reserve extra width so the label near
            // the centre and the subtitle below it stay inside the
            // outline instead of spilling past the slanted edges.
            bh = 112.0;
            const double need =
                std::max(ext.width * 1.30, sext.width * 1.75) + 44.0;
            bw = clamp_bw(need, 218.0);
        } else {
            bh = node.subtitle.empty() ? 58.0 : 68.0;
            const double group_w =
                28.0 + 12.0 + std::max(ext.width, sext.width);
            double desired = group_w + 36.0;
            if (!horizontal && layer_size == 1) {
                desired = std::max(desired, 232.0);
            }
            bw = clamp_bw(desired, 176.0);
        }

        double x = 0.0;
        double y = 0.0;
        if (!horizontal) {
            x = width * (static_cast<double>(slot + 1) / (layer_size + 1)) - bw / 2.0;
            y = 24.0 + eff_layer * row_step;
        } else {
            const int band = eff_layer / cols_per_band;
            const int col_in_band = eff_layer % cols_per_band;
            // Snake flow: odd bands run right-to-left so the chain
            // continues directly below the previous band's end.
            const bool reversed =
                ((band % 2) == 1) != (diagram.direction == "RL");
            const int visual_col =
                reversed ? (cols_per_band - 1 - col_in_band) : col_in_band;
            // Column anchors are centres: subtract half the node width so
            // the last node never runs off the canvas edge.
            x = band_offset + visual_col * band_col_step - bw / 2.0;
            // Pack a layer's rows tightly and centre the stack in its
            // band: fraction-of-band spacing could overlap tall nodes
            // and stranded single rows against the top edge.
            const double step_y = max_node_h + 20.0;
            const double span = (layer_size - 1) * step_y;
            const double first_cy =
                band * band_h + band_h / 2.0 - span / 2.0;
            y = first_cy + slot * step_y - bh / 2.0;
        }
        center[node.id] = {x + bw / 2.0, y + bh / 2.0};
        box_size[node.id] = {bw, bh};
    }

    const auto corner = [&](const std::string& id) {
        const auto c = center[id];
        const auto sz = box_size[id];
        return std::pair<double, double>{c.first - sz.first / 2.0,
                                          c.second - sz.second / 2.0};
    };
    const auto diamond_path = [&](double cx, double cy, double w, double h) {
        cairo_new_path(cr);
        cairo_move_to(cr, cx, cy - h / 2.0);
        cairo_line_to(cr, cx + w / 2.0, cy);
        cairo_line_to(cr, cx, cy + h / 2.0);
        cairo_line_to(cr, cx - w / 2.0, cy);
        cairo_close_path(cr);
    };
    const auto node_path = [&](const std::string& id, double dx, double dy) {
        const auto [cx, cy] = center[id];
        const auto [bw, bh] = box_size[id];
        if (out_degree[id] >= 2) {
            diamond_path(cx + dx, cy + dy, bw, bh);
        } else {
            // Terminal nodes are stadiums; process nodes are rounded
            // rectangles (prototype E's role-based silhouettes).
            const double radius = terminal[id] ? bh / 2.0 : 18.0;
            rounded_rect_path(cr, cx - bw / 2.0 + dx, cy - bh / 2.0 + dy,
                              bw, bh, radius);
        }
    };

    // Orthogonal routing with softly rounded corners; the final segment's
    // direction is returned for the arrowhead so it always lands along it.
    const auto path_to = [&](double x1, double y1, double x2, double y2,
                             bool horiz_first) {
        const double sx = x2 >= x1 ? 1.0 : -1.0;
        const double sy = y2 >= y1 ? 1.0 : -1.0;
        cairo_move_to(cr, x1, y1);
        if (horiz_first) {
            const double mx = (x1 + x2) / 2.0;
            const double ry = std::min(10.0, std::abs(y2 - y1) / 2.0);
            const double rx = std::min(
                10.0, std::min(std::abs(mx - x1) / 2.0, std::abs(x2 - mx) / 2.0));
            cairo_line_to(cr, mx - sx * rx, y1);
            cairo_curve_to(cr, mx, y1, mx, y1 + sy * ry, mx, y1 + sy * ry);
            cairo_line_to(cr, mx, y2 - sy * ry);
            cairo_curve_to(cr, mx, y2, mx + sx * rx, y2, mx + sx * rx, y2);
            cairo_line_to(cr, x2, y2);
        } else {
            const double my = (y1 + y2) / 2.0;
            const double rx = std::min(10.0, std::abs(x2 - x1) / 2.0);
            const double ry = std::min(
                10.0, std::min(std::abs(my - y1) / 2.0, std::abs(y2 - my) / 2.0));
            cairo_line_to(cr, x1, my - sy * ry);
            cairo_curve_to(cr, x1, my, x1 + sx * rx, my, x1 + sx * rx, my);
            cairo_line_to(cr, x2 - sx * rx, my);
            cairo_curve_to(cr, x2, my, x2, my + sy * ry, x2, my + sy * ry);
            cairo_line_to(cr, x2, y2);
        }
    };

    // Grounding plate: flat and quiet (no gradient wash or corner light),
    // just a hairline rim and tiny diamond sparkles for ornament.
    {
        cairo_set_source_rgba(cr, 0.11, 0.10, 0.14, 0.45);
        rounded_rect_path(cr, 4, 4, width - 8, height - 8, 14);
        cairo_fill(cr);

        cairo_set_line_width(cr, 1.0);
        cairo_set_source_rgba(cr, kGold[0], kGold[1], kGold[2], 0.13);
        rounded_rect_path(cr, 4.5, 4.5, width - 9, height - 9, 13.5);
        cairo_stroke(cr);
        // No corner sparkles: in a tall vertical plate they read as
        // stray specks in empty space. The hairline rim is enough.
    }

    // Edges first (under nodes): soft chart-line glow under a solid gold
    // stroke, filled triangular head, plain haloed text (no chips).
    for (const PanelEdge& edge : diagram.edges) {
        const auto from_it = center.find(edge.from);
        const auto to_it = center.find(edge.to);
        if (from_it == center.end() || to_it == center.end()) {
            continue;
        }
        const double fx = from_it->second.first;
        const double fy = from_it->second.second;
        const double tx = to_it->second.first;
        const double ty = to_it->second.second;
        const double src_w = box_size[edge.from].first / 2.0 + 3.0;
        const double src_h = box_size[edge.from].second / 2.0 + 3.0;
        const double dst_w = box_size[edge.to].first / 2.0 + 5.0;
        const double dst_h = box_size[edge.to].second / 2.0 + 5.0;
        double x1 = 0.0, y1 = 0.0, x2 = 0.0, y2 = 0.0;
        double dirx = 0.0, diry = 0.0;
        bool horiz_first = false;
        // Snake turns (band-to-band in horizontal diagrams): source
        // and target share a column centre (tx == fx) in different
        // bands. The generic s=+1 default exits the wrong rim on
        // left-side turns, sending the arrow across the inter-node
        // gap with a backwards head over the next edge (owner
        // review). Route turns down the side margin instead: exit
        // facing the margin, travel in the gutter, enter the target
        // from the margin side heading back toward the centre.
        bool is_turn = false;
        double turn_x = 0.0;
        double turn_side = 0.0;
        if (horizontal && std::abs(tx - fx) < 0.5 && std::abs(ty - fy) > 0.5) {
            is_turn = true;
            turn_side = fx < width / 2.0 ? -1.0 : 1.0;
            x1 = fx + turn_side * src_w;
            y1 = fy;
            dirx = -turn_side;
            x2 = tx - dirx * dst_w;
            y2 = ty;
            const double turn_span = std::max(src_w, dst_w) + 20.0;
            turn_x = std::clamp(fx + turn_side * turn_span, 14.0,
                                width - 14.0);
            horiz_first = true;
        } else if (horizontal) {
            const double s = tx >= fx ? 1.0 : -1.0;
            x1 = fx + s * src_w;
            y1 = fy;
            x2 = tx - s * dst_w;
            y2 = ty;
            dirx = s;
            horiz_first = true;
        } else {
            const double s = ty >= fy ? 1.0 : -1.0;
            x1 = fx;
            y1 = fy + s * src_h;
            x2 = tx;
            y2 = ty - s * dst_h;
            diry = s;
        }
        // Keep a forward segment even when two layers are tightly packed;
        // otherwise the elbow can double back through the source node.
        // Turns skip this entirely: their endpoints are already sane,
        // and the diry==0 else-branch would clamp y2 to y1-12,
        // collapsing the gutter drop into an upward hook at the source.
        if (!is_turn && horiz_first) {
            if (dirx > 0.0) {
                x2 = std::max(x2, x1 + 12.0);
            } else {
                x2 = std::min(x2, x1 - 12.0);
            }
        } else if (!is_turn && diry > 0.0) {
            y2 = std::max(y2, y1 + 12.0);
        } else if (!is_turn) {
            y2 = std::min(y2, y1 - 12.0);
        }
        if (is_turn) {
            // Rounded gutter path: out to the margin, down, back in.
            const double seg_x1 = std::abs(turn_x - x1);
            const double seg_y = std::abs(y2 - y1);
            const double seg_x2 = std::abs(x2 - turn_x);
            const double r =
                std::min({10.0, seg_x1 / 2.0, seg_y / 2.0, seg_x2 / 2.0});
            const double sy = y2 >= y1 ? 1.0 : -1.0;
            cairo_move_to(cr, x1, y1);
            cairo_line_to(cr, turn_x - turn_side * r, y1);
            cairo_curve_to(cr, turn_x, y1, turn_x, y1 + sy * r, turn_x,
                           y1 + sy * r);
            cairo_line_to(cr, turn_x, y2 - sy * r);
            cairo_curve_to(cr, turn_x, y2, turn_x + dirx * r, y2,
                           turn_x + dirx * r, y2);
            cairo_line_to(cr, x2, y2);
        } else {
            path_to(x1, y1, x2, y2, horiz_first);
        }
        cairo_set_line_width(cr, 3.0);
        cairo_pattern_t* flow = cairo_pattern_create_linear(x1, y1, x2, y2);
        cairo_pattern_add_color_stop_rgba(flow, 0.0, kGold[0], kGold[1],
                                          kGold[2], 0.88);
        cairo_pattern_add_color_stop_rgba(flow, 1.0, kGold[0], kGold[1],
                                          kGold[2], 1.0);
        cairo_set_source(cr, flow);
        cairo_stroke(cr);
        cairo_pattern_destroy(flow);

        const double ah = 12.5;
        const double aw = 7.5;
        const double px = -diry;
        const double py = dirx;
        cairo_move_to(cr, x2 + dirx * 1.5, y2 + diry * 1.5);
        cairo_line_to(cr, x2 - dirx * ah + px * aw, y2 - diry * ah + py * aw);
        cairo_line_to(cr, x2 - dirx * ah - px * aw, y2 - diry * ah - py * aw);
        cairo_close_path(cr);
        cairo_set_source_rgba(cr, kGold[0], kGold[1], kGold[2], 1.0);
        cairo_fill(cr);
        // Source-side connector port only; a dot at the target rim clashes
        // with the filled arrowhead landing there.
        cairo_new_path(cr);
        cairo_arc(cr, x1, y1, 3.5, 0.0, kTau);
        cairo_fill(cr);

        if (!edge.label.empty()) {
            double lx = 0.0, ly = 0.0;
            bool centered = false;
            if (horiz_first) {
                if (is_turn) {
                    // Beside the gutter line, clear of both nodes.
                    cairo_select_font_face(cr, "Google Sans Flex",
                                           CAIRO_FONT_SLANT_NORMAL,
                                           CAIRO_FONT_WEIGHT_BOLD);
                    cairo_set_font_size(cr, 12.0);
                    cairo_text_extents_t te{};
                    cairo_text_extents(cr, edge.label.c_str(), &te);
                    cairo_select_font_face(cr, "Google Sans Flex",
                                           CAIRO_FONT_SLANT_NORMAL,
                                           CAIRO_FONT_WEIGHT_NORMAL);
                    cairo_set_font_size(cr, 15.0);
                    lx = turn_side < 0.0 ? turn_x + 8.0
                                          : turn_x - 8.0 - te.width;
                    ly = (y1 + y2) / 2.0 + 4.0;
                } else if (std::abs(y2 - y1) > 4.0) {
                    lx = (x1 + x2) / 2.0 + dirx * 14.0;
                    ly = (y1 + y2) / 2.0 - 4.0;
                } else {
                    // Straight chain: lift the label clear of both node
                    // tops, not just the line between their rims.
                    lx = (x1 + x2) / 2.0;
                    const double top =
                        std::min(fy - box_size[edge.from].second / 2.0,
                                 ty - box_size[edge.to].second / 2.0);
                    ly = std::min(y1 - 9.0, top - 6.0);
                    centered = true;
                }
            } else if (std::abs(x2 - x1) > 4.0) {
                // Branch: centre the label above the elbow, off the line.
                lx = (x1 + x2) / 2.0;
                ly = (y1 + y2) / 2.0 - 11.0;
                centered = true;
            } else {
                lx = x1 + 12.0;
                ly = (y1 + y2) / 2.0 + 4.0;
            }
            edge_labels.push_back({lx, ly, centered, edge.label});
        }
    }

    // Prototype E: layered gold glass nodes, role-based silhouettes and a
    // two-line label. The badge glyph is fixed by structural role
    // (panel_node_icon); the letter medallion is only the missing-asset
    // fallback.
    for (const PanelNode& node : diagram.nodes) {
        if (center.count(node.id) == 0) {
            continue; // beyond the fit floor — counted in the caption
        }
        const auto [bx, by] = corner(node.id);
        const auto [bw, bh] = box_size[node.id];
        const bool decision = out_degree[node.id] >= 2;
        const bool is_terminal = terminal[node.id];

        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.40);
        node_path(node.id, 1.0, 3.0);
        cairo_fill(cr);

        cairo_set_line_width(cr, 3.0);
        cairo_set_source_rgba(cr, kGold[0], kGold[1], kGold[2], 0.10);
        node_path(node.id, 0.0, 0.0);
        cairo_stroke(cr);

        cairo_pattern_t* grad = cairo_pattern_create_linear(bx, by, bx, by + bh);
        if (decision) {
            cairo_pattern_add_color_stop_rgba(grad, 0.0, 0.24, 0.20, 0.26, 0.96);
            cairo_pattern_add_color_stop_rgba(grad, 1.0, 0.13, 0.11, 0.16, 0.96);
        } else if (is_terminal) {
            cairo_pattern_add_color_stop_rgba(grad, 0.0, 0.23, 0.19, 0.13, 0.96);
            cairo_pattern_add_color_stop_rgba(grad, 1.0, 0.12, 0.10, 0.08, 0.96);
        } else {
            cairo_pattern_add_color_stop_rgba(grad, 0.0, 0.19, 0.16, 0.22, 0.96);
            cairo_pattern_add_color_stop_rgba(grad, 1.0, 0.10, 0.09, 0.12, 0.96);
        }
        cairo_set_source(cr, grad);
        node_path(node.id, 0.0, 0.0);
        cairo_fill(cr);
        cairo_pattern_destroy(grad);

        cairo_pattern_t* light = cairo_pattern_create_radial(
            bx + bw * 0.12, by + 2.0, 2.0, bx + bw * 0.12, by + 2.0, bw * 0.85);
        cairo_pattern_add_color_stop_rgba(light, 0.0, kGold[0], kGold[1],
                                          kGold[2], decision ? 0.22 : 0.16);
        cairo_pattern_add_color_stop_rgba(light, 1.0, kGold[0], kGold[1],
                                          kGold[2], 0.0);
        cairo_set_source(cr, light);
        node_path(node.id, 0.0, 0.0);
        cairo_fill(cr);
        cairo_pattern_destroy(light);

        cairo_set_line_width(cr, 1.0);
        cairo_set_source_rgba(cr, kGold[0], kGold[1], kGold[2],
                              decision ? 0.62 : (is_terminal ? 0.75 : 0.50));
        node_path(node.id, 0.0, 0.0);
        cairo_stroke(cr);

        if (!decision) {
            cairo_set_line_width(cr, 1.0);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.10);
            cairo_move_to(cr, bx + 34.0, by + 1.3);
            cairo_line_to(cr, bx + bw - 34.0, by + 1.3);
            cairo_stroke(cr);
        }

        cairo_select_font_face(cr, "Google Sans Flex", CAIRO_FONT_SLANT_NORMAL,
                               CAIRO_FONT_WEIGHT_BOLD);
        cairo_set_font_size(cr, 15.0);
        if (decision) {
            const double cx = bx + bw / 2.0;
            const double cy = by + bh / 2.0;
            // Stack inside the taper: small badge near the top vertex,
            // label across the wide centre, subtitle below where the
            // diamond narrows again (hence its tighter fit width).
            const std::string shown_label =
                fit_text(node.label, bw * 0.78, 15.0);
            cairo_text_extents_t dext{};
            cairo_text_extents(cr, shown_label.c_str(), &dext);
            cairo_set_source_rgba(cr, kGold[0], kGold[1], kGold[2], 0.92);
            cairo_new_path(cr);
            cairo_arc(cr, cx, cy - 30.0, 11.5, 0.0, kTau);
            cairo_fill(cr);
            cairo_surface_t* glyph =
                panel_icon_surface(panel_node_icon(decision), 18, "#241a08");
            if (glyph != nullptr) {
                cairo_set_source_surface(cr, glyph, cx - 9.0, cy - 39.0);
                cairo_paint(cr);
            } else {
                cairo_set_font_size(cr, 11.0);
                cairo_set_source_rgba(cr, 0.13, 0.10, 0.04, 1.0);
                cairo_text_extents_t qext{};
                cairo_text_extents(cr, "?", &qext);
                cairo_move_to(cr, cx - qext.width / 2.0 - qext.x_bearing,
                              cy - 30.0 - qext.height / 2.0 - qext.y_bearing);
                cairo_show_text(cr, "?");
            }
            const std::string shown_label2 =
                fit_text(node.label, bw * 0.78, 15.0);
            cairo_text_extents(cr, shown_label2.c_str(), &dext);
            cairo_set_source_rgba(cr, kInk[0], kInk[1], kInk[2], 1.0);
            cairo_move_to(cr, cx - dext.width / 2.0 - dext.x_bearing,
                          cy + 8.0 - dext.height / 2.0 - dext.y_bearing);
            cairo_show_text(cr, shown_label2.c_str());
            if (!node.subtitle.empty()) {
                cairo_select_font_face(cr, "Google Sans Flex",
                                       CAIRO_FONT_SLANT_NORMAL,
                                       CAIRO_FONT_WEIGHT_NORMAL);
                const std::string shown_sub =
                    fit_text(node.subtitle, bw * 0.58, 11.5);
                cairo_text_extents_t sext{};
                cairo_text_extents(cr, shown_sub.c_str(), &sext);
                cairo_set_source_rgba(cr, 0.74, 0.70, 0.63, 1.0);
                cairo_move_to(cr, cx - sext.width / 2.0 - sext.x_bearing,
                              cy + 26.0 - sext.height / 2.0 - sext.y_bearing);
                cairo_show_text(cr, shown_sub.c_str());
            }
        } else {
            // Centre the icon+text group as one unit. The old fixed
            // left badge (bx+34) with text at bx+60 left a long empty
            // tail after short labels and crowded long ones; now the
            // group is centred and padding falls equally on both sides.
            const double text_avail = std::max(40.0, bw - 76.0);
            std::string shown_label = fit_text(node.label, text_avail, 15.0);
            cairo_text_extents_t ext{};
            cairo_text_extents(cr, shown_label.c_str(), &ext);
            cairo_text_extents_t sext{};
            std::string shown_sub;
            if (!node.subtitle.empty()) {
                cairo_select_font_face(cr, "Google Sans Flex",
                                       CAIRO_FONT_SLANT_NORMAL,
                                       CAIRO_FONT_WEIGHT_NORMAL);
                shown_sub = fit_text(node.subtitle, text_avail, 11.5);
                cairo_text_extents(cr, shown_sub.c_str(), &sext);
                cairo_select_font_face(cr, "Google Sans Flex",
                                       CAIRO_FONT_SLANT_NORMAL,
                                       CAIRO_FONT_WEIGHT_BOLD);
                cairo_set_font_size(cr, 15.0);
                shown_label = fit_text(node.label, text_avail, 15.0);
                cairo_text_extents(cr, shown_label.c_str(), &ext);
            }
            const double text_w = std::max(ext.width, sext.width);
            const double group_w = 28.0 + 12.0 + text_w;
            const double start_x = bx + std::max(0.0, (bw - group_w) / 2.0);
            const double badge_cx = start_x + 14.0;
            const double badge_cy = by + bh / 2.0;
            const double text_x = start_x + 40.0;
            cairo_set_source_rgba(cr, kGold[0], kGold[1], kGold[2], 0.92);
            cairo_new_path(cr);
            cairo_arc(cr, badge_cx, badge_cy, 14.0, 0.0, kTau);
            cairo_fill(cr);
            cairo_surface_t* glyph =
                panel_icon_surface(panel_node_icon(decision), 20, "#241a08");
            if (glyph != nullptr) {
                cairo_set_source_surface(cr, glyph, badge_cx - 10.0,
                                         badge_cy - 10.0);
                cairo_paint(cr);
            } else {
                std::string initial = "?";
                if (!node.label.empty()) {
                    unsigned char c = static_cast<unsigned char>(node.label[0]);
                    if (c >= 'a' && c <= 'z') {
                        c = static_cast<unsigned char>(c - 'a' + 'A');
                    }
                    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
                        initial = std::string(1, static_cast<char>(c));
                    }
                }
                cairo_set_font_size(cr, 12.0);
                cairo_text_extents_t iext{};
                cairo_text_extents(cr, initial.c_str(), &iext);
                cairo_set_source_rgba(cr, 0.13, 0.10, 0.04, 1.0);
                cairo_move_to(cr, badge_cx - iext.width / 2.0 - iext.x_bearing,
                              badge_cy - iext.height / 2.0 - iext.y_bearing);
                cairo_show_text(cr, initial.c_str());
            }

            const double label_cy =
                node.subtitle.empty() ? badge_cy : badge_cy - 8.0;
            cairo_set_source_rgba(cr, kInk[0], kInk[1], kInk[2], 1.0);
            cairo_move_to(cr, text_x - ext.x_bearing,
                          label_cy - ext.height / 2.0 - ext.y_bearing);
            cairo_show_text(cr, shown_label.c_str());
            if (!node.subtitle.empty()) {
                cairo_select_font_face(cr, "Google Sans Flex",
                                       CAIRO_FONT_SLANT_NORMAL,
                                       CAIRO_FONT_WEIGHT_NORMAL);
                shown_sub = fit_text(node.subtitle, text_avail, 11.5);
                cairo_set_source_rgba(cr, is_terminal ? 0.92 : 0.74,
                                      is_terminal ? 0.87 : 0.70,
                                      is_terminal ? 0.78 : 0.63, 1.0);
                cairo_move_to(cr, text_x - sext.x_bearing,
                              badge_cy + 14.0 - sext.height / 2.0 -
                                  sext.y_bearing);
                cairo_show_text(cr, shown_sub.c_str());
            }
        }
        cairo_select_font_face(cr, "Google Sans Flex", CAIRO_FONT_SLANT_NORMAL,
                               CAIRO_FONT_WEIGHT_NORMAL);
    }

    // Plain haloed edge text: legible on the plate without a chip.
    cairo_select_font_face(cr, "Google Sans Flex", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 12.0);
    for (const auto& label : edge_labels) {
        cairo_text_extents_t ext{};
        cairo_text_extents(cr, label.text.c_str(), &ext);
        double x = label.centered ? label.x - ext.width / 2.0 : label.x;
        // Keep the label inside the plate: band-turn labels sit at
        // the canvas edge and were clipped mid-word under density.
        if (ext.width <= width - 12.0) {
            x = std::clamp(x, 6.0, width - 6.0 - ext.width);
        }
        cairo_set_source_rgba(cr, 0.04, 0.04, 0.06, 0.95);
        const double halo[4][2] = {{-1.0, 0.0}, {1.0, 0.0},
                                   {0.0, -1.0}, {0.0, 1.0}};
        for (const auto& h : halo) {
            cairo_move_to(cr, x + h[0], label.y + h[1]);
            cairo_show_text(cr, label.text.c_str());
        }
        cairo_set_source_rgba(cr, kGold[0], kGold[1], kGold[2], 1.0);
        cairo_move_to(cr, x, label.y);
        cairo_show_text(cr, label.text.c_str());
    }
    cairo_select_font_face(cr, "Google Sans Flex", CAIRO_FONT_SLANT_NORMAL,
                           CAIRO_FONT_WEIGHT_NORMAL);
    cairo_set_font_size(cr, 13.0);

    if (skipped_nodes > 0) {
        // L-05: truncation is visible, never silent off-canvas loss.
        cairo_set_font_size(cr, 11.0);
        cairo_set_source_rgba(cr, kInk[0], kInk[1], kInk[2], 0.80);
        const std::string caption = "+" + std::to_string(skipped_nodes) +
                                    " more node(s) — diagram truncated for display";
        cairo_move_to(cr, 24.0, height - 10.0);
        cairo_show_text(cr, caption.c_str());
        cairo_set_font_size(cr, 12.0);
    }
}

// Decode with format allowlist + dimension gates BEFORE full rasterization:
// the pixbuf loader is fed in chunks and format/size are rejected as soon
// as the header is known, so a decompression bomb cannot allocate first.
GdkTexture* load_gated_texture(const std::vector<std::uint8_t>& bytes) {
    // Fail closed: undimensioned/unrecognized formats never reach a loader.
    const auto dims = services::companion::probe_panel_image_dimensions(bytes);
    if (!dims.has_value()) {
        g_warning("companion-panel: image format/dimensions not recognized — rejected");
        return nullptr;
    }
    const unsigned int width = dims->first;
    const unsigned int height = dims->second;
    if (width == 0 || height == 0 || width > kMaxImageDimension || height > kMaxImageDimension ||
        static_cast<unsigned long long>(width) * height > kMaxImagePixels) {
        g_warning("companion-panel: image dimensions %ux%u exceed panel limits", width, height);
        return nullptr;
    }
    GdkPixbufLoader* loader = gdk_pixbuf_loader_new();
    bool rejected = false;
    bool format_checked = false;
    std::size_t offset = 0;
    while (offset < bytes.size() && !rejected) {
        const std::size_t n = std::min<std::size_t>(8192, bytes.size() - offset);
        GError* error = nullptr;
        if (gdk_pixbuf_loader_write(loader, bytes.data() + offset, n, &error) == FALSE) {
            if (error != nullptr) {
                g_error_free(error);
            }
            rejected = true;
            break;
        }
        offset += n;
        if (!format_checked) {
            if (GdkPixbufFormat* format = gdk_pixbuf_loader_get_format(loader)) {
                format_checked = true;
                if (!raster_format_allowed(gdk_pixbuf_format_get_name(format))) {
                    rejected = true;
                }
            }
        }
    }
    GdkTexture* texture = nullptr;
    if (!rejected && gdk_pixbuf_loader_close(loader, nullptr) != FALSE) {
        if (GdkPixbuf* pixbuf = gdk_pixbuf_loader_get_pixbuf(loader)) {
            // Defense in depth: re-check decoded dimensions before re-encode.
            const int pw = gdk_pixbuf_get_width(pixbuf);
            const int ph = gdk_pixbuf_get_height(pixbuf);
            const bool decoded_ok = pw > 0 && ph > 0 &&
                                    static_cast<unsigned int>(pw) <= kMaxImageDimension &&
                                    static_cast<unsigned int>(ph) <= kMaxImageDimension &&
                                    static_cast<unsigned long long>(pw) * ph <=
                                        static_cast<unsigned long long>(kMaxImagePixels);
            gchar* png = nullptr;
            gsize png_len = 0;
            if (decoded_ok &&
                gdk_pixbuf_save_to_buffer(pixbuf, &png, &png_len, "png", nullptr, nullptr) != FALSE) {
                GBytes* png_bytes = g_bytes_new(png, png_len);
                g_free(png);
                GError* error = nullptr;
                texture = gdk_texture_new_from_bytes(png_bytes, &error);
                g_bytes_unref(png_bytes);
                if (texture == nullptr && error != nullptr) {
                    g_warning("companion-panel: image decode failed: %s", error->message);
                    g_error_free(error);
                }
            }
        }
    }
    g_object_unref(loader);
    return texture;
}

std::optional<std::vector<std::uint8_t>> read_capped_file(const std::string& path) {
    // Sink-side confinement (defense in depth vs the parser): canonicalize
    // with realpath (symlinks resolved), require a regular file under
    // $HOME, then read with a hard byte cap. FIFO/device paths can
    // neither block nor escape.
    char* resolved = realpath(path.c_str(), nullptr);
    if (resolved == nullptr) {
        return std::nullopt;
    }
    const std::string canonical(resolved);
    std::free(resolved);
    const char* home_env = std::getenv("HOME");
    if (home_env == nullptr || home_env[0] == '\0') {
        return std::nullopt;
    }
    char* home_resolved = realpath(home_env, nullptr);
    if (home_resolved == nullptr) {
        return std::nullopt;
    }
    const std::string home(home_resolved);
    std::free(home_resolved);
    if (canonical != home && !canonical.starts_with(home + "/")) {
        return std::nullopt;
    }
    // L-07: open first (O_NOFOLLOW so a swapped symlink cannot
    // redirect the read), then fstat the FD — the file type/size
    // verdict and the bytes read come from the same open. The old
    // stat()-then-g_file_read() pair had a TOCTOU window where a
    // symlink/FIFO swap defeated S_ISREG, and the blocking read had
    // no deadline (a swapped FIFO could hang the UI thread).
    // O_NONBLOCK makes even the open of a FIFO return immediately
    // for fstat to reject.
    const int fd = ::open(canonical.c_str(),
                          O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        return std::nullopt;
    }
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        static_cast<std::size_t>(st.st_size) > kMaxImageFileBytes) {
        ::close(fd);
        return std::nullopt;
    }
    std::vector<std::uint8_t> out;
    std::uint8_t chunk[8192];
    bool overflow = false;
    bool failed = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!overflow && !failed) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            failed = true;
            break;
        }
        pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLIN;
        const int wait_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
        int ready = 0;
        do {
            ready = ::poll(&pfd, 1, wait_ms);
        } while (ready < 0 && errno == EINTR);
        if (ready <= 0) {
            failed = true; // deadline or poll error: never hang the UI
            break;
        }
        const ssize_t n = ::read(fd, chunk, sizeof(chunk));
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            failed = true;
            break;
        }
        if (n == 0) {
            break;
        }
        if (out.size() + static_cast<std::size_t>(n) > kMaxImageFileBytes) {
            overflow = true;
            break;
        }
        out.insert(out.end(), chunk, chunk + n);
    }
    ::close(fd);
    if (overflow || failed) {
        return std::nullopt;
    }
    return out;
}

} // namespace

CompanionPanel::CompanionPanel(GtkApplication* application, int monitor_index)
    : application_(application), monitor_index_(monitor_index) {
    build_window();
}

CompanionPanel::~CompanionPanel() {
    if (render_idle_source_ != 0) {
        g_source_remove(render_idle_source_);
        render_idle_source_ = 0;
    }
    render_queued_ = false;
    for (auto& [key, texture] : texture_cache_) {
        (void)key;
        g_object_unref(texture);
    }
    texture_cache_.clear();
    if (window_ != nullptr) {
        gtk_window_destroy(GTK_WINDOW(window_));
        window_ = nullptr;
    }
}

void CompanionPanel::build_window() {
    window_ = gtk_application_window_new(application_);
    gtk_window_set_decorated(GTK_WINDOW(window_), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(window_), FALSE);
    gtk_window_set_title(GTK_WINDOW(window_), "Acclorite Panel");
    gtk_widget_add_css_class(window_, "realmheart-companion-panel-window");
    gtk_window_set_default_size(GTK_WINDOW(window_), 760, 560);

    LayerSurfaceSpec spec;
    spec.surface_namespace = "realmheart-companion-panel";
    spec.layer = LayerSurfaceLevel::Overlay;
    spec.keyboard_mode = LayerKeyboardMode::OnDemand;
    spec.anchor_left = true;
    spec.anchor_right = false;
    spec.anchor_top = true;
    spec.anchor_bottom = false;
    spec.margin_left = 180;
    spec.margin_right = 180;
    spec.margin_top = 140;
    spec.margin_bottom = 140;
    spec.monitor_index = monitor_index_;
    apply_layer_surface(GTK_WINDOW(window_), spec);
    if (GdkDisplay* display = gdk_display_get_default()) {
        GListModel* monitors = gdk_display_get_monitors(display);
        const guint count = g_list_model_get_n_items(monitors);
        if (count > 0) {
            const guint index =
                std::clamp(monitor_index_, 0, static_cast<int>(count) - 1);
            if (auto* monitor = GDK_MONITOR(g_list_model_get_item(
                    monitors, static_cast<guint>(index)))) {
                GdkRectangle geo{};
                gdk_monitor_get_geometry(monitor, &geo);
                if (geo.width > 0 && geo.height > 0) {
                    monitor_w_ = geo.width;
                    monitor_h_ = geo.height;
                }
                g_object_unref(monitor);
            }
        }
    }
    panel_w_ = 960;
    panel_h_ = 560;
    panel_x_ = std::clamp((monitor_w_ - panel_w_) / 2, 0,
                          std::max(0, monitor_w_ - panel_w_));
    panel_y_ = std::clamp(140, 0, std::max(0, monitor_h_ - panel_h_));
    apply_panel_geometry();

    auto* outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_add_css_class(outer, "realmheart-companion-panel-frame");
    gtk_widget_set_margin_start(outer, 8);
    gtk_widget_set_margin_end(outer, 8);
    gtk_widget_set_margin_top(outer, 8);
    gtk_widget_set_margin_bottom(outer, 8);

    auto* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    title_label_ = gtk_label_new("");
    gtk_widget_add_css_class(title_label_, "realmheart-companion-panel-title");
    gtk_label_set_xalign(GTK_LABEL(title_label_), 0.0f);
    gtk_widget_set_hexpand(title_label_, TRUE);
    auto* close_button = gtk_button_new();
    auto* close_icon = gtk_image_new_from_icon_name("window-close-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(close_icon), 16);
    gtk_button_set_child(GTK_BUTTON(close_button), close_icon);
    gtk_widget_add_css_class(close_button, "realmheart-companion-panel-close");
    g_signal_connect(close_button, "clicked", G_CALLBACK(on_close_clicked), this);
    auto* collapse_button = gtk_button_new();
    auto* collapse_glyph = gtk_label_new("\u25c6");
    gtk_widget_add_css_class(collapse_glyph, "realmheart-companion-panel-collapse-glyph");
    gtk_button_set_child(GTK_BUTTON(collapse_button), collapse_glyph);
    gtk_widget_add_css_class(collapse_button, "realmheart-companion-panel-close");
    gtk_widget_set_tooltip_text(collapse_button, "Collapse to dot (or double-click the title)");
    g_signal_connect(collapse_button, "clicked",
                     G_CALLBACK(on_collapse_clicked), this);
    gtk_box_append(GTK_BOX(header), title_label_);
    gtk_box_append(GTK_BOX(header), collapse_button);
    gtk_box_append(GTK_BOX(header), close_button);
    auto* title_click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(title_click), GDK_BUTTON_PRIMARY);
    g_signal_connect(title_click, "pressed", G_CALLBACK(on_title_pressed), this);
    gtk_widget_add_controller(title_label_, GTK_EVENT_CONTROLLER(title_click));
    // GestureDrag grabs the pointer (motion controllers starve when
    // the pointer outruns the widget — measured 771px jumps, 12-16).
    auto* header_drag = gtk_gesture_drag_new();
    g_signal_connect(header_drag, "drag-begin",
                     G_CALLBACK(on_header_drag_begin), this);
    g_signal_connect(header_drag, "drag-update",
                     G_CALLBACK(on_header_drag_update), this);
    gtk_widget_add_controller(header, GTK_EVENT_CONTROLLER(header_drag));
    gtk_widget_set_cursor_from_name(header, "grab");
    gtk_box_append(GTK_BOX(outer), header);

    auto* scrolled = gtk_scrolled_window_new();
    scrolled_ = scrolled;
    gtk_widget_add_css_class(scrolled, "realmheart-companion-panel-scroll");
    // Horizontal scrolling is banned in the panel (owner 12-16):
    // wide content wraps or clips vertically instead. Vertical scrolls.
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scrolled, TRUE);
    text_view_ = GTK_TEXT_VIEW(gtk_text_view_new());
    gtk_widget_add_css_class(GTK_WIDGET(text_view_), "realmheart-companion-panel-text");
    gtk_widget_add_css_class(GTK_WIDGET(text_view_), "realmheart-companion-panel-body-view");
    // The text view's buffer-driven minimum height floors the whole
    // window (content height at min width) and fights corner-height
    // resizing. The scrolled viewport governs instead: min height 0.
    gtk_widget_set_size_request(GTK_WIDGET(text_view_), -1, 0);
    gtk_scrolled_window_set_propagate_natural_height(
        GTK_SCROLLED_WINDOW(scrolled), FALSE);
    gtk_scrolled_window_set_propagate_natural_width(
        GTK_SCROLLED_WINDOW(scrolled), FALSE);
    gtk_text_view_set_editable(text_view_, FALSE);
    gtk_text_view_set_cursor_visible(text_view_, FALSE);
    gtk_text_view_set_wrap_mode(text_view_, GTK_WRAP_WORD_CHAR);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled), GTK_WIDGET(text_view_));
    gtk_box_append(GTK_BOX(outer), scrolled);

    // Centred column: outer fills the anchored surface, inner box takes a
    // bounded width in the middle (same pattern as the home widget).
    auto* column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(column, TRUE);
    gtk_widget_set_vexpand(column, TRUE);
    gtk_box_append(GTK_BOX(column), outer);
    column_ = column;
    auto* overlay = GTK_OVERLAY(gtk_overlay_new());
    panel_root_ = GTK_WIDGET(overlay);
    // Show/hide animation lives here: the column unfolds from the top
    // edge (pill -> strip -> panel, the home widget's reveal grammar)
    // instead of popping in. The clip keeps the column at final
    // geometry throughout (progress never participates in layout).
    // Opening unfurl lengthened 380ms -> 620ms (owner 2027-01-02): at
    // 380ms the pill->strip->panel morph completed before it registered
    // visually ("appears abruptly"). 620ms lets the pill arrive, widen,
    // and unfurl read as a deliberate animation; closing 280 -> 360ms
    // keeps the pair balanced.
    reveal_clip_ = realmheart_vertical_reveal_clip_new(column, 620, 360, 26);
    // NOTE: signal handlers receive (instance, user_data) — the
    // instance must be skipped, or `this` ends up being the clip.
    g_signal_connect(reveal_clip_, "concealed",
                     G_CALLBACK(+[](GtkWidget* /*instance*/, gpointer data) {
                         static_cast<CompanionPanel*>(data)->on_reveal_concealed();
                     }),
                     this);
    gtk_overlay_set_child(overlay, reveal_clip_);
    // Collapsed dot: gold-ringed circle, draggable, click/drag-end restores.
    dot_box_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(dot_box_, "realmheart-companion-panel-dot-box");
    gtk_widget_set_halign(dot_box_, GTK_ALIGN_START);
    gtk_widget_set_valign(dot_box_, GTK_ALIGN_START);
    gtk_widget_set_size_request(dot_box_, 44, 44);
    auto* dot_glyph = gtk_label_new("\u25c6");
    gtk_widget_add_css_class(dot_glyph, "realmheart-companion-panel-dot-glyph");
    gtk_widget_set_halign(dot_glyph, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(dot_glyph, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(dot_glyph, TRUE);
    gtk_widget_set_vexpand(dot_glyph, TRUE);
    gtk_box_append(GTK_BOX(dot_box_), dot_glyph);
    gtk_widget_set_visible(dot_box_, FALSE);
    gtk_widget_set_cursor_from_name(dot_box_, "grab");
    auto* dot_drag = gtk_gesture_drag_new();
    g_signal_connect(dot_drag, "drag-begin",
                     G_CALLBACK(on_header_drag_begin), this);
    g_signal_connect(dot_drag, "drag-update",
                     G_CALLBACK(on_header_drag_update), this);
    g_signal_connect(dot_drag, "drag-end", G_CALLBACK(on_dot_drag_end), this);
    gtk_widget_add_controller(dot_box_, GTK_EVENT_CONTROLLER(dot_drag));
    // Morph outline sits above the column but below the dot so the dot's
    // glyph lands on top of the shrinking frame.
    morph_area_ = gtk_drawing_area_new();
    gtk_widget_set_can_target(morph_area_, FALSE);
    gtk_widget_set_visible(morph_area_, FALSE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(morph_area_),
                                  on_morph_draw, this, nullptr);
    gtk_overlay_add_overlay(overlay, morph_area_);
    gtk_overlay_add_overlay(overlay, dot_box_);
    struct CornerSpec {
        int corner;
        GtkAlign halign;
        GtkAlign valign;
        const char* cursor;
    };
    const CornerSpec corners[] = {
        {0, GTK_ALIGN_START, GTK_ALIGN_START, "nwse-resize"},
        {1, GTK_ALIGN_END, GTK_ALIGN_START, "nesw-resize"},
        {2, GTK_ALIGN_START, GTK_ALIGN_END, "nesw-resize"},
        {3, GTK_ALIGN_END, GTK_ALIGN_END, "nwse-resize"},
    };
    for (const CornerSpec& c : corners) {
        auto* handle = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(handle, "realmheart-companion-panel-resize");
        gtk_widget_set_size_request(handle, 18, 18);
        gtk_widget_set_halign(handle, c.halign);
        gtk_widget_set_valign(handle, c.valign);
        gtk_widget_set_cursor_from_name(handle, c.cursor);
        auto* drag = gtk_gesture_drag_new();
        g_object_set_data(G_OBJECT(handle), "corner",
                          GINT_TO_POINTER(c.corner));
        g_signal_connect(drag, "drag-begin", G_CALLBACK(on_corner_drag_begin),
                         this);
        g_signal_connect(drag, "drag-update",
                         G_CALLBACK(on_corner_drag_update), this);
        gtk_widget_add_controller(handle, GTK_EVENT_CONTROLLER(drag));
        handles_.push_back(handle);
        gtk_overlay_add_overlay(overlay, handle);
    }
    gtk_window_set_child(GTK_WINDOW(window_), GTK_WIDGET(overlay));

    g_signal_connect(window_, "close-request", G_CALLBACK(on_close_request), this);
    g_signal_connect(window_, "destroy", G_CALLBACK(on_destroy), this);

    auto* keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key_pressed), this);
    gtk_widget_add_controller(window_, keys);
    add_link_click_gesture(GTK_WIDGET(text_view_));
}

bool CompanionPanel::visible() const {
    return window_ != nullptr && gtk_widget_get_mapped(window_) != FALSE;
}

void CompanionPanel::hide() {
    if (window_ == nullptr) {
        return;
    }
    if (collapsed_ || collapse_phase_ != 0) {
        // Dot state (or mid-morph): settle instantly, no fade.
        cancel_show_animation();
        if (collapse_phase_ != 0) {
            settle_collapse();
        }
        gtk_widget_set_visible(window_, FALSE);
        return;
    }
    begin_hide_animation();
}

void CompanionPanel::show_document(const PanelDocument& document, const std::string& title) {
    if (window_ == nullptr) {
        build_window();
    }
    last_document_ = document;
    const std::string effective_title = !title.empty() ? title : document.title;
    gtk_label_set_markup(
        GTK_LABEL(title_label_),
        services::companion::panel_md_to_pango_markup(effective_title).c_str());
    // Present FIRST, render on idle (owner-hit 2027-01-02): rendering
    // synchronously before presenting made large documents (six-image
    // news briefings) blow the companion socket's 5s reply deadline --
    // the agent saw timeouts, retried identical calls, and fell back
    // to popping the widget with alerts while the panel stayed empty.
    // The window shell maps immediately; content fills in on idle.
    if (collapsed_) {
        // Dot state: present as-is; expanding is the collapse morph's
        // job, not the show animation's.
        cancel_show_animation();
        gtk_window_present(GTK_WINDOW(window_));
    } else {
        // Present with the clip still concealed; the unfurl starts
        // only AFTER the deferred render completes (below). Starting
        // it now made the pill flash and then jump straight to the
        // finished panel: the render blocks the main thread, and the
        // next frame-clock tick after unblocking sees the whole
        // duration elapsed and snaps to progress 1 (owner-hit
        // 2027-01-02). A concealed window maps invisibly, so the
        // delay reads as the surface arriving, promptly followed by
        // the full smooth unfurl of finished content.
        hide_pending_ = false;
        gtk_window_present(GTK_WINDOW(window_));
    }
    if (!render_queued_) {
        render_queued_ = true;
        // Timeout (not idle): idle sources starve under live-epoch
        // audio timers, leaving a presented-but-blank panel.
        render_idle_source_ = g_timeout_add(50,
            [](gpointer data) -> gboolean {
                auto* self = static_cast<CompanionPanel*>(data);
                self->render_idle_source_ = 0;
                self->render_queued_ = false;
                if (self->window_ != nullptr) {
                    self->render(self->last_document_);
                    // Content ready: now play the opening unfurl from
                    // concealed (no-op if already revealed/a re-show
                    // content swap while the panel is up).
                    if (!self->collapsed_ &&
                        realmheart_vertical_reveal_clip_is_concealed(
                            REALMHEART_VERTICAL_REVEAL_CLIP(self->reveal_clip_))) {
                        self->begin_show_animation();
                    }
                }
                return G_SOURCE_REMOVE;
            },
            this);
    }
}

void CompanionPanel::cancel_show_animation() {
    hide_pending_ = false;
    if (reveal_clip_ != nullptr) {
        realmheart_vertical_reveal_clip_set_revealed_immediately(
            REALMHEART_VERTICAL_REVEAL_CLIP(reveal_clip_), TRUE);
    }
    if (morph_area_ != nullptr) {
        gtk_widget_set_visible(morph_area_, FALSE);
    }
    if (column_ != nullptr) {
        gtk_widget_set_opacity(column_, 1.0);
    }
    if (window_ != nullptr) {
        gtk_widget_set_opacity(window_, 1.0);
    }
}

void CompanionPanel::begin_show_animation() {
    if (window_ == nullptr) {
        return;
    }
    hide_pending_ = false;
    if (column_ != nullptr) {
        gtk_widget_set_opacity(column_, 1.0);
    }
    gtk_widget_set_opacity(window_, 1.0);
    if (reveal_clip_ != nullptr) {
        realmheart_vertical_reveal_clip_set_revealed(
            REALMHEART_VERTICAL_REVEAL_CLIP(reveal_clip_), TRUE);
    }
}

void CompanionPanel::begin_hide_animation() {
    if (window_ == nullptr) {
        return;
    }
    if (reveal_clip_ == nullptr) {
        gtk_widget_set_visible(window_, FALSE);
        return;
    }
    hide_pending_ = true;
    realmheart_vertical_reveal_clip_set_revealed(
        REALMHEART_VERTICAL_REVEAL_CLIP(reveal_clip_), FALSE);
    // If the clip was already concealed, set_revealed emitted
    // "concealed" synchronously and on_reveal_concealed already hid
    // the window; nothing left to do here.
}

void CompanionPanel::on_reveal_concealed() {
    if (!hide_pending_ || window_ == nullptr) {
        return;
    }
    hide_pending_ = false;
    gtk_widget_set_visible(window_, FALSE);
}

void CompanionPanel::insert_runs(GtkTextBuffer* buffer, GtkTextIter* iter,
                                 const std::vector<PanelRun>& runs) {
    if (tag_table_ == nullptr) {
        tag_table_ = gtk_text_buffer_get_tag_table(buffer);
    }
    insert_runs_into(buffer, iter, tag_table_, runs, &link_tags_);
}

GtkWidget* CompanionPanel::make_image_widget(const PanelImage& image) {
    // Outer row claims the full width; the framed image is centred inside
    // it so local and remote images share one deterministic placement.
    auto* outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(outer, TRUE);
    gtk_widget_set_size_request(outer, std::max(320, panel_w_ - 92), -1);
    auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_add_css_class(box, "realmheart-companion-panel-image");
    gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
    const int frame_w = std::min(680, std::max(360, panel_w_ - 200));
    gtk_widget_set_size_request(box, frame_w, -1);
    gtk_box_append(GTK_BOX(outer), box);
    GtkWidget* status = nullptr;
    GtkPicture* picture = GTK_PICTURE(gtk_picture_new());
    gtk_picture_set_can_shrink(picture, TRUE);
    gtk_picture_set_content_fit(picture, GTK_CONTENT_FIT_CONTAIN);
    gtk_widget_set_halign(GTK_WIDGET(picture), GTK_ALIGN_CENTER);
    bool loaded = false;
    std::string cache_key;
    if (!image.remote_url.empty()) {
        cache_key = "url:" + image.remote_url;
    } else if (!image.bytes.empty()) {
        std::uint64_t hash = 1469598103934665603ULL;
        for (const std::uint8_t byte : image.bytes) {
            hash ^= byte;
            hash *= 1099511628211ULL;
        }
        cache_key = "data:" + std::to_string(image.bytes.size()) + ":" + std::to_string(hash);
    } else if (!image.path.empty()) {
        cache_key = "file:" + image.path;
    }
    GdkTexture* texture = nullptr;
    if (!cache_key.empty()) {
        if (const auto cached = texture_cache_.find(cache_key); cached != texture_cache_.end()) {
            texture = cached->second;
        }
    }
    if (texture == nullptr) {
        std::vector<std::uint8_t> bytes = image.bytes;
        if (bytes.empty() && !image.path.empty()) {
            if (auto file_bytes = read_capped_file(image.path)) {
                bytes = std::move(*file_bytes);
            }
        }
        if (!bytes.empty()) {
            texture = load_gated_texture(bytes);
            if (texture != nullptr && !cache_key.empty()) {
                if (texture_cache_.size() >= 8) {
                    for (auto& [key, owned] : texture_cache_) {
                        (void)key;
                        g_object_unref(owned);
                    }
                    texture_cache_.clear();
                }
                texture_cache_.emplace(cache_key, texture); // cache owns this ref
            }
        }
    }
    if (texture == nullptr && !image.remote_url.empty()) {
        // Bounded async remote fetch (owner 12-13w): disk cache keyed
        // by URL hash; arrival is re-gated by the dimension probe, so
        // a bad payload degrades to the alt caption. The generation
        // guard drops arrivals from superseded renders.
        const char* state_dir = g_get_user_state_dir();
        std::string dest;
        if (state_dir != nullptr) {
            GChecksum* sum = g_checksum_new(G_CHECKSUM_SHA256);
            g_checksum_update(
                sum, reinterpret_cast<const guchar*>(image.remote_url.data()),
                static_cast<gssize>(image.remote_url.size()));
            const char* hex = g_checksum_get_string(sum);
            dest = std::string(state_dir) +
                   "/realmheart/companion/panel-images/" +
                   (hex != nullptr ? hex : "") + ".img";
            g_checksum_free(sum);
        }
        if (!dest.empty() && std::filesystem::is_regular_file(dest)) {
            if (auto file_bytes = read_capped_file(dest)) {
                texture = load_gated_texture(*file_bytes);
            }
            if (texture != nullptr && !cache_key.empty()) {
                if (texture_cache_.size() >= 8) {
                    for (auto& [key, owned] : texture_cache_) {
                        (void)key;
                        g_object_unref(owned);
                    }
                    texture_cache_.clear();
                }
                texture_cache_.emplace(cache_key, texture);
            }
        }
        if (texture == nullptr && !dest.empty()) {
            status = gtk_label_new("Fetching image…");
            gtk_widget_add_css_class(
                status, "realmheart-companion-panel-image-status");
            gtk_box_append(GTK_BOX(box), status);
            struct RemoteImageRequest {
                std::string dest;
                GtkPicture* picture = nullptr;
                GtkWidget* status = nullptr;
                CompanionPanel* panel = nullptr;
                std::uint64_t generation = 0;
                std::vector<std::uint8_t> bytes;
            };
            auto* request = new RemoteImageRequest{
                dest, picture, status, this, render_generation_, {}};
            g_object_ref(picture);
            g_object_ref(status);
            const std::string url = image.remote_url;
            std::thread([request, url]() {
                std::error_code ec;
                std::filesystem::create_directories(
                    std::filesystem::path(request->dest).parent_path(), ec);
                auto fetcher =
                    services::companion::default_voice_fetcher(nullptr);
                std::string error;
                if (fetcher(url, request->dest, 10, 8ull * 1024 * 1024, error)) {
                    if (auto file_bytes = read_capped_file(request->dest)) {
                        request->bytes = std::move(*file_bytes);
                    }
                }
                g_timeout_add(0,
                    +[](gpointer data) -> gboolean {
                        auto* req = static_cast<RemoteImageRequest*>(data);
                        bool shown = false;
                        if (req->panel != nullptr &&
                            req->panel->render_generation_ == req->generation &&
                            !req->bytes.empty()) {
                            if (GdkTexture* tex =
                                    load_gated_texture(req->bytes)) {
                                gtk_picture_set_paintable(
                                    req->picture, GDK_PAINTABLE(tex));
                                gtk_widget_set_visible(
                                    GTK_WIDGET(req->picture), TRUE);
                                g_object_unref(tex);
                                shown = true;
                            }
                        }
                        if (req->status != nullptr) {
                            if (shown) {
                                gtk_widget_set_visible(req->status, FALSE);
                            } else {
                                gtk_label_set_text(
                                    GTK_LABEL(req->status),
                                    "Image unavailable — showing alt text");
                            }
                            g_object_unref(req->status);
                        }
                        g_object_unref(req->picture);
                        delete req;
                        return G_SOURCE_REMOVE;
                    },
                    request);
            }).detach();
        }
    }
    if (texture != nullptr) {
        gtk_picture_set_paintable(picture, GDK_PAINTABLE(texture));
        loaded = true;
    }
    gtk_widget_set_size_request(GTK_WIDGET(picture),
                                std::max(320, frame_w - 16), 360);
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(picture));
    if (!image.alt.empty()) {
        auto* caption_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 7);
        gtk_widget_set_halign(caption_row, GTK_ALIGN_CENTER);
        auto icon = panel_element_icon_widget(PanelBlockKind::Image, 13);
        if (icon.has_value()) {
            gtk_widget_set_valign(icon->widget(), GTK_ALIGN_CENTER);
            gtk_box_append(GTK_BOX(caption_row), icon->widget());
        }
        auto* caption = gtk_label_new(image.alt.c_str());
        gtk_widget_add_css_class(caption,
                                 "realmheart-companion-panel-image-caption");
        gtk_label_set_wrap(GTK_LABEL(caption), TRUE);
        gtk_label_set_max_width_chars(GTK_LABEL(caption), 72);
        gtk_box_append(GTK_BOX(caption_row), caption);
        gtk_box_append(GTK_BOX(box), caption_row);
    }
    if (!loaded) {
        gtk_widget_set_visible(GTK_WIDGET(picture), FALSE);
    }
    return outer;
}

int CompanionPanel::cards_per_row() const {
    // 240px per card slot: 960px default panel -> 4 across (owner cap).
    return std::clamp(panel_w_ / 240, 1, 12);
}

GtkWidget* CompanionPanel::make_card_row(
    const std::vector<PanelBlock>& blocks, std::size_t begin, std::size_t end) {
    auto* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(row, "realmheart-companion-panel-card-row");
    // The row must claim the full text-view width; otherwise it
    // shrink-wraps to natural card widths and never stretches.
    gtk_widget_set_hexpand(row, TRUE);
    const std::size_t count = end - begin;
    const std::size_t per_row =
        static_cast<std::size_t>(std::max(1, rendered_per_row_));
    const bool partial = count < per_row;
    const int row_width = std::max(280, panel_w_ - 92);
    const int slot =
        (row_width - 12 * static_cast<int>(per_row - 1)) /
        static_cast<int>(per_row);
    GtkWidget* spacer_l = nullptr;
    GtkWidget* spacer_r = nullptr;
    if (partial) {
        // Deterministic centring: spacer widths computed from the
        // known group width (hexpand sharing proved erratic).
        spacer_l = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_box_append(GTK_BOX(row), spacer_l);
    }
    std::vector<GtkWidget*> cards;
    for (std::size_t i = begin; i < end; ++i) {
        GtkWidget* card = make_card_widget(blocks[i]);
        // Cards hug their own content instead of stretching to the
        // tallest sibling: equal-height rows left dead space under
        // short cards (owner 12-19 card pass).
        gtk_widget_set_valign(card, GTK_ALIGN_START);
        cards.push_back(card);
        if (partial) {
            // Overflow row: same slot size as the full row, group
            // centred by computed spacers (owner 12-15/16).
            gtk_widget_set_size_request(card, std::max(160, slot), -1);
        } else {
            gtk_widget_set_hexpand(card, TRUE);
        }
        gtk_box_append(GTK_BOX(row), card);
    }
    if (partial) {
        spacer_r = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_box_append(GTK_BOX(row), spacer_r);
    }
    gtk_widget_set_size_request(
        row, std::max(280, panel_w_ - 92), -1);
    width_rows_.push_back(TrackedRow{row, cards, partial, spacer_l, spacer_r});
    return row;
}

GtkWidget* CompanionPanel::make_card_solo_row(const PanelBlock& block) {
    auto* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(row, "realmheart-companion-panel-card-row");
    gtk_widget_set_hexpand(row, TRUE);
    GtkWidget* card = make_card_widget(block);
    gtk_widget_set_hexpand(card, TRUE);
    gtk_box_append(GTK_BOX(row), card);
    gtk_widget_set_size_request(row, std::max(280, panel_w_ - 92), -1);
    width_rows_.push_back(
        TrackedRow{row, {card}, false, nullptr, nullptr, true});
    return row;
}

GtkWidget* CompanionPanel::make_code_widget(const PanelBlock& block) {
    // Icon inline with the first code line (top-aligned), not on its
    // own row: a lone glyph above the text read as a stray mark and
    // cost a full line of height.
    auto* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_add_css_class(box, "realmheart-companion-panel-code");
    auto icon = panel_element_icon_widget(PanelBlockKind::CodeBlock, 15);
    if (icon.has_value()) {
        gtk_widget_set_valign(icon->widget(), GTK_ALIGN_START);
        gtk_box_append(GTK_BOX(box), icon->widget());
    }
    auto* label = gtk_label_new(block.code.c_str());
    gtk_widget_add_css_class(label, "realmheart-companion-panel-code-text");
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    gtk_widget_set_hexpand(label, TRUE);
    gtk_box_append(GTK_BOX(box), label);
    // Tiny icon-only copy button, top-right of the block (owner
    // review): copies the verbatim code text to the clipboard and
    // swaps to a checkmark as the only feedback. The code block is
    // immutable per render, so the checkmark staying is honest.
    auto* copy_button = gtk_button_new();
    gtk_widget_add_css_class(copy_button,
                             "realmheart-companion-panel-code-copy");
    gtk_widget_set_valign(copy_button, GTK_ALIGN_START);
    gtk_widget_set_tooltip_text(copy_button, "Copy");
    auto* copy_icon =
        new realmheart::ui::bar::widgets::ThemedSvgIcon(
            "Realmheart-Icons/companion-copy.svg", 13);
    gtk_button_set_child(GTK_BUTTON(copy_button), copy_icon->widget());
    g_object_set_data_full(
        G_OBJECT(copy_button), "realmheart-panel-code-copy-icon", copy_icon,
        +[](gpointer value) {
            delete static_cast<realmheart::ui::bar::widgets::ThemedSvgIcon*>(
                value);
        });
    auto* code_text = new std::string(block.code);
    g_object_set_data_full(
        G_OBJECT(copy_button), "realmheart-panel-code-text", code_text,
        +[](gpointer value) {
            delete static_cast<std::string*>(value);
        });
    g_signal_connect(
        copy_button, "clicked",
        G_CALLBACK(+[](GtkButton* button, gpointer /*data*/) {
            const auto* text = static_cast<const std::string*>(
                g_object_get_data(G_OBJECT(button),
                                  "realmheart-panel-code-text"));
            auto* icon =
                static_cast<realmheart::ui::bar::widgets::ThemedSvgIcon*>(
                    g_object_get_data(G_OBJECT(button),
                                      "realmheart-panel-code-copy-icon"));
            GdkDisplay* display = gdk_display_get_default();
            if (display != nullptr && text != nullptr) {
                GdkClipboard* clipboard = gdk_display_get_clipboard(display);
                if (clipboard != nullptr) {
                    gdk_clipboard_set_text(clipboard, text->c_str());
                }
            }
            if (icon != nullptr) {
                icon->set_icon("Realmheart-Icons/checkmark.svg");
            }
            gtk_widget_set_tooltip_text(GTK_WIDGET(button), "Copied");
        }),
        nullptr);
    gtk_box_append(GTK_BOX(box), copy_button);
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_size_request(box, std::max(280, panel_w_ - 92), -1);
    width_rows_.push_back(TrackedRow{box, {}, false, nullptr, nullptr});
    return box;
}

GtkWidget* CompanionPanel::make_card_widget(
    const services::companion::PanelBlock& block) {
    auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(box, "realmheart-companion-panel-card");
    if (!block.card_title.empty()) {
        auto* head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 9);
        // Fixed card-element icon (panel_element_icon): the card title
        // is arbitrary data and must not select the glyph.
        auto mark = panel_element_icon_widget(PanelBlockKind::Card, 16);
        if (mark.has_value()) {
            gtk_widget_set_valign(mark->widget(), GTK_ALIGN_CENTER);
            gtk_box_append(GTK_BOX(head), mark->widget());
        }
        auto* title = gtk_label_new(nullptr);
        gtk_label_set_markup(
            GTK_LABEL(title),
            services::companion::panel_md_to_pango_markup(block.card_title)
                .c_str());
        gtk_widget_add_css_class(title, "realmheart-companion-panel-card-title");
        gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(title), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(title), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_max_width_chars(GTK_LABEL(title), 500);
        gtk_widget_set_hexpand(title, TRUE);
        gtk_box_append(GTK_BOX(head), title);
        gtk_box_append(GTK_BOX(box), head);
        if (!block.runs.empty()) {
            // Engraved hairline under the title, fading to the right.
            auto* rule = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
            gtk_widget_add_css_class(rule,
                                     "realmheart-companion-panel-card-rule");
            gtk_widget_set_size_request(rule, -1, 1);
            gtk_box_append(GTK_BOX(box), rule);
        }
    }
    if (!block.runs.empty()) {
        std::string body;
        for (const auto& run : block.runs) {
            body += run.text;
        }
        if (body.size() > 6000) { // safety valve; graduation handles sane cases
            body.resize(6000);
            body += "\u2026";
        }
        auto* label = gtk_label_new(body.c_str());
        gtk_widget_add_css_class(label, "realmheart-companion-panel-card-body");
        gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(label), TRUE);
        // WORD_CHAR: an unbreakable monster word breaks mid-word
        // instead of forcing the card past its slot (stress 12-16).
        gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_max_width_chars(GTK_LABEL(label), 500);
        gtk_box_append(GTK_BOX(box), label);
    }
    return box;
}

GtkWidget* CompanionPanel::make_table_widget(const PanelBlock& block) {
    // No lone icon row above the grid: a table carries no title text,
    // so a single small glyph floating over the header cell read as a
    // stray mark (owner review). The header row speaks for itself.
    auto* grid = gtk_grid_new();
    // 3px seams: cells read as joined blocks over the container tint.
    gtk_grid_set_row_spacing(GTK_GRID(grid), 3);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 3);
    gtk_grid_set_column_homogeneous(GTK_GRID(grid), FALSE);
    const int table_width = std::max(280, panel_w_ - 92);
    gtk_widget_add_css_class(grid, "realmheart-companion-panel-table");
    // Full-width row tracked like card rows (anchors allocate natural
    // width otherwise, leaving tables stranded at the left edge).
    gtk_widget_set_hexpand(grid, TRUE);
    gtk_widget_set_size_request(grid, std::max(280, panel_w_ - 92), -1);
    width_rows_.push_back(TrackedRow{grid, {}, false, nullptr, nullptr});
    // Numeric columns right-align (owner 12-16 table round).
    const std::size_t col_count =
        block.rows.empty() ? 0 : block.rows[0].size();
    std::vector<char> right_aligned(col_count, 0);
    const auto cell_text = [](const std::vector<PanelRun>& runs) {
        std::string text;
        for (const auto& run : runs) {
            text += run.text;
        }
        return text;
    };
    const auto trim_text = [](const std::string& raw) {
        const std::size_t first = raw.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            return std::string{};
        }
        const std::size_t last = raw.find_last_not_of(" \t\r\n");
        return raw.substr(first, last - first + 1);
    };
    const auto looks_numeric = [&trim_text](const std::string& raw) {
        const std::string text = trim_text(raw);
        if (text.empty()) {
            return false;
        }
        char* end = nullptr;
        (void)std::strtod(text.c_str(), &end);
        if (end == text.c_str()) {
            return false;
        }
        std::string rest = trim_text(std::string(end));
        if (rest.empty() || rest == "%") {
            return true;
        }
        return rest.size() <= 3 &&
               std::all_of(rest.begin(), rest.end(), [](unsigned char ch) {
                   return std::isalpha(ch) != 0;
               });
    };
    const std::size_t first_body = block.has_header ? 1 : 0;
    for (std::size_t col = 0; col < col_count; ++col) {
        bool numeric = block.rows.size() > first_body;
        for (std::size_t r = first_body; r < block.rows.size() && numeric; ++r) {
            if (col < block.rows[r].size() &&
                !looks_numeric(cell_text(block.rows[r][col]))) {
                numeric = false;
            }
        }
        right_aligned[col] = numeric ? 1 : 0;
    }
    int row_index = 0;
    for (const auto& row : block.rows) {
        int col_index = 0;
        for (const auto& cell : row) {
            // Per-cell TextView so runs keep formatting and links stay live.
            auto* cell_view = GTK_TEXT_VIEW(gtk_text_view_new());
            gtk_text_view_set_editable(cell_view, FALSE);
            gtk_text_view_set_cursor_visible(cell_view, FALSE);
            gtk_text_view_set_wrap_mode(cell_view, GTK_WRAP_WORD_CHAR);
            gtk_widget_add_css_class(GTK_WIDGET(cell_view), "realmheart-companion-panel-text");
            gtk_widget_set_hexpand(GTK_WIDGET(cell_view), TRUE);
            if (row_index == 0 && col_count == 3) {
                // Item carries the meaning; give it half the row.
                const int widths[3] = {table_width * 20 / 100,
                                       table_width * 50 / 100,
                                       table_width * 30 / 100};
                gtk_widget_set_size_request(GTK_WIDGET(cell_view),
                                            widths[col_index], -1);
            }
            GtkTextBuffer* cell_buffer = gtk_text_view_get_buffer(cell_view);
            GtkTextTagTable* cell_table = gtk_text_buffer_get_tag_table(cell_buffer);
            GtkTextIter cell_iter;
            gtk_text_buffer_get_end_iter(cell_buffer, &cell_iter);
            insert_runs_into(cell_buffer, &cell_iter, cell_table, cell, nullptr);
            add_link_click_gesture(GTK_WIDGET(cell_view));
            const bool is_head = block.has_header && row_index == 0;
            if (is_head) {
                gtk_widget_add_css_class(GTK_WIDGET(cell_view), "realmheart-companion-panel-table-head");
            } else if (col_count == 2 && col_index == 0) {
                gtk_widget_add_css_class(GTK_WIDGET(cell_view), "realmheart-companion-panel-table-key");
            }
            if (col_index < static_cast<int>(right_aligned.size()) &&
                right_aligned[static_cast<std::size_t>(col_index)] != 0) {
                gtk_text_view_set_justification(cell_view, GTK_JUSTIFY_RIGHT);
            }
            gtk_grid_attach(GTK_GRID(grid), GTK_WIDGET(cell_view), col_index, row_index, 1, 1);
            ++col_index;
        }
        ++row_index;
    }
    return grid;
}

GtkWidget* CompanionPanel::make_chart_widget(const PanelBlock& block) {
    auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_hexpand(box, TRUE);
    if (!block.chart.title.empty()) {
        auto* title_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        auto icon = panel_element_icon_widget(PanelBlockKind::Chart, 17);
        if (icon.has_value()) {
            gtk_widget_set_valign(icon->widget(), GTK_ALIGN_CENTER);
            gtk_box_append(GTK_BOX(title_row), icon->widget());
        }
        auto* title = gtk_label_new(nullptr);
        gtk_label_set_markup(
            GTK_LABEL(title),
            services::companion::panel_md_to_pango_markup(block.chart.title)
                .c_str());
        gtk_widget_add_css_class(title, "realmheart-companion-panel-title");
        gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
        gtk_box_append(GTK_BOX(title_row), title);
        gtk_box_append(GTK_BOX(box), title_row);
    }
    auto* area = gtk_drawing_area_new();
    gtk_widget_set_hexpand(area, TRUE);
    const int height = block.chart.chart_type == "pie" ? 300 : 260;
    gtk_widget_set_size_request(area, 320, height);
    auto* owned = new PanelBlock(block);
    g_object_set_data_full(G_OBJECT(area), "realmheart-panel-block", owned,
                           +[](gpointer value) { delete static_cast<PanelBlock*>(value); });
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), draw_chart_block, owned, nullptr);
    gtk_box_append(GTK_BOX(box), area);
    // Full-row width like tables/diagrams: untracked anchors allocate the
    // minimum width and chop the plot (pie legend fell off, 12-19).
    const int avail_w = std::max(280, panel_w_ - 92);
    gtk_widget_set_size_request(box, avail_w, -1);
    width_rows_.push_back(TrackedRow{box, {}, false, nullptr, nullptr});
    return box;
}

GtkWidget* CompanionPanel::make_diagram_widget(const PanelBlock& block) {
    auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_hexpand(box, TRUE);
    if (!block.diagram.title.empty()) {
        auto* title_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        auto icon = panel_element_icon_widget(PanelBlockKind::Diagram, 17);
        if (icon.has_value()) {
            gtk_widget_set_valign(icon->widget(), GTK_ALIGN_CENTER);
            gtk_box_append(GTK_BOX(title_row), icon->widget());
        }
        auto* title = gtk_label_new(nullptr);
        gtk_label_set_markup(
            GTK_LABEL(title),
            services::companion::panel_md_to_pango_markup(block.diagram.title)
                .c_str());
        gtk_widget_add_css_class(title, "realmheart-companion-panel-title");
        gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
        gtk_box_append(GTK_BOX(title_row), title);
        gtk_box_append(GTK_BOX(box), title_row);
    }
    const PanelDiagramLayout layout = panel_diagram_layers(block.diagram);
    const bool horizontal =
        block.diagram.direction == "LR" || block.diagram.direction == "RL";
    // Width is capped at the tracked row width; horizontal diagrams
    // wrap into stacked bands instead of overflowing (owner 12-16).
    const int avail_w = std::max(280, panel_w_ - 92);
    const int width_req =
        horizontal ? std::min(std::clamp(layout.layer_count * 190 + 48, 320, 2400),
                              avail_w)
                   : avail_w;
    // Diagrams scroll inside the fixed panel, so allow their full
    // requested height in both directions: the plate height scales
    // with the node count (owner review — capping horizontal bands
    // to the viewport squashed long chains together instead of
    // letting them grow and scroll like vertical ones). The height
    // request itself clamps to its own maxima.
    const int height_limit = 4000;
    const int height_req =
        std::min(diagram_height_for_width(block, width_req), height_limit);
    auto* area = gtk_drawing_area_new();
    gtk_widget_set_hexpand(area, TRUE);
    gtk_widget_set_size_request(area, width_req, height_req);
    auto* owned = new PanelBlock(block);
    g_object_set_data_full(G_OBJECT(area), "realmheart-panel-block", owned,
                           +[](gpointer value) { delete static_cast<PanelBlock*>(value); });
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), draw_diagram_block, owned, nullptr);
    gtk_box_append(GTK_BOX(box), area);
    gtk_widget_set_size_request(
        box, avail_w,
        height_req + (block.diagram.title.empty() ? 0 : 28));
    width_rows_.push_back(
        TrackedRow{box, {}, false, nullptr, nullptr, false, area, owned});
    return box;
}

namespace {

// Gradient hairline used as heading underline / ornamented divider:
// transparent -> gold -> transparent, the home-widget separator idiom.
GtkWidget* make_hairline_widget(bool ornament) {
    auto* row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    const auto make_line = []() {
        auto* line = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
        gtk_widget_add_css_class(
            line, "realmheart-companion-panel-hairline");
        gtk_widget_set_size_request(line, -1, 1);
        gtk_widget_set_halign(line, GTK_ALIGN_FILL);
        gtk_widget_set_valign(line, GTK_ALIGN_CENTER);
        gtk_widget_set_hexpand(line, TRUE);
        return line;
    };
    gtk_box_append(GTK_BOX(row), make_line());
    if (ornament) {
        auto* diamond = gtk_label_new("\u25c6");
        gtk_widget_add_css_class(
            diamond, "realmheart-companion-panel-ornament");
        gtk_box_append(GTK_BOX(row), diamond);
    }
    gtk_box_append(GTK_BOX(row), make_line());
    return row;
}

} // namespace

void CompanionPanel::render(const PanelDocument& document) {
    ++render_generation_;
    GtkTextBuffer* buffer = gtk_text_view_get_buffer(text_view_);
    tag_table_ = gtk_text_buffer_get_tag_table(buffer);
    gtk_text_buffer_set_text(buffer, "", 0);
    // Drop last render's per-URL link tags: the table must not grow forever.
    // (Tags are table-owned; removal drops the final ref.)
    for (GtkTextTag* tag : link_tags_) {
        gtk_text_tag_table_remove(tag_table_, tag);
    }
    link_tags_.clear();
    // Drop cached textures so regenerated files at the same path are
    // re-decoded on this render (intra-render dedupe still applies).
    for (auto& [key, texture] : texture_cache_) {
        (void)key;
        g_object_unref(texture);
    }
    texture_cache_.clear();

    GtkTextTag* h1 = ensure_tag(tag_table_, "panel-h1");
    tag_double(h1, "scale", 1.5);
    tag_string(h1, "foreground", "#ffd66b");
    tag_string(h1, "family", "Google Sans Flex");
    GtkTextTag* gold_tag = ensure_tag(tag_table_, "panel-gold");
    tag_string(gold_tag, "foreground", "#ffd66b");
    GtkTextTag* body_tag = ensure_tag(tag_table_, "panel-body");
    tag_double(body_tag, "line-height", 1.5);
    tag_int(body_tag, "indent", 0);
    // No right-margin cap (owner review): body text runs the full
    // text-view width like headings already did. The old 180px cap
    // wrapped lines early and left dead space at the right edge,
    // inconsistent with every other text element in the panel.
    tag_int(body_tag, "pixels-below-lines", 4);
    tag_int(h1, "weight", PANGO_WEIGHT_BOLD);
    GtkTextTag* h2 = ensure_tag(tag_table_, "panel-h2");
    tag_double(h2, "scale", 1.12);
    tag_string(h2, "foreground", "#c4c0ff");
    tag_string(h2, "family", "Google Sans Flex");
    tag_int(h2, "weight", PANGO_WEIGHT_BOLD);
    tag_int(h2, "pixels-above-lines", 10);
    tag_int(h2, "pixels-below-lines", 4);
    GtkTextTag* h3 = ensure_tag(tag_table_, "panel-h3");
    tag_double(h3, "scale", 1.05);
    tag_string(h3, "foreground", "#e8d6b8");
    tag_int(h3, "weight", PANGO_WEIGHT_BOLD);
    GtkTextTag* code_tag = ensure_tag(tag_table_, "panel-code");
    tag_string(code_tag, "font", "monospace");
    tag_string(code_tag, "background", "#171310");
    tag_string(code_tag, "foreground", "#e8cf9f");
    GtkTextTag* heading_tag = ensure_tag(tag_table_, "panel-heading");
    tag_int(heading_tag, "weight", PANGO_WEIGHT_BOLD);

    GtkTextIter iter;
    gtk_text_buffer_get_end_iter(buffer, &iter);
    const auto insert_child = [&](GtkWidget* child) {
        GtkTextChildAnchor* anchor = gtk_text_buffer_create_child_anchor(buffer, &iter);
        gtk_text_view_add_child_at_anchor(text_view_, child, anchor);
    };

    width_rows_.clear();
    rendered_per_row_ = cards_per_row();
    for (std::size_t block_index = 0; block_index < document.blocks.size();) {
        const PanelBlock& block = document.blocks[block_index];
        if (block.kind == PanelBlockKind::Card) {
            // Consecutive cards flow into horizontal rows (owner
            // 12-13x): per-row count derives from panel width, so
            // resizing reflows them (see apply_panel_geometry_now).
            std::size_t run_end = block_index + 1;
            while (run_end < document.blocks.size() &&
                   document.blocks[run_end].kind == PanelBlockKind::Card) {
                ++run_end;
            }
            const std::size_t per_row =
                static_cast<std::size_t>(std::max(1, rendered_per_row_));
            const int row_width = std::max(280, panel_w_ - 92);
            const int slot =
                (row_width - 12 * static_cast<int>(per_row - 1)) /
                static_cast<int>(per_row);
            // Tall-outlier graduation (owner 12-16 stress round): a
            // card far taller than its run-mates would inflate the
            // whole row and strand siblings in void. Measure at slot
            // width; outliers get a full-width solo row instead
            // (wider slot => far fewer lines => sane height).
            std::vector<int> heights;
            for (std::size_t i = block_index; i < run_end; ++i) {
                GtkWidget* probe = make_card_widget(document.blocks[i]);
                gtk_widget_set_size_request(probe, slot, -1);
                int measured_min = 0;
                int measured_nat = 0;
                gtk_widget_measure(probe, GTK_ORIENTATION_VERTICAL, slot,
                                   &measured_min, &measured_nat, nullptr,
                                   nullptr);
                g_object_ref_sink(probe);
                g_object_unref(probe);
                heights.push_back(measured_nat);
            }
            std::vector<int> sorted = heights;
            std::sort(sorted.begin(), sorted.end());
            const int median = sorted.empty() ? 0 : sorted[sorted.size() / 2];
            const auto is_solo = [median](int height) {
                return height > 460 || height > 2 * median;
            };
            const auto flush_flow = [&](std::size_t begin, std::size_t end) {
                for (std::size_t row_begin = begin; row_begin < end;
                     row_begin += per_row) {
                    const std::size_t row_end =
                        std::min(end, row_begin + per_row);
                    gtk_text_buffer_insert(buffer, &iter, "\n", -1);
                    insert_child(
                        make_card_row(document.blocks, row_begin, row_end));
                    gtk_text_buffer_insert(buffer, &iter, "\n", -1);
                }
            };
            std::size_t cursor = block_index;
            for (std::size_t i = block_index; i < run_end; ++i) {
                if (!is_solo(heights[i - block_index])) {
                    continue;
                }
                flush_flow(cursor, i);
                gtk_text_buffer_insert(buffer, &iter, "\n", -1);
                insert_child(make_card_solo_row(document.blocks[i]));
                gtk_text_buffer_insert(buffer, &iter, "\n", -1);
                cursor = i + 1;
            }
            flush_flow(cursor, run_end);
            block_index = run_end;
            continue;
        }
        switch (block.kind) {
        case PanelBlockKind::Card:
            break; // handled above the switch (flow rows)
        case PanelBlockKind::Heading: {
            const int start_offset = gtk_text_iter_get_offset(&iter);
            insert_runs(buffer, &iter, block.runs);
            GtkTextIter start;
            gtk_text_buffer_get_iter_at_offset(buffer, &start, start_offset);
            GtkTextTag* tag = block.level <= 1 ? h1 : (block.level == 2 ? h2 : (block.level == 3 ? h3 : heading_tag));
            gtk_text_buffer_apply_tag(buffer, tag, &start, &iter);
            gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            // Only H1 gets a rule; H2/H3 rely on type and whitespace so
            // the panel isn't striped with repeated gold lines.
            if (block.level <= 1) {
                GtkWidget* hairline = make_hairline_widget(false);
                insert_child(hairline);
                width_rows_.push_back(
                    TrackedRow{hairline, {}, false, nullptr, nullptr});
            }
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        }
        case PanelBlockKind::Paragraph: {
            const int start_offset = gtk_text_iter_get_offset(&iter);
            insert_runs(buffer, &iter, block.runs);
            GtkTextIter start;
            gtk_text_buffer_get_iter_at_offset(buffer, &start, start_offset);
            gtk_text_buffer_apply_tag(buffer, body_tag, &start, &iter);
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        }
        case PanelBlockKind::List: {
            int number = 1;
            for (const auto& item : block.items) {
                const std::string prefix = block.ordered ? std::to_string(number++) + ". " : "• ";
                const int prefix_start = gtk_text_iter_get_offset(&iter);
                gtk_text_buffer_insert(buffer, &iter, prefix.c_str(), -1);
                GtkTextIter prefix_end = iter;
                GtkTextIter prefix_begin;
                gtk_text_buffer_get_iter_at_offset(buffer, &prefix_begin,
                                                   prefix_start);
                gtk_text_buffer_apply_tag(buffer, gold_tag, &prefix_begin,
                                          &prefix_end);
                const int item_start = gtk_text_iter_get_offset(&iter);
                insert_runs(buffer, &iter, item);
                GtkTextIter item_begin;
                gtk_text_buffer_get_iter_at_offset(buffer, &item_begin,
                                                   item_start);
                gtk_text_buffer_apply_tag(buffer, body_tag, &item_begin,
                                          &iter);
                gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            }
            gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            break;
        }
        case PanelBlockKind::CodeBlock:
            (void)code_tag;
            gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            insert_child(make_code_widget(block));
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        case PanelBlockKind::Table:
            if (block.rows.empty()) {
                break; // emptied by budget truncation: no widget cost
            }
            gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            insert_child(make_table_widget(block));
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        case PanelBlockKind::Image:
            gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            insert_child(make_image_widget(block.image));
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        case PanelBlockKind::Chart:
            gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            insert_child(make_chart_widget(block));
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        case PanelBlockKind::Diagram:
            gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            insert_child(make_diagram_widget(block));
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        case PanelBlockKind::HorizontalRule:
            gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            GtkWidget* hairline = make_hairline_widget(true);
            insert_child(hairline);
            width_rows_.push_back(TrackedRow{hairline, {}, false, nullptr, nullptr});
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        }
        ++block_index;
    }
    // Equalize card slots / row widths for the current panel width.
    apply_panel_geometry();
}

// (Link activation lives in panel_text_clicked gestures — see anon helpers.)

void CompanionPanel::on_drag_pressed(GtkGestureClick* /*gesture*/,
                                     gint /*n_press*/, double x, double y,
                                     gpointer data) {
    auto* panel = static_cast<CompanionPanel*>(data);
    panel->dragging_ = true;
    panel->drag_last_x_ = x;
    panel->drag_last_y_ = y;
    panel->drag_travel_ = 0.0;
    panel->drag_last_frame_ms_ = 0;
    if (panel->drag_tick_id_ == 0 && panel->window_ != nullptr) {
        panel->drag_tick_id_ = gtk_widget_add_tick_callback(
            panel->window_,
            +[](GtkWidget* /*widget*/, GdkFrameClock* clock, gpointer data) {
                auto* self = static_cast<CompanionPanel*>(data);
                const long long now =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
                (void)clock;
                self->drag_last_frame_ms_ = now;
                return self->dragging_ ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
            },
            panel, nullptr);
    }
}

void CompanionPanel::on_drag_motion(GtkEventControllerMotion* /*controller*/,
                                    double x, double y, gpointer data) {
    auto* panel = static_cast<CompanionPanel*>(data);
    if (!panel->dragging_) {
        return;
    }

    const double dx = x - panel->drag_last_x_;
    const double dy = y - panel->drag_last_y_;
    panel->drag_last_x_ = x;
    panel->drag_last_y_ = y;
    panel->drag_travel_ += std::hypot(dx, dy);
    const int eff_w = panel->collapsed_ ? 44 : panel->panel_w_;
    const int eff_h = panel->collapsed_ ? 44 : panel->panel_h_;
    panel->panel_x_ =
        std::clamp(panel->panel_x_ + static_cast<int>(std::lround(dx)), 0,
                   std::max(0, panel->monitor_w_ - eff_w));
    panel->panel_y_ =
        std::clamp(panel->panel_y_ + static_cast<int>(std::lround(dy)), 0,
                   std::max(0, panel->monitor_h_ - eff_h));
    panel->apply_panel_geometry_now();
}

void CompanionPanel::on_drag_released(GtkGestureClick* /*gesture*/,
                                      gint /*n_press*/, double /*x*/,
                                      double /*y*/, gpointer data) {
    auto* panel = static_cast<CompanionPanel*>(data);
    const bool was_click = panel->drag_travel_ < 8.0;
    panel->dragging_ = false;
    if (panel->drag_tick_id_ != 0 && panel->window_ != nullptr) {
        gtk_widget_remove_tick_callback(panel->window_, panel->drag_tick_id_);
        panel->drag_tick_id_ = 0;
    }
    // Click (not drag) on the dot restores the panel.
    if (was_click && panel->collapsed_) {
        panel->toggle_collapsed();
    }
}

void CompanionPanel::toggle_collapsed() {
    cancel_show_animation(); // morph owns the surface from here
    dragging_ = false;
    if (collapse_phase_ != 0) {
        settle_collapse(); // re-toggle mid-flight: finish, then reverse
    }
    collapsed_ = !collapsed_;
    for (GtkWidget* handle : handles_) {
        gtk_widget_set_visible(handle, !collapsed_);
    }
    // One 200 ms morph either way (owner 12-16/18). The gold frame
    // outline peels off the panel and shrinks into the dot ring while
    // the content dissolves; the surface resize itself is invisible
    // because the dot sits at the surface's top-left corner and does
    // not move when the surface shrinks or grows underneath it (the
    // shipped Hyprland config marks this layer no_anim). On expand the
    // surface grows first so the morph has the real panel geometry; on
    // collapse it shrinks after the morph has landed on the dot.
    if (!collapsed_) {
        apply_panel_geometry_now();
    }
    if (column_ != nullptr) {
        if (!gtk_widget_get_visible(column_)) {
            gtk_widget_set_opacity(column_, 0.0);
        }
        gtk_widget_set_visible(column_, TRUE);
    }
    if (dot_box_ != nullptr) {
        if (!gtk_widget_get_visible(dot_box_)) {
            gtk_widget_set_opacity(dot_box_, 0.0);
        }
        gtk_widget_set_visible(dot_box_, TRUE);
    }
    if (morph_area_ != nullptr) {
        morph_to_dot_ = collapsed_;
        morph_progress_ = 0.0;
        gtk_widget_set_visible(morph_area_, TRUE);
        gtk_widget_queue_draw(morph_area_);
    }
    fade_start_us_ = g_get_monotonic_time();
    collapse_phase_ = 1;
    if (window_ != nullptr && collapse_tick_id_ == 0) {
        collapse_tick_id_ = gtk_widget_add_tick_callback(
            window_, on_collapse_tick, this, nullptr);
    }
}

// Jump an in-flight morph to its end state (used when a re-toggle lands
// mid-transition).
void CompanionPanel::settle_collapse() {
    if (collapse_tick_id_ != 0 && window_ != nullptr) {
        gtk_widget_remove_tick_callback(window_, collapse_tick_id_);
        collapse_tick_id_ = 0;
    }
    collapse_phase_ = 0;
    if (morph_area_ != nullptr) {
        gtk_widget_set_visible(morph_area_, FALSE);
    }
    if (collapsed_) {
        if (column_ != nullptr) {
            gtk_widget_set_visible(column_, FALSE);
            gtk_widget_set_opacity(column_, 1.0);
        }
        if (dot_box_ != nullptr) {
            gtk_widget_set_visible(dot_box_, TRUE);
            gtk_widget_set_opacity(dot_box_, 1.0);
        }
        apply_panel_geometry_now();
    } else {
        if (dot_box_ != nullptr) {
            gtk_widget_set_visible(dot_box_, FALSE);
            gtk_widget_set_opacity(dot_box_, 0.0);
        }
        if (column_ != nullptr) {
            gtk_widget_set_visible(column_, TRUE);
            gtk_widget_set_opacity(column_, 1.0);
        }
    }
}

gboolean CompanionPanel::on_collapse_tick(GtkWidget* /*widget*/,
                                          GdkFrameClock* /*clock*/,
                                          gpointer data) {
    auto* panel = static_cast<CompanionPanel*>(data);
    const double elapsed_ms =
        (g_get_monotonic_time() - panel->fade_start_us_) / 1000.0;
    const double t = std::min(1.0, elapsed_ms / kCollapseTransitionMs);
    // Quart-out: most of the travel in the first half, long soft
    // landing. The dot is already where the outline arrives, so the
    // final approach reads as the frame tightening around it.
    const double inv = 1.0 - t;
    panel->morph_progress_ = 1.0 - inv * inv * inv * inv;
    // Collapse: content dissolves quickly, then the frame follows.
    // Expand: frame unfolds first, content fades in behind it.
    const double column_alpha =
        panel->collapsed_
            ? 1.0 - morph_ease_in(morph_clamp01(t / 0.35))
            : morph_ease_out(morph_clamp01((t - 0.45) / 0.55));
    const double dot_alpha =
        panel->collapsed_ ? morph_clamp01((t - 0.5) / 0.35)
                          : 1.0 - morph_clamp01(t / 0.15);
    if (panel->column_ != nullptr) {
        gtk_widget_set_opacity(panel->column_, column_alpha);
    }
    if (panel->dot_box_ != nullptr) {
        gtk_widget_set_opacity(panel->dot_box_, dot_alpha);
    }
    if (panel->morph_area_ != nullptr &&
        gtk_widget_get_visible(panel->morph_area_)) {
        gtk_widget_queue_draw(panel->morph_area_);
    }
    if (t < 1.0) {
        return G_SOURCE_CONTINUE;
    }
    panel->collapse_phase_ = 0;
    panel->collapse_tick_id_ = 0;
    if (panel->morph_area_ != nullptr) {
        gtk_widget_set_visible(panel->morph_area_, FALSE);
    }
    if (panel->collapsed_) {
        if (panel->column_ != nullptr) {
            gtk_widget_set_visible(panel->column_, FALSE);
            gtk_widget_set_opacity(panel->column_, 1.0);
        }
        if (panel->dot_box_ != nullptr) {
            gtk_widget_set_opacity(panel->dot_box_, 1.0);
        }
        panel->apply_panel_geometry_now();
    } else {
        if (panel->dot_box_ != nullptr) {
            gtk_widget_set_visible(panel->dot_box_, FALSE);
            gtk_widget_set_opacity(panel->dot_box_, 0.0);
        }
        if (panel->column_ != nullptr) {
            gtk_widget_set_opacity(panel->column_, 1.0);
        }
    }
    return G_SOURCE_REMOVE;
}

void CompanionPanel::on_morph_draw(GtkDrawingArea* /*area*/, cairo_t* cr,
                                   int width, int height, gpointer data) {
    static_cast<CompanionPanel*>(data)->draw_morph(cr, width, height);
}

void CompanionPanel::draw_morph(cairo_t* cr, int width, int height) {
    const double p = morph_progress_;
    // Panel frame border centre line: 8 px outer margin + half of the
    // 2 px border; radius 14 minus half the border.
    const double pl = 9.0;
    const double pt = 9.0;
    const double pr = std::max(pl, width - 9.0);
    const double pb = std::max(pt, height - 9.0);
    const double panel_radius = 13.0;
    // Dot ring centre line: 44 px box, 2 px border -> circle r 21 at (22,22).
    const double dl = 1.0;
    const double dt = 1.0;
    const double dr = 43.0;
    const double db = 43.0;
    const double dot_radius = 21.0;
    double l;
    double t;
    double r;
    double b;
    double radius;
    double alpha;
    if (morph_to_dot_) {
        l = morph_lerp(pl, dl, p);
        t = morph_lerp(pt, dt, p);
        r = morph_lerp(pr, dr, p);
        b = morph_lerp(pb, db, p);
        alpha = std::min(1.0, p / 0.25); // crossfade off the real frame
    } else {
        l = morph_lerp(dl, pl, p);
        t = morph_lerp(dt, pt, p);
        r = morph_lerp(dr, pr, p);
        b = morph_lerp(db, pb, p);
        alpha = 1.0 - morph_clamp01((p - 0.85) / 0.15); // hand off to frame
    }
    // Round earlier than linear: the outline melts into the circle
    // instead of staying boxy until the very end.
    radius = morph_lerp(panel_radius, dot_radius, std::sqrt(std::max(0.0, p)));
    if (alpha <= 0.0) {
        return;
    }
    // @rh_taskbar_gold (#ffd66b) from styles/taskbar/bar.css.
    const double rr = 1.0;
    const double gg = 214.0 / 255.0;
    const double bb = 107.0 / 255.0;
    morph_round_rect(cr, l, t, r - l, b - t, radius);
    // Soft bloom that peaks mid-flight and dies at both ends, so the
    // handoff to the flat dot ring never pops.
    const double glow = std::sin(3.14159265358979323846 * p);
    if (glow > 0.01) {
        cairo_set_source_rgba(cr, rr, gg, bb, alpha * 0.12 * glow);
        cairo_set_line_width(cr, 8.0);
        cairo_stroke_preserve(cr);
    }
    cairo_set_source_rgba(cr, rr, gg, bb, alpha);
    cairo_set_line_width(cr, 2.0);
    cairo_stroke(cr);
}

void CompanionPanel::on_collapse_clicked(GtkButton* /*button*/, gpointer data) {
    static_cast<CompanionPanel*>(data)->toggle_collapsed();
}

void CompanionPanel::on_title_pressed(GtkGestureClick* /*gesture*/, gint n_press,
                                      double /*x*/, double /*y*/, gpointer data) {
    if (n_press == 2) {
        static_cast<CompanionPanel*>(data)->toggle_collapsed();
    }
}

void CompanionPanel::on_dot_drag_end(GtkGestureDrag* /*gesture*/,
                                     double /*offset_x*/, double /*offset_y*/,
                                     gpointer data) {
    // A click-that-wasn't-a-drag on the dot restores the panel.
    auto* panel = static_cast<CompanionPanel*>(data);
    if (panel->drag_travel_ < 8.0 && panel->collapsed_) {
        panel->toggle_collapsed();
    }
}

void CompanionPanel::on_close_clicked(GtkButton* /*button*/, gpointer data) {
    static_cast<CompanionPanel*>(data)->hide();
}

gboolean CompanionPanel::on_close_request(GtkWidget* /*window*/, gpointer data) {
    static_cast<CompanionPanel*>(data)->hide();
    return TRUE; // intercepted: surface stays reusable instead of dangling
}

void CompanionPanel::on_destroy(GtkWidget* /*window*/, gpointer data) {
    auto* self = static_cast<CompanionPanel*>(data);
    self->window_ = nullptr;
    self->title_label_ = nullptr;
    self->text_view_ = nullptr;
    self->tag_table_ = nullptr;
    self->link_tags_.clear();
}

void CompanionPanel::apply_panel_geometry() {
    if (window_ == nullptr || geometry_tick_queued_) {
        return;
    }
    geometry_tick_queued_ = true;
    gtk_widget_add_tick_callback(
        window_,
        +[](GtkWidget* /*widget*/, GdkFrameClock* /*clock*/, gpointer data) {
            auto* panel = static_cast<CompanionPanel*>(data);
            panel->geometry_tick_queued_ = false;
            panel->apply_panel_geometry_now();
            return G_SOURCE_REMOVE;
        },
        this, nullptr);
}

namespace {

// Cap card label preferred widths to the slot so a long-paragraph
// label's natural width can never stretch its card past the slot.
void cap_card_label_widths(GtkWidget* card, int slot) {
    const int chars = std::max(8, (slot - 48) / 9);
    for (GtkWidget* child = gtk_widget_get_first_child(card); child != nullptr;
         child = gtk_widget_get_next_sibling(child)) {
        if (GTK_IS_LABEL(child)) {
            gtk_label_set_max_width_chars(GTK_LABEL(child), chars);
        }
    }
}

} // namespace

void CompanionPanel::apply_panel_geometry_now() {
    if (window_ == nullptr) {
        return;
    }
    GtkWindow* window = GTK_WINDOW(window_);
    gtk_layer_set_margin(window, GTK_LAYER_SHELL_EDGE_LEFT,
                         std::max(0, panel_x_));
    gtk_layer_set_margin(window, GTK_LAYER_SHELL_EDGE_TOP,
                         std::max(0, panel_y_));
    // Layout work (reflow + tracked-row requests) only runs when the
    // real size changed and the panel is expanded; pure moves and
    // collapsed drags are margin-only and stay at full pointer speed.
    const bool layout_dirty = !collapsed_ &&
                              (panel_w_ != layout_w_ || panel_h_ != layout_h_);
    if (layout_dirty && !last_document_.empty() &&
        cards_per_row() != rendered_per_row_ && scrolled_ != nullptr) {
        // Card flow count changed with width: re-render in place,
        // preserving scroll position.
        GtkAdjustment* vadjustment =
            gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scrolled_));
        const double saved = gtk_adjustment_get_value(vadjustment);
        render(last_document_);
        gtk_adjustment_set_value(vadjustment, saved);
    }
    const int eff_w = collapsed_ ? 44 : panel_w_;
    const int eff_h = collapsed_ ? 44 : panel_h_;
    if (eff_w != applied_w_ || eff_h != applied_h_) {
        applied_w_ = eff_w;
        applied_h_ = eff_h;
        // GTK4 windows ignore post-map size requests; the window's
        // default-size natural floor wins every allocation. Driving
        // size through gtk_window_set_default_size moves that floor.
        gtk_window_set_default_size(GTK_WINDOW(window_), eff_w, eff_h);
        if (panel_root_ != nullptr) {
            gtk_widget_set_size_request(panel_root_, eff_w, eff_h);
        }
        gtk_widget_queue_resize(window_);
        const int row_width = std::max(280, panel_w_ - 92);
        if (layout_dirty) {
            layout_w_ = panel_w_;
            layout_h_ = panel_h_;
        }
        for (const TrackedRow& tracked : width_rows_) {
            if (!layout_dirty) {
                break; // pure move: margins only, no relayout work
            }
            if (tracked.row == nullptr) {
                continue;
            }
            gtk_widget_set_size_request(tracked.row, row_width, -1);
            if (tracked.diagram_area != nullptr &&
                tracked.diagram_data != nullptr) {
                const auto& ddir = tracked.diagram_data->diagram.direction;
                const bool dhorizontal = ddir == "LR" || ddir == "RL";
                (void)dhorizontal;
                const int dh_limit = 4000;
                const int dh = std::min(
                    diagram_height_for_width(*tracked.diagram_data, row_width),
                    dh_limit);
                gtk_widget_set_size_request(tracked.diagram_area, row_width, dh);
                gtk_widget_set_size_request(
                    tracked.row, row_width,
                    dh + (tracked.diagram_data->diagram.title.empty() ? 0 : 28));
            }
            const auto& cards = tracked.cards;
            if (tracked.solo) {
                for (GtkWidget* card : cards) {
                    cap_card_label_widths(card, row_width);
                }
            } else if (tracked.partial) {
                const int per_row = std::max(1, cards_per_row());
                int slot = (row_width - 12 * (per_row - 1)) / per_row;
                // Breathing floor: keep >=64px clear on both sides;
                // shrink slots just enough if the group would crowd.
                const int group_w = static_cast<int>(cards.size()) * slot +
                                    12 * static_cast<int>(cards.size() - 1);
                const int max_group = row_width - 128;
                if (group_w > max_group && !cards.empty()) {
                    slot = std::max(
                        160, (max_group -
                              12 * static_cast<int>(cards.size() - 1)) /
                                 static_cast<int>(cards.size()));
                }
                for (GtkWidget* card : cards) {
                    gtk_widget_set_size_request(
                        card, std::max(160, slot), -1);
                    cap_card_label_widths(card, slot);
                }
                const int group = static_cast<int>(cards.size()) * slot +
                                  12 * static_cast<int>(cards.size() - 1);
                const int offset = std::max(0, (row_width - group) / 2);
                if (tracked.spacer_l != nullptr) {
                    gtk_widget_set_size_request(tracked.spacer_l, offset, -1);
                }
                if (tracked.spacer_r != nullptr) {
                    gtk_widget_set_size_request(tracked.spacer_r, offset, -1);
                }
            } else if (cards.size() > 1) {
                // Equal slots: box surplus-sharing on differing
                // naturals would drift uneven (measured 255/222/169).
                const int slot = (row_width - 12 * static_cast<int>(cards.size() - 1)) /
                                 static_cast<int>(cards.size());
                for (GtkWidget* card : cards) {
                    gtk_widget_set_size_request(card, std::max(160, slot), -1);
                    cap_card_label_widths(card, slot);
                }
            } else if (cards.size() == 1) {
                const int cap =
                    std::min(640, std::max(280, panel_w_ - 48));
                gtk_widget_set_size_request(cards[0], cap, -1);
                cap_card_label_widths(cards[0], cap);
            }
        }
        if (text_view_ != nullptr) {
            gtk_widget_queue_resize(GTK_WIDGET(text_view_));
        }
    }
}

// Header drag moves the panel (owner 12-13w). Offset-based: begin
// snapshots panel geometry, update applies clamped absolute values.
void CompanionPanel::on_header_drag_begin(GtkGestureDrag* gesture,
                                          double start_x,
                                          double start_y, gpointer data) {
    auto* panel = static_cast<CompanionPanel*>(data);
    panel->cancel_show_animation(); // drag owns geometry now; snap in
    panel->drag_panel_x_ = panel->panel_x_;
    panel->drag_panel_y_ = panel->panel_y_;
    // Grab point in widget-local coords, FIXED for the whole drag.
    // Update applies (current_local - grab) incrementally: the
    // surface moves under the pointer, so snapshot+offset under-
    // tracks by one step (measured: permanent trailing, 12-16).
    panel->grab_x_ = start_x;
    panel->grab_y_ = start_y;
    panel->drag_travel_ = 0.0;
    (void)gesture;
}

void CompanionPanel::on_header_drag_update(GtkGestureDrag* gesture,
                                           double /*offset_x*/,
                                           double /*offset_y*/,
                                           gpointer data) {
    auto* panel = static_cast<CompanionPanel*>(data);
    double cur_x = 0.0;
    double cur_y = 0.0;
    if (!gtk_gesture_get_point(GTK_GESTURE(gesture), nullptr, &cur_x, &cur_y)) {
        return;
    }
    const double err_x = cur_x - panel->grab_x_;
    const double err_y = cur_y - panel->grab_y_;
    panel->drag_travel_ += std::hypot(err_x, err_y);
    const int eff_w = panel->collapsed_ ? 44 : panel->panel_w_;
    const int eff_h = panel->collapsed_ ? 44 : panel->panel_h_;
    panel->panel_x_ =
        std::clamp(panel->panel_x_ + static_cast<int>(std::lround(err_x)), 0,
                   std::max(0, panel->monitor_w_ - eff_w));
    panel->panel_y_ =
        std::clamp(panel->panel_y_ + static_cast<int>(std::lround(err_y)), 0,
                   std::max(0, panel->monitor_h_ - eff_h));
    panel->apply_panel_geometry_now();
}

void CompanionPanel::on_corner_drag_begin(GtkGestureDrag* /*gesture*/,
                                          double /*start_x*/,
                                          double /*start_y*/, gpointer data) {
    auto* panel = static_cast<CompanionPanel*>(data);
    panel->cancel_show_animation(); // drag owns geometry now; snap in
    panel->drag_panel_x_ = panel->panel_x_;
    panel->drag_panel_y_ = panel->panel_y_;
    panel->drag_panel_w_ = panel->panel_w_;
    panel->drag_panel_h_ = panel->panel_h_;
}

// Corners: 0=NW 1=NE 2=SW 3=SE. Moving edges follow the pointer;
// opposite edges stay fixed; size clamps at 480x320 minimum.
void CompanionPanel::on_corner_drag_update(GtkGestureDrag* gesture,
                                           double offset_x, double offset_y,
                                           gpointer data) {
    auto* panel = static_cast<CompanionPanel*>(data);
    GtkWidget* handle_widget =
        gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
    const int corner = GPOINTER_TO_INT(
        g_object_get_data(G_OBJECT(handle_widget), "corner"));
    const int dx = static_cast<int>(std::lround(offset_x));
    const int dy = static_cast<int>(std::lround(offset_y));
    const int right_edge = panel->drag_panel_x_ + panel->drag_panel_w_;
    const int bottom_edge = panel->drag_panel_y_ + panel->drag_panel_h_;
    if (corner == 0 || corner == 2) { // west edge moves
        panel->panel_x_ = std::clamp(panel->drag_panel_x_ + dx, 0,
                                     right_edge - 480);
        panel->panel_w_ = right_edge - panel->panel_x_;
    }
    if (corner == 1 || corner == 3) { // east edge moves
        panel->panel_w_ = std::clamp(panel->drag_panel_w_ + dx, 480,
                                     panel->monitor_w_ - panel->panel_x_);
    }
    if (corner == 0 || corner == 1) { // north edge moves
        panel->panel_y_ = std::clamp(panel->drag_panel_y_ + dy, 0,
                                     bottom_edge - 320);
        panel->panel_h_ = bottom_edge - panel->panel_y_;
    }
    if (corner == 2 || corner == 3) { // south edge moves
        panel->panel_h_ = std::clamp(panel->drag_panel_h_ + dy, 320,
                                     panel->monitor_h_ - panel->panel_y_);
    }
    panel->apply_panel_geometry();
}

gboolean CompanionPanel::on_key_pressed(GtkEventControllerKey* /*controller*/, guint keyval,
                                        guint /*keycode*/, GdkModifierType /*state*/, gpointer data) {
    auto* panel = static_cast<CompanionPanel*>(data);
    if (keyval == GDK_KEY_Escape) {
        panel->hide();
        return TRUE;
    }
    // Long documents/diagrams: keyboard scrolling (owner 12-13w).
    if (panel->scrolled_ != nullptr &&
        (keyval == GDK_KEY_Page_Down || keyval == GDK_KEY_Page_Up ||
         keyval == GDK_KEY_space)) {
        GtkAdjustment* vadjustment =
            gtk_scrolled_window_get_vadjustment(
                GTK_SCROLLED_WINDOW(panel->scrolled_));
        const double page = gtk_adjustment_get_page_size(vadjustment);
        const double step = gtk_adjustment_get_step_increment(vadjustment);
        double value = gtk_adjustment_get_value(vadjustment);
        if (keyval == GDK_KEY_Page_Down) {
            value += page * 0.9;
        } else if (keyval == GDK_KEY_Page_Up) {
            value -= page * 0.9;
        } else {
            value += (page > 0 ? page : step * 10) * 0.9;
        }
        gtk_adjustment_set_value(vadjustment,
                                 std::clamp(value,
                                            gtk_adjustment_get_lower(vadjustment),
                                            gtk_adjustment_get_upper(vadjustment) -
                                                page));
        return TRUE;
    }
    return FALSE;
}

} // namespace realmheart::ui::companion
