#pragma once

#include "ui/LayerSurface.hpp"

#include <gtk/gtk.h>

#include <functional>
#include <string>
#include <vector>

namespace realmheart::ui::companion {

// Transient screen annotation (Architecture §5.2): a fullscreen
// layer-shell overlay that is click-through and non-focusable while
// passively showing agent marks (point_at), so it can never steal input
// from the user's apps. Selection mode temporarily takes the full input
// region for a drag-rectangle (manual point-at capture), then releases.
// Hidden (unmapped) whenever idle.
enum class AnnotationShapeKind { Circle, Rect, Arrow };

struct AnnotationShape {
    AnnotationShapeKind kind = AnnotationShapeKind::Circle;
    // Circle: center (x1,y1), radius x2. Rect: corners (x1,y1)-(x2,y2).
    // Arrow: tail (x1,y1) -> head (x2,y2).
    double x1 = 0.0;
    double y1 = 0.0;
    double x2 = 0.0;
    double y2 = 0.0;
    std::string label;
};

class CompanionAnnotation {
public:
    using SelectionCallback = std::function<void(bool has_rect, int x, int y, int width, int height)>;
    // Live cursor positions (logical screen coords) while selecting;
    // used by mark-mode widget evasion. Cleared by the owner at end.
    using MotionCallback = std::function<void(int x, int y)>;
    // Live drag-selection bounds while dragging (has_rect=false clears);
    // mark-mode evasion treats this region as forbidden space.
    using AvoidCallback = std::function<void(bool has_rect, int x, int y, int width, int height)>;

    CompanionAnnotation(GtkApplication* application, int monitor_index);
    ~CompanionAnnotation();

    CompanionAnnotation(const CompanionAnnotation&) = delete;
    CompanionAnnotation& operator=(const CompanionAnnotation&) = delete;

    // Returns the number of oldest marks evicted by the cap (L-08),
    // so callers can surface eviction instead of acking silent loss.
    std::size_t show_shapes(std::vector<AnnotationShape> shapes, int duration_ms);
    void begin_selection(SelectionCallback callback);
    void set_motion_callback(MotionCallback callback) { motion_cb_ = std::move(callback); }
    void set_avoid_callback(AvoidCallback callback) { avoid_cb_ = std::move(callback); }
    void hide();
    [[nodiscard]] bool visible() const;
    [[nodiscard]] bool selecting() const { return selecting_; }

private:
    void build_window();
    void apply_input_region_now();
    void set_keyboard_mode(LayerKeyboardMode mode); // M-12: Exclusive while selecting
    void finish_selection(bool has_rect, int x, int y, int width, int height);
    void cancel_hide_timeout();
    static void draw_shapes(GtkDrawingArea* /*area*/, cairo_t* cr, int width, int height, gpointer data);
    static void on_drag_begin(GtkGestureDrag* /*gesture*/, double x, double y, gpointer data);
    static void on_motion(GtkEventControllerMotion* /*controller*/, double x, double y, gpointer data);
    static void on_drag_update(GtkGestureDrag* /*gesture*/, double offset_x, double offset_y,
                               gpointer data);
    static void on_drag_end(GtkGestureDrag* /*gesture*/, double offset_x, double offset_y,
                            gpointer data);
    static gboolean on_key_pressed(GtkEventControllerKey* /*controller*/, guint keyval,
                                   guint /*keycode*/, GdkModifierType /*state*/, gpointer data);
    static gboolean on_hide_timeout(gpointer data);
    static gboolean on_selection_timeout(gpointer data);
    static void on_map(GtkWidget* /*window*/, gpointer data);
    static void on_destroy(GtkWidget* /*window*/, gpointer data);

    GtkApplication* application_ = nullptr;
    int monitor_index_ = -1;
    GtkWidget* window_ = nullptr;
    GtkWidget* area_ = nullptr;
    std::vector<AnnotationShape> shapes_;
    bool selecting_ = false;
    SelectionCallback selection_cb_;
    MotionCallback motion_cb_;
    AvoidCallback avoid_cb_;
    void emit_avoid();
    double sel_x_ = 0.0;
    double sel_y_ = 0.0;
    double sel_cx_ = 0.0;
    double sel_cy_ = 0.0;
    bool sel_active_ = false;
    guint hide_source_ = 0;
    int region_mode_ = -1; // -1 unset, 0 passive, 1 selecting
    int region_w_ = 0;
    int region_h_ = 0;
};

} // namespace realmheart::ui::companion
