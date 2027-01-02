#pragma once

#include "services/companion/PanelDocument.hpp"

#include <gtk/gtk.h>

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace realmheart::ui::companion {

// Detached explanation panel (Architecture §5.3): a Realmheart-owned
// layer-shell surface outside the home widget. Renders the sanitised
// PanelDocument model (text runs, tables, local/data-URI images) into a
// GtkTextView — no browser engine, links always open externally (§5.4).
// Owned by CompanionController; content arrives via show_document()
// (Phase 5 plugin tools will drive the same entry point).
class CompanionPanel {
public:
    CompanionPanel(GtkApplication* application, int monitor_index);
    ~CompanionPanel();

    CompanionPanel(const CompanionPanel&) = delete;
    CompanionPanel& operator=(const CompanionPanel&) = delete;

    void show_document(const services::companion::PanelDocument& document, const std::string& title);
    void hide();
    [[nodiscard]] bool visible() const;

    [[nodiscard]] GtkWidget* window() const { return window_; }

private:
    void build_window();
    void render(const services::companion::PanelDocument& document);
    void insert_runs(GtkTextBuffer* buffer, GtkTextIter* iter,
                     const std::vector<services::companion::PanelRun>& runs);
    GtkWidget* make_image_widget(const services::companion::PanelImage& image);
    GtkWidget* make_table_widget(const services::companion::PanelBlock& block);
    GtkWidget* make_chart_widget(const services::companion::PanelBlock& block);
    GtkWidget* make_diagram_widget(const services::companion::PanelBlock& block);
    GtkWidget* make_card_widget(const services::companion::PanelBlock& block);
    GtkWidget* make_code_widget(const services::companion::PanelBlock& block);
    GtkWidget* make_card_row(const std::vector<services::companion::PanelBlock>& blocks,
                             std::size_t begin, std::size_t end);
    GtkWidget* make_card_solo_row(const services::companion::PanelBlock& block);
    [[nodiscard]] int cards_per_row() const;
    services::companion::PanelDocument last_document_;
    // Full-width rows (card rows + hairlines) whose size-request tracks
    // panel width; text-view anchors allocate natural width otherwise.
    struct TrackedRow {
        GtkWidget* row = nullptr;
        std::vector<GtkWidget*> cards;
        bool partial = false; // <per_row: same slot size, group centred
        GtkWidget* spacer_l = nullptr;
        GtkWidget* spacer_r = nullptr;
        bool solo = false; // tall outlier: own full-width row
        GtkWidget* diagram_area = nullptr; // banded height recompute
        const services::companion::PanelBlock* diagram_data = nullptr;
    };
    std::vector<TrackedRow> width_rows_;
    int rendered_per_row_ = -1;

    static void on_close_clicked(GtkButton* /*button*/, gpointer data);
    static void on_collapse_clicked(GtkButton* /*button*/, gpointer data);
    static void on_title_pressed(GtkGestureClick* gesture, gint n_press,
                                 double x, double y, gpointer data);
    static gboolean on_close_request(GtkWidget* /*window*/, gpointer data);
    static void on_destroy(GtkWidget* /*window*/, gpointer data);
    static gboolean on_key_pressed(GtkEventControllerKey* /*controller*/, guint keyval,
                                   guint /*keycode*/, GdkModifierType /*state*/, gpointer data);

    GtkApplication* application_ = nullptr;
    int monitor_index_ = -1;
    GtkWidget* window_ = nullptr;
    GtkWidget* title_label_ = nullptr;
    GtkWidget* scrolled_ = nullptr; // long documents/diagrams scroll here
    GtkWidget* panel_root_ = nullptr; // overlay; size-requested for resize
    GtkWidget* column_ = nullptr;
    GtkWidget* dot_box_ = nullptr;
    std::vector<GtkWidget*> handles_;
    bool collapsed_ = false;
    guint collapse_tick_id_ = 0;
    int collapse_phase_ = 0; // 1 = morphing panel <-> dot
    gint64 fade_start_us_ = 0;
    // Morph outline: the gold frame peels off the panel and shrinks into
    // the dot (drawn in morph_area_, above the column, below the dot).
    GtkWidget* morph_area_ = nullptr;
    bool morph_to_dot_ = true;
    double morph_progress_ = 0.0; // eased shape position, 0 = panel, 1 = dot
    // Show/hide animation: the column sits inside a
    // VerticalRevealClip (pill -> strip -> unfurl, the home widget's
    // reveal language); closing hides the window when the clip
    // reports concealed. Independent of the collapse morph above.
    GtkWidget* reveal_clip_ = nullptr;
    bool hide_pending_ = false;
    void begin_show_animation();
    void begin_hide_animation();
    void cancel_show_animation();
    void on_reveal_concealed();
    void toggle_collapsed();
    void settle_collapse();
    void draw_morph(cairo_t* cr, int width, int height);
    static gboolean on_collapse_tick(GtkWidget* widget, GdkFrameClock* clock,
                                     gpointer data);
    static void on_morph_draw(GtkDrawingArea* area, cairo_t* cr, int width,
                              int height, gpointer data);
    static void on_dot_drag_end(GtkGestureDrag* gesture, double offset_x,
                                double offset_y, gpointer data);
    // Incremental pointer-delta dragging (header + dot). GestureDrag
    // offsets are widget-relative and trail when the widget moves
    // under the pointer; deltas cannot.
    bool dragging_ = false;
    double grab_x_ = 0.0;
    double grab_y_ = 0.0;
    double drag_last_x_ = 0.0;
    double drag_last_y_ = 0.0;
    double drag_travel_ = 0.0;
    static void on_drag_pressed(GtkGestureClick* gesture, gint n_press,
                                double x, double y, gpointer data);
    static void on_drag_released(GtkGestureClick* gesture, gint n_press,
                                 double x, double y, gpointer data);
    static void on_drag_motion(GtkEventControllerMotion* controller,
                               double x, double y, gpointer data);
    guint drag_tick_id_ = 0;
    long long drag_last_frame_ms_ = 0;
    // Movable/resizable geometry (owner 12-13w): the surface stays
    // anchored on all edges; position+size map to layer margins.
    int monitor_w_ = 1920;
    int monitor_h_ = 1080;
    int panel_x_ = 180;
    int panel_y_ = 140;
    int panel_w_ = 760;
    int panel_h_ = 560;
    int drag_panel_x_ = 0;
    int drag_panel_y_ = 0;
    int drag_panel_w_ = 0;
    int drag_panel_h_ = 0;
    bool geometry_tick_queued_ = false;
    int applied_w_ = -1;
    int applied_h_ = -1;
    int layout_w_ = -1;
    int layout_h_ = -1;
    void apply_panel_geometry();
    void apply_panel_geometry_now();
    static void on_header_drag_begin(GtkGestureDrag* gesture, double start_x,
                                     double start_y, gpointer data);
    static void on_header_drag_update(GtkGestureDrag* gesture, double offset_x,
                                      double offset_y, gpointer data);
    static void on_corner_drag_begin(GtkGestureDrag* gesture, double start_x,
                                     double start_y, gpointer data);
    static void on_corner_drag_update(GtkGestureDrag* gesture, double offset_x,
                                      double offset_y, gpointer data);
    GtkTextView* text_view_ = nullptr;
    GtkTextTagTable* tag_table_ = nullptr;
    std::vector<GtkTextTag*> link_tags_; // tracked for removal on re-render
    std::map<std::string, GdkTexture*> texture_cache_; // dedupe decodes; owns refs
    std::uint64_t render_generation_ = 0; // guards async remote-image swaps
    guint render_idle_source_ = 0; // deferred render (present-first)
    bool render_queued_ = false;
};

} // namespace realmheart::ui::companion
