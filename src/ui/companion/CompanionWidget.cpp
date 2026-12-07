#include "ui/companion/CompanionWidget.hpp"

#include "ui/LayerSurface.hpp"
#include "ui/sidebar/VerticalRevealClip.hpp"
#include <gtk4-layer-shell/gtk4-layer-shell.h>

#include <algorithm>
#include <cmath>
#include <utility>

namespace realmheart::ui::companion {
namespace {

constexpr double kQuarterEllipseKappa = 0.5522847498307936;
constexpr double kFreeCornerRadius = 18.0;
constexpr double kDockedInset = 56.0;
constexpr double kDockedDepth = 68.0;

struct SilhouetteParams {
    double inset = kFreeCornerRadius; // horizontal inset of the flare at the top edge
    double depth = kFreeCornerRadius; // vertical extent of the flare curve
};

SilhouetteParams silhouette_params(double docked) {
    const double d = std::clamp(docked, 0.0, 1.0);
    return SilhouetteParams{
        kFreeCornerRadius + (kDockedInset - kFreeCornerRadius) * d,
        kFreeCornerRadius + (kDockedDepth - kFreeCornerRadius) * d,
    };
}

// Docked silhouette (Architecture §5.1): the left/right junctions flare
// outward from the top screen edge with quarter-ellipse curves (the taskbar
// stat pill's edge caps, inverted). At docked fraction 0 the same path is a
// plain border-radius rectangle, so one parametric outline morphs between
// the two as the widget docks/undocks.
void append_silhouette_path(cairo_t* cr, int width, int height, double docked) {
    const double w = width;
    const double h = height;
    const double r = kFreeCornerRadius;
    const SilhouetteParams p = silhouette_params(docked);
    const double k = kQuarterEllipseKappa;

    cairo_move_to(cr, p.inset, 0.0);
    cairo_line_to(cr, w - p.inset, 0.0);
    cairo_curve_to(cr, w - p.inset + k * p.inset, 0.0, w, p.depth - k * p.depth, w, p.depth);
    cairo_line_to(cr, w, h - r);
    cairo_arc(cr, w - r, h - r, r, 0.0, G_PI_2);
    cairo_line_to(cr, r, h);
    cairo_arc(cr, r, h - r, r, G_PI_2, G_PI);
    cairo_line_to(cr, 0.0, p.depth);
    cairo_curve_to(cr, 0.0, p.depth - k * p.depth, p.inset - k * p.inset, 0.0, p.inset, 0.0);
    cairo_close_path(cr);
}

void append_contour_path(cairo_t* cr, int width, int height, double docked) {
    const double w = width;
    const double h = height;
    const double r = kFreeCornerRadius;
    const SilhouetteParams p = silhouette_params(docked);
    const double k = kQuarterEllipseKappa;

    cairo_move_to(cr, p.inset, 0.0);
    cairo_curve_to(cr, p.inset - k * p.inset, 0.0, 0.0, p.depth - k * p.depth, 0.0, p.depth);
    cairo_line_to(cr, 0.0, h - r);
    cairo_arc_negative(cr, r, h - r, r, G_PI, G_PI_2);
    cairo_line_to(cr, w - r, h);
    cairo_arc_negative(cr, w - r, h - r, r, G_PI_2, 0.0);
    cairo_line_to(cr, w, p.depth);
    cairo_curve_to(cr, w, p.depth - k * p.depth, w - p.inset + k * p.inset, 0.0, w - p.inset, 0.0);
}

void draw_backdrop_fill(GtkDrawingArea* area, cairo_t* cr, int width, int height, gpointer data) {
    auto* self = static_cast<CompanionController*>(data);
    GdkRGBA color{};
    gtk_widget_get_color(GTK_WIDGET(area), &color);
    cairo_set_source_rgba(cr, color.red, color.green, color.blue, color.alpha);
    append_silhouette_path(cr, width, height, self->docked_fraction_for_draw());
    cairo_fill(cr);
}

void draw_backdrop_contour(GtkDrawingArea* area, cairo_t* cr, int width, int height, gpointer data) {
    auto* self = static_cast<CompanionController*>(data);
    GdkRGBA color{};
    gtk_widget_get_color(GTK_WIDGET(area), &color);
    cairo_set_source_rgba(cr, color.red, color.green, color.blue, color.alpha);
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    append_contour_path(cr, width, height, self->docked_fraction_for_draw());
    cairo_stroke(cr);
}

} // namespace

CompanionController::CompanionController(GtkApplication* application, int monitor_index)
    : application_(application), monitor_index_(monitor_index) {
    build_window();
    build_hotspot();
    // Slice 1 stands alone without a bridge: assume the gateway reachable so
    // the surface is operable. Bridge wiring (slice 2) drives real
    // reachability through these same events.
    fire_core(services::companion::CompanionEvent::component_enabled());
    fire_core(services::companion::CompanionEvent::gateway_reachability(true));
}

CompanionController::~CompanionController() {
    for (auto& [kind, entry] : timeouts_) {
        (void)kind;
        g_source_remove(entry.first);
        delete entry.second;
    }
    timeouts_.clear();
    if (window_ != nullptr) {
        gtk_window_destroy(GTK_WINDOW(window_));
        window_ = nullptr;
    }
    if (hotspot_window_ != nullptr) {
        gtk_window_destroy(GTK_WINDOW(hotspot_window_));
        hotspot_window_ = nullptr;
    }
}

void CompanionController::toggle() {
    if (revealed_) {
        fire_core(services::companion::CompanionEvent::user_closed_widget());
    } else {
        fire_core(services::companion::CompanionEvent::user_opened_widget());
    }
}

void CompanionController::show() {
    if (!revealed_) {
        fire_core(services::companion::CompanionEvent::user_opened_widget());
    }
}

void CompanionController::hide() {
    if (revealed_) {
        fire_core(services::companion::CompanionEvent::user_closed_widget());
    }
}

void CompanionController::set_docked_fraction(double docked) {
    docked_fraction_ = std::clamp(docked, 0.0, 1.0);
    if (backdrop_fill_ != nullptr) {
        gtk_widget_queue_draw(backdrop_fill_);
    }
    if (backdrop_contour_ != nullptr) {
        gtk_widget_queue_draw(backdrop_contour_);
    }
    if (revealed_ && reveal_ != nullptr) {
        update_input_region(gtk_widget_get_width(reveal_), gtk_widget_get_height(reveal_));
    }
}

void CompanionController::build_window() {
    window_ = gtk_application_window_new(application_);
    gtk_window_set_decorated(GTK_WINDOW(window_), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(window_), FALSE);
    gtk_widget_add_css_class(window_, "realmheart-companion-window");

    LayerSurfaceSpec spec;
    spec.surface_namespace = "realmheart-companion";
    spec.layer = LayerSurfaceLevel::Top;
    spec.keyboard_mode = LayerKeyboardMode::OnDemand;
    spec.anchor_top = true;
    spec.anchor_left = true;
    spec.exclusive_zone = 0;
    spec.monitor_index = monitor_index_;
    apply_layer_surface(GTK_WINDOW(window_), spec);
    gtk_window_set_default_size(GTK_WINDOW(window_), 560, 360);
    // Centre the fixed-width surface: double-anchoring would stretch it, and
    // a size-requested window sits at the left margin — so compute the
    // margin from the resolved monitor once realized.
    g_signal_connect(window_, "realize", G_CALLBACK(+[](GtkWidget* widget, gpointer data) {
                         auto* self = static_cast<CompanionController*>(data);
                         if (GdkMonitor* monitor = resolve_layer_surface_monitor(widget, self->monitor_index_)) {
                             GdkRectangle geometry{};
                             gdk_monitor_get_geometry(monitor, &geometry);
                             const int margin = std::max(0, (geometry.width - 560) / 2);
                             gtk_layer_set_margin(GTK_WINDOW(widget), GTK_LAYER_SHELL_EDGE_LEFT,
                                                  static_cast<guint>(margin));
                         }
                     }),
                     this);

    auto* overlay = gtk_overlay_new();
    gtk_widget_set_size_request(overlay, 560, 360);
    gtk_widget_set_halign(overlay, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(overlay, GTK_ALIGN_START);

    backdrop_fill_ = gtk_drawing_area_new();
    gtk_widget_add_css_class(backdrop_fill_, "realmheart-companion-backdrop-fill");
    gtk_widget_set_can_target(backdrop_fill_, FALSE);
    gtk_widget_set_hexpand(backdrop_fill_, TRUE);
    gtk_widget_set_vexpand(backdrop_fill_, TRUE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(backdrop_fill_), draw_backdrop_fill, this, nullptr);
    gtk_overlay_set_child(GTK_OVERLAY(overlay), backdrop_fill_);

    backdrop_contour_ = gtk_drawing_area_new();
    gtk_widget_add_css_class(backdrop_contour_, "realmheart-companion-backdrop-contour");
    gtk_widget_set_can_target(backdrop_contour_, FALSE);
    gtk_widget_set_hexpand(backdrop_contour_, TRUE);
    gtk_widget_set_vexpand(backdrop_contour_, TRUE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(backdrop_contour_), draw_backdrop_contour, this, nullptr);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), backdrop_contour_);

    auto* content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_start(content, 24);
    gtk_widget_set_margin_end(content, 24);
    gtk_widget_set_margin_top(content, 20);
    gtk_widget_set_margin_bottom(content, 16);

    auto* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    auto* title = gtk_label_new("Widget Companion");
    gtk_widget_add_css_class(title, "realmheart-companion-title");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
    status_label_ = gtk_label_new("");
    gtk_widget_add_css_class(status_label_, "realmheart-companion-status");
    gtk_widget_set_hexpand(status_label_, TRUE);
    gtk_label_set_xalign(GTK_LABEL(status_label_), 1.0f);
    gtk_box_append(GTK_BOX(header), title);
    gtk_box_append(GTK_BOX(header), status_label_);
    gtk_box_append(GTK_BOX(content), header);

    scrolled_ = gtk_scrolled_window_new();
    gtk_widget_set_vexpand(scrolled_, TRUE);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scrolled_), 190);
    transcript_label_ = gtk_label_new("");
    gtk_label_set_wrap(GTK_LABEL(transcript_label_), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(transcript_label_), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_xalign(GTK_LABEL(transcript_label_), 0.0f);
    gtk_label_set_yalign(GTK_LABEL(transcript_label_), 0.0f);
    gtk_widget_add_css_class(transcript_label_, "realmheart-companion-transcript");
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled_), transcript_label_);
    gtk_box_append(GTK_BOX(content), scrolled_);

    subtitle_label_ = gtk_label_new("");
    gtk_widget_add_css_class(subtitle_label_, "realmheart-companion-subtitle");
    gtk_label_set_xalign(GTK_LABEL(subtitle_label_), 0.0f);
    gtk_widget_set_size_request(subtitle_label_, -1, 18);
    gtk_box_append(GTK_BOX(content), subtitle_label_);

    auto* input_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    entry_ = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(entry_), "Message…");
    gtk_widget_add_css_class(entry_, "realmheart-companion-entry");
    gtk_widget_set_hexpand(entry_, TRUE);
    g_signal_connect(entry_, "activate", G_CALLBACK(on_entry_activate), this);
    auto* send_button = gtk_button_new_with_label("Send");
    gtk_widget_add_css_class(send_button, "realmheart-companion-send");
    g_signal_connect(send_button, "clicked", G_CALLBACK(on_send_clicked), this);
    gtk_box_append(GTK_BOX(input_row), entry_);
    gtk_box_append(GTK_BOX(input_row), send_button);
    gtk_box_append(GTK_BOX(content), input_row);

    auto* footer_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    auto* new_session = gtk_button_new_with_label("New session");
    gtk_widget_add_css_class(new_session, "realmheart-companion-new-session");
    g_signal_connect(new_session, "clicked", G_CALLBACK(on_new_session_clicked), this);
    gtk_box_append(GTK_BOX(footer_row), new_session);
    gtk_box_append(GTK_BOX(content), footer_row);

    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), content);

    reveal_ = realmheart_vertical_reveal_clip_new(overlay, 480, 340, 18);
    // The reveal clip allocates its child at full allocation, ignoring the
    // child's halign/size-request — centre the clip itself in a plain box so
    // the widget gets its natural 560px width in the middle of the surface.
    gtk_widget_set_halign(reveal_, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(reveal_, FALSE);
    auto* centering = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_append(GTK_BOX(centering), reveal_);
    gtk_window_set_child(GTK_WINDOW(window_), centering);

    g_signal_connect(backdrop_fill_, "resize", G_CALLBACK(on_backdrop_resize), this);
    gtk_window_present(GTK_WINDOW(window_));
}

void CompanionController::build_hotspot() {
    hotspot_window_ = gtk_application_window_new(application_);
    gtk_window_set_decorated(GTK_WINDOW(hotspot_window_), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(hotspot_window_), FALSE);
    gtk_widget_add_css_class(hotspot_window_, "realmheart-companion-hotspot-window");

    LayerSurfaceSpec spec;
    spec.surface_namespace = "realmheart-companion-hotspot";
    spec.layer = LayerSurfaceLevel::Overlay;
    spec.keyboard_mode = LayerKeyboardMode::None;
    spec.anchor_top = true;
    spec.anchor_left = true;
    spec.anchor_right = true;
    spec.exclusive_zone = 0;
    spec.monitor_index = monitor_index_;
    apply_layer_surface(GTK_WINDOW(hotspot_window_), spec);
    gtk_window_set_default_size(GTK_WINDOW(hotspot_window_), 240, 8);

    auto* button = gtk_button_new();
    gtk_widget_add_css_class(button, "realmheart-companion-hotspot");
    gtk_widget_set_hexpand(button, TRUE);
    gtk_widget_set_vexpand(button, TRUE);
    g_signal_connect(button, "clicked", G_CALLBACK(on_hotspot_clicked), this);
    gtk_window_set_child(GTK_WINDOW(hotspot_window_), button);

    g_signal_connect(hotspot_window_, "size-allocate", G_CALLBACK(on_hotspot_resize), this);
    gtk_window_present(GTK_WINDOW(hotspot_window_));
}

std::vector<services::companion::Effect> CompanionController::fire_core(
    const services::companion::CompanionEvent& event) {
    auto effects = core_.handle(event);
    apply_effects(effects);
    return effects;
}

void CompanionController::apply_effects(const std::vector<services::companion::Effect>& effects) {
    using services::companion::EffectKind;
    for (const auto& effect : effects) {
        switch (effect.kind) {
            case EffectKind::ShowWidget:
                set_revealed(true);
                break;
            case EffectKind::HideWidget:
                set_revealed(false);
                break;
            case EffectKind::ScheduleTimeout: {
                if (const auto it = timeouts_.find(effect.timeout_kind); it != timeouts_.end()) {
                    g_source_remove(it->second.first);
                    delete it->second.second;
                    timeouts_.erase(it);
                }
                auto* payload = new TimeoutPayload{this, effect.timeout_kind, effect.generation};
                const guint id = g_timeout_add(effect.timeout_ms, on_core_timeout, payload);
                timeouts_[effect.timeout_kind] = {id, payload};
                break;
            }
            case EffectKind::CancelTimeout: {
                if (const auto it = timeouts_.find(effect.timeout_kind); it != timeouts_.end()) {
                    g_source_remove(it->second.first);
                    delete it->second.second;
                    timeouts_.erase(it);
                }
                break;
            }
            case EffectKind::SetGatewayStatus:
                if (status_label_ != nullptr) {
                    gtk_label_set_text(GTK_LABEL(status_label_), effect.text.c_str());
                }
                break;
            case EffectKind::ShowSubtitle:
                set_subtitle(effect.text);
                break;
            case EffectKind::SendHeldStatus:
                set_subtitle(effect.text);
                break;
            case EffectKind::ReplyDelta:
                transcript_text_ += effect.text;
                if (transcript_label_ != nullptr) {
                    gtk_label_set_text(GTK_LABEL(transcript_label_), transcript_text_.c_str());
                }
                break;
            case EffectKind::PresentNudge:
                append_transcript(effect.text, false);
                break;
            case EffectKind::PresentInboxCard:
                append_transcript("[notice] " + effect.text, false);
                break;
            case EffectKind::SendPrompt:
                // Echo only core-accepted prompts (including annotation-held
                // flushes): the core emits SendPrompt only when it sends.
                // Dropped submits (e.g. while Thinking) never reach here.
                append_transcript(effect.text, true);
                if (effect_hook_) {
                    effect_hook_(effect);
                }
                break;
            case EffectKind::SendHiddenTurn:
            case EffectKind::CancelPrompt:
            case EffectKind::DeleteTurn:
            case EffectKind::SpeakText:
            case EffectKind::SpeakCanned:
            case EffectKind::StopTts:
            case EffectKind::StartListening:
            case EffectKind::StopListening:
            case EffectKind::DismissCard:
            case EffectKind::QueueContextTrace:
            case EffectKind::StartNewSession:
                if (effect_hook_) {
                    effect_hook_(effect);
                }
                break;
            case EffectKind::RecommendSessionRenewal:
                set_subtitle("This session is getting long — a fresh one is recommended.");
                break;
        }
    }
}

void CompanionController::set_revealed(bool revealed) {
    if (revealed_ == revealed || reveal_ == nullptr) {
        return;
    }
    revealed_ = revealed;
    realmheart_vertical_reveal_clip_set_revealed(REALMHEART_VERTICAL_REVEAL_CLIP(reveal_), revealed);
    if (revealed_) {
        gtk_window_present(GTK_WINDOW(window_));
        if (entry_ != nullptr) {
            gtk_widget_set_can_focus(entry_, TRUE);
            gtk_widget_grab_focus(entry_);
        }
    } else {
        // Concealed: release keyboard focus so keystrokes cannot land in the
        // invisible entry (and Enter cannot silently submit into it).
        if (entry_ != nullptr) {
            gtk_widget_set_can_focus(entry_, FALSE);
        }
        gtk_window_set_focus(GTK_WINDOW(window_), nullptr);
    }
    update_input_region(gtk_widget_get_width(reveal_), gtk_widget_get_height(reveal_));
}

void CompanionController::update_input_region(int width, int height) {
    if (window_ == nullptr) {
        return;
    }
    GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(window_));
    if (surface == nullptr) {
        return;
    }
    cairo_region_t* region = cairo_region_create();
    if (revealed_ && width > 0 && height > 0) {
        graphene_rect_t wrapper_bounds{};
        const bool bounds_ok = gtk_widget_compute_bounds(backdrop_fill_, window_, &wrapper_bounds);
        const int offset_x = bounds_ok ? static_cast<int>(wrapper_bounds.origin.x) : 0;
        const SilhouetteParams params = silhouette_params(docked_fraction_);
        constexpr int band = 6;
        for (int y = 0; y < height; y += band) {
            const int band_height = std::min(band, height - y);
            double inset = 0.0;
            if (y < params.depth) {
                const double t = static_cast<double>(y) / params.depth;
                inset = params.inset * (1.0 - std::sqrt(std::max(0.0, 1.0 - (1.0 - t) * (1.0 - t))));
            } else if (y > height - static_cast<int>(kFreeCornerRadius)) {
                const double dy = static_cast<double>(y + band_height - (height - kFreeCornerRadius));
                const double frac = std::clamp(dy / kFreeCornerRadius, 0.0, 1.0);
                inset = kFreeCornerRadius *
                        (1.0 - std::sqrt(std::max(0.0, 1.0 - (1.0 - frac) * (1.0 - frac))));
            }
            cairo_rectangle_int_t rect{
                .x = offset_x + static_cast<int>(std::floor(inset)),
                .y = y,
                .width = width - 2 * static_cast<int>(std::floor(inset)),
                .height = band_height,
            };
            if (rect.width > 0) {
                cairo_region_union_rectangle(region, &rect);
            }
        }
    }
    gdk_surface_set_input_region(surface, region);
    cairo_region_destroy(region);
}

void CompanionController::set_subtitle(const std::string& text) {
    if (subtitle_label_ != nullptr) {
        gtk_label_set_text(GTK_LABEL(subtitle_label_), text.c_str());
    }
}

void CompanionController::append_transcript(const std::string& text, bool from_user) {
    if (!transcript_text_.empty() && transcript_text_.back() != '\n') {
        transcript_text_ += "\n";
    }
    if (from_user) {
        transcript_text_ += "You: ";
    }
    transcript_text_ += text;
    transcript_text_ += "\n";
    if (transcript_label_ != nullptr) {
        gtk_label_set_text(GTK_LABEL(transcript_label_), transcript_text_.c_str());
    }
    if (scrolled_ != nullptr) {
        GtkAdjustment* adjustment = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scrolled_));
        gtk_adjustment_set_value(adjustment, gtk_adjustment_get_upper(adjustment));
    }
}

void CompanionController::submit_entry_text() {
    if (entry_ == nullptr) {
        return;
    }
    const char* raw = gtk_editable_get_text(GTK_EDITABLE(entry_));
    const std::string text = raw != nullptr ? raw : "";
    const auto trimmed_start = text.find_first_not_of(" \t\r\n");
    if (trimmed_start == std::string::npos) {
        return;
    }
    gtk_editable_set_text(GTK_EDITABLE(entry_), "");
    const auto effects = fire_core(services::companion::CompanionEvent::prompt_submit_requested(text));
    const bool accepted = std::any_of(effects.begin(), effects.end(), [](const services::companion::Effect& effect) {
        return effect.kind == services::companion::EffectKind::SendPrompt ||
               effect.kind == services::companion::EffectKind::SendHeldStatus;
    });
    if (!accepted) {
        // Core dropped the submit (e.g. mid-turn): put the text back instead
        // of silently discarding what the user typed.
        gtk_editable_set_text(GTK_EDITABLE(entry_), text.c_str());
        set_subtitle("Still thinking — your message is back in the box");
    }
}

gboolean CompanionController::on_core_timeout(gpointer data) {
    auto* payload = static_cast<TimeoutPayload*>(data);
    CompanionController* self = payload->self;
    const services::companion::TimeoutKind kind = payload->kind;
    const std::uint64_t generation = payload->generation;
    if (const auto it = self->timeouts_.find(kind); it != self->timeouts_.end()) {
        self->timeouts_.erase(it);
    }
    delete payload;
    self->fire_core(services::companion::CompanionEvent::timeout_fired(kind, generation));
    return G_SOURCE_REMOVE;
}

void CompanionController::on_entry_activate(GtkEntry* /*entry*/, gpointer data) {
    static_cast<CompanionController*>(data)->submit_entry_text();
}

void CompanionController::on_send_clicked(GtkButton* /*button*/, gpointer data) {
    static_cast<CompanionController*>(data)->submit_entry_text();
}

void CompanionController::on_hotspot_clicked(GtkButton* /*button*/, gpointer data) {
    static_cast<CompanionController*>(data)->toggle();
}

void CompanionController::on_new_session_clicked(GtkButton* /*button*/, gpointer data) {
    auto* self = static_cast<CompanionController*>(data);
    if (self->subtitle_label_ != nullptr) {
        gtk_label_set_text(GTK_LABEL(self->subtitle_label_), "Session controls arrive with bridge wiring");
    }
}

void CompanionController::on_backdrop_resize(GtkWidget* /*widget*/, int width, int height, gpointer data) {
    static_cast<CompanionController*>(data)->update_input_region(width, height);
}

void CompanionController::on_hotspot_resize(GtkWidget* widget, GtkAllocation* allocation, gpointer /*data*/) {
    const int width = allocation->width;
    const int height = allocation->height;
    GdkSurface* surface = gtk_native_get_surface(GTK_NATIVE(widget));
    if (surface == nullptr) {
        return;
    }
    const int strip_width = std::min(240, width);
    cairo_region_t* region = cairo_region_create();
    cairo_rectangle_int_t rect{
        .x = std::max(0, (width - strip_width) / 2),
        .y = 0,
        .width = strip_width,
        .height = std::max(1, height),
    };
    cairo_region_union_rectangle(region, &rect);
    gdk_surface_set_input_region(surface, region);
    cairo_region_destroy(region);
}

} // namespace realmheart::ui::companion
