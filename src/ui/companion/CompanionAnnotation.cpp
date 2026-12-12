#include "ui/companion/CompanionAnnotation.hpp"

#include "ui/LayerSurface.hpp"

#include <gtk4-layer-shell/gtk4-layer-shell.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace realmheart::ui::companion {
namespace {

void draw_arrow_head(cairo_t* cr, double x1, double y1, double x2, double y2) {
    const double dx = x2 - x1;
    const double dy = y2 - y1;
    const double len = std::max(1.0, std::sqrt(dx * dx + dy * dy));
    const double ux = dx / len;
    const double uy = dy / len;
    const double px = -uy;
    const double py = ux;
    const double ah = 14.0;
    cairo_move_to(cr, x2, y2);
    cairo_line_to(cr, x2 - ux * ah + px * ah * 0.55, y2 - uy * ah + py * ah * 0.55);
    cairo_line_to(cr, x2 - ux * ah - px * ah * 0.55, y2 - uy * ah - py * ah * 0.55);
    cairo_close_path(cr);
    cairo_fill(cr);
}

} // namespace

CompanionAnnotation::CompanionAnnotation(GtkApplication* application, int monitor_index)
    : application_(application), monitor_index_(monitor_index) {
    build_window();
}

CompanionAnnotation::~CompanionAnnotation() {
    cancel_hide_timeout();
    if (window_ != nullptr) {
        gtk_window_destroy(GTK_WINDOW(window_));
        window_ = nullptr;
    }
}

void CompanionAnnotation::build_window() {
    window_ = gtk_application_window_new(application_);
    gtk_window_set_decorated(GTK_WINDOW(window_), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(window_), FALSE);
    gtk_widget_add_css_class(window_, "realmheart-companion-annotation-window");

    LayerSurfaceSpec spec;
    spec.surface_namespace = "realmheart-companion-annotation";
    spec.layer = LayerSurfaceLevel::Overlay;
    spec.keyboard_mode = LayerKeyboardMode::OnDemand;
    spec.anchor_left = true;
    spec.anchor_right = true;
    spec.anchor_top = true;
    spec.anchor_bottom = true;
    spec.exclusive_zone = -1; // ignore other surfaces' exclusive zones: true fullscreen
    spec.monitor_index = monitor_index_;
    apply_layer_surface(GTK_WINDOW(window_), spec);

    area_ = gtk_drawing_area_new();
    gtk_widget_set_hexpand(area_, TRUE);
    gtk_widget_set_vexpand(area_, TRUE);
    // Drawing areas have no natural size; without a request the window
    // collapses to GTK's 200x200 default despite the anchored fill.
    gtk_widget_set_size_request(area_, 1920, 1080);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area_), draw_shapes, this, nullptr);
    gtk_window_set_child(GTK_WINDOW(window_), area_);

    auto* drag = gtk_gesture_drag_new();
    g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), this);
    g_signal_connect(drag, "drag-update", G_CALLBACK(on_drag_update), this);
    g_signal_connect(drag, "drag-end", G_CALLBACK(on_drag_end), this);
    gtk_widget_add_controller(area_, GTK_EVENT_CONTROLLER(drag));

    auto* motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "motion", G_CALLBACK(on_motion), this);
    gtk_widget_add_controller(area_, GTK_EVENT_CONTROLLER(motion));

    auto* keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key_pressed), this);
    gtk_widget_add_controller(window_, keys);

    g_signal_connect(window_, "destroy", G_CALLBACK(on_destroy), this);
    g_signal_connect(window_, "map", G_CALLBACK(on_map), this);
    region_mode_ = -1;
    region_w_ = 0;
    region_h_ = 0;
    // L-04: no tick callback — apply_input_region_now() runs at
    // show/realize time and again on map (on_map retry). The old
    // per-frame tick re-checked an unchanged region every frame for
    // the surface's whole mapped life.
}

bool CompanionAnnotation::visible() const {
    return window_ != nullptr && gtk_widget_get_mapped(window_) != FALSE;
}

void CompanionAnnotation::set_keyboard_mode(LayerKeyboardMode mode) {
    if (window_ == nullptr) {
        return;
    }
    const GtkLayerShellKeyboardMode gtk_mode =
        mode == LayerKeyboardMode::Exclusive
            ? GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE
            : mode == LayerKeyboardMode::OnDemand
                  ? GTK_LAYER_SHELL_KEYBOARD_MODE_ON_DEMAND
                  : GTK_LAYER_SHELL_KEYBOARD_MODE_NONE;
    gtk_layer_set_keyboard_mode(GTK_WINDOW(window_), gtk_mode);
}

void CompanionAnnotation::cancel_hide_timeout() {
    if (hide_source_ != 0) {
        g_source_remove(hide_source_);
        hide_source_ = 0;
    }
}

std::size_t CompanionAnnotation::show_shapes(std::vector<AnnotationShape> shapes, int duration_ms) {
    if (window_ == nullptr) {
        build_window();
    }
    if (selecting_) {
        finish_selection(false, 0, 0, 0, 0); // superseded: pending callback fires exactly once
    }
    sel_active_ = false;
    // Marks accumulate (bounded): successive point_at calls add up until
    // the hide timeout clears everything.
    for (AnnotationShape& shape : shapes) {
        shapes_.push_back(std::move(shape));
    }
    constexpr std::size_t kMaxShapes = 16;
    std::size_t dropped = 0;
    if (shapes_.size() > kMaxShapes) {
        dropped = shapes_.size() - kMaxShapes;
        // L-08: eviction is never silent — warn here and let the
        // dispatch ack carry it back to the agent (below).
        g_warning("companion annotation: mark cap %zu reached, "
                  "dropping oldest %zu mark(s)",
                  kMaxShapes, dropped);
        shapes_.erase(shapes_.begin(),
                      shapes_.begin() + static_cast<long>(dropped));
    }
    cancel_hide_timeout();
    gtk_widget_realize(window_);
    apply_input_region_now();
    gtk_window_present(GTK_WINDOW(window_));
    gtk_widget_queue_draw(area_);
    if (duration_ms > 0) {
        hide_source_ = g_timeout_add(static_cast<guint>(duration_ms), on_hide_timeout, this);
    }
    return dropped;
}

void CompanionAnnotation::begin_selection(SelectionCallback callback) {
    if (window_ == nullptr) {
        build_window();
    }
    if (selecting_) {
        finish_selection(false, 0, 0, 0, 0); // supersede: previous callback fires false
    }
    cancel_hide_timeout();
    selecting_ = true;
    sel_active_ = false;
    shapes_.clear();
    selection_cb_ = std::move(callback);
    // A selection left open forever would wedge the core hold: 30s cap.
    hide_source_ = g_timeout_add_seconds(30, on_selection_timeout, this);
    gtk_widget_realize(window_);
    // M-12: Exclusive keyboard while selecting so ESC reaches the key
    // controller even before the first pointer press (OnDemand focus
    // follows pointer interaction only — ESC would fall through to the
    // user's app and the held send would wedge until the 30s cap).
    set_keyboard_mode(LayerKeyboardMode::Exclusive);
    apply_input_region_now();
    gtk_window_present(GTK_WINDOW(window_));
    gtk_widget_queue_draw(area_);
}

void CompanionAnnotation::finish_selection(bool has_rect, int x, int y, int width, int height) {
    SelectionCallback callback = std::move(selection_cb_);
    selection_cb_ = nullptr;
    selecting_ = false;
    sel_active_ = false;
    if (avoid_cb_) {
        avoid_cb_(false, 0, 0, 0, 0);
    }
    cancel_hide_timeout();
    shapes_.clear();
    // M-12: passive marks must never hold keyboard focus.
    set_keyboard_mode(LayerKeyboardMode::OnDemand);
    if (window_ != nullptr) {
        gtk_widget_set_visible(window_, FALSE);
    }
    if (callback) {
        callback(has_rect, x, y, width, height);
    }
}

void CompanionAnnotation::hide() {
    if (selecting_) {
        finish_selection(false, 0, 0, 0, 0);
        return;
    }
    cancel_hide_timeout();
    shapes_.clear();
    if (window_ != nullptr) {
        gtk_widget_set_visible(window_, FALSE);
    }
}

void CompanionAnnotation::apply_input_region_now() {
    if (window_ == nullptr) {
        return;
    }
    // No mapped guard: a realized surface exists before map, and the
    // region must be correct from the first frame (passive = click-through).
    const int mode = selecting_ ? 1 : 0;
    const int width = gtk_widget_get_width(window_);
    const int height = gtk_widget_get_height(window_);
    if (mode == region_mode_ && width == region_w_ && height == region_h_) {
        return;
    }
    GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(window_));
    if (surface == nullptr || width <= 0 || height <= 0) {
        return; // tick retries once mapped/size known
    }
    region_mode_ = mode;
    region_w_ = width;
    region_h_ = height;
    cairo_region_t* region = cairo_region_create();
    if (mode == 1) {
        cairo_rectangle_int_t rect{0, 0, width, height};
        cairo_region_union_rectangle(region, &rect);
    }
    // Passive mode: empty region = fully click-through.
    gdk_surface_set_input_region(surface, region);
    cairo_region_destroy(region);
}

void CompanionAnnotation::on_map(GtkWidget* /*window*/, gpointer data) {
    static_cast<CompanionAnnotation*>(data)->apply_input_region_now();
}

void CompanionAnnotation::draw_shapes(GtkDrawingArea* /*area*/, cairo_t* cr, int /*width*/,
                                      int /*height*/, gpointer data) {
    auto* self = static_cast<CompanionAnnotation*>(data);
    cairo_select_font_face(cr, "Sans", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
    cairo_set_font_size(cr, 14.0);
    cairo_set_line_width(cr, 3.0);
    cairo_set_source_rgba(cr, 0.95, 0.80, 0.30, 1.0);
    for (const AnnotationShape& shape : self->shapes_) {
        switch (shape.kind) {
        case AnnotationShapeKind::Circle:
            cairo_arc(cr, shape.x1, shape.y1, std::max(8.0, shape.x2), 0.0, 6.28318530718);
            cairo_stroke(cr);
            break;
        case AnnotationShapeKind::Rect:
            cairo_rectangle(cr, shape.x1, shape.y1, shape.x2 - shape.x1, shape.y2 - shape.y1);
            cairo_stroke(cr);
            break;
        case AnnotationShapeKind::Arrow:
            cairo_move_to(cr, shape.x1, shape.y1);
            cairo_line_to(cr, shape.x2, shape.y2);
            cairo_stroke(cr);
            draw_arrow_head(cr, shape.x1, shape.y1, shape.x2, shape.y2);
            break;
        }
        if (!shape.label.empty()) {
            cairo_move_to(cr, shape.x1 + 6.0, shape.y1 - 8.0);
            cairo_show_text(cr, shape.label.c_str());
        }
    }
    if (self->selecting_ && self->sel_active_) {
        const double x = std::min(self->sel_x_, self->sel_cx_);
        const double y = std::min(self->sel_y_, self->sel_cy_);
        const double w = std::abs(self->sel_cx_ - self->sel_x_);
        const double h = std::abs(self->sel_cy_ - self->sel_y_);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.08);
        cairo_rectangle(cr, x, y, w, h);
        cairo_fill(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.9);
        cairo_set_line_width(cr, 1.5);
        cairo_rectangle(cr, x, y, w, h);
        cairo_stroke(cr);
    }
}

void CompanionAnnotation::on_motion(GtkEventControllerMotion* /*controller*/, double x, double y,
                                    gpointer data) {
    auto* self = static_cast<CompanionAnnotation*>(data);
    if (self->selecting_ && self->motion_cb_) {
        self->motion_cb_(static_cast<int>(x), static_cast<int>(y));
    }
}

void CompanionAnnotation::emit_avoid() {
    if (!avoid_cb_) {
        return;
    }
    if (!sel_active_) {
        avoid_cb_(false, 0, 0, 0, 0);
        return;
    }
    const int x = static_cast<int>(std::min(sel_x_, sel_cx_));
    const int y = static_cast<int>(std::min(sel_y_, sel_cy_));
    const int w = std::max(1, static_cast<int>(std::abs(sel_cx_ - sel_x_)));
    const int h = std::max(1, static_cast<int>(std::abs(sel_cy_ - sel_y_)));
    avoid_cb_(true, x, y, w, h);
}

void CompanionAnnotation::on_drag_begin(GtkGestureDrag* /*gesture*/, double x, double y,
                                        gpointer data) {
    auto* self = static_cast<CompanionAnnotation*>(data);
    if (!self->selecting_) {
        return;
    }
    self->sel_active_ = true;
    self->sel_x_ = x;
    self->sel_y_ = y;
    self->sel_cx_ = x;
    self->sel_cy_ = y;
    self->emit_avoid();
    gtk_widget_queue_draw(self->area_);
}

void CompanionAnnotation::on_drag_update(GtkGestureDrag* /*gesture*/, double offset_x,
                                         double offset_y, gpointer data) {
    auto* self = static_cast<CompanionAnnotation*>(data);
    if (!self->selecting_ || !self->sel_active_) {
        return;
    }
    self->sel_cx_ = self->sel_x_ + offset_x;
    self->sel_cy_ = self->sel_y_ + offset_y;
    self->emit_avoid();
    gtk_widget_queue_draw(self->area_);
}

void CompanionAnnotation::on_drag_end(GtkGestureDrag* /*gesture*/, double /*offset_x*/,
                                      double /*offset_y*/, gpointer data) {
    auto* self = static_cast<CompanionAnnotation*>(data);
    if (!self->selecting_) {
        return;
    }
    const int x = static_cast<int>(std::min(self->sel_x_, self->sel_cx_));
    const int y = static_cast<int>(std::min(self->sel_y_, self->sel_cy_));
    const int w = static_cast<int>(std::abs(self->sel_cx_ - self->sel_x_));
    const int h = static_cast<int>(std::abs(self->sel_cy_ - self->sel_y_));
    const bool valid = w >= 8 && h >= 8;
    self->finish_selection(valid, x, y, w, h);
}

gboolean CompanionAnnotation::on_key_pressed(GtkEventControllerKey* /*controller*/, guint keyval,
                                             guint /*keycode*/, GdkModifierType /*state*/,
                                             gpointer data) {
    auto* self = static_cast<CompanionAnnotation*>(data);
    if (keyval != GDK_KEY_Escape || !self->selecting_) {
        return FALSE;
    }
    self->finish_selection(false, 0, 0, 0, 0);
    return TRUE;
}

gboolean CompanionAnnotation::on_selection_timeout(gpointer data) {
    auto* self = static_cast<CompanionAnnotation*>(data);
    self->hide_source_ = 0;
    if (self->selecting_) {
        self->finish_selection(false, 0, 0, 0, 0);
    }
    return G_SOURCE_REMOVE;
}

gboolean CompanionAnnotation::on_hide_timeout(gpointer data) {
    auto* self = static_cast<CompanionAnnotation*>(data);
    self->hide_source_ = 0;
    if (!self->selecting_) {
        self->hide();
    }
    return G_SOURCE_REMOVE;
}

void CompanionAnnotation::on_destroy(GtkWidget* /*window*/, gpointer data) {
    auto* self = static_cast<CompanionAnnotation*>(data);
    self->cancel_hide_timeout();
    SelectionCallback callback = std::move(self->selection_cb_);
    self->selection_cb_ = nullptr;
    self->window_ = nullptr;
    self->area_ = nullptr;
    self->selecting_ = false;
    self->sel_active_ = false;
    self->region_mode_ = -1;
    self->region_w_ = 0;
    self->region_h_ = 0;
    if (callback) {
        callback(false, 0, 0, 0, 0); // exactly-once, after members are nulled
    }
}

} // namespace realmheart::ui::companion
