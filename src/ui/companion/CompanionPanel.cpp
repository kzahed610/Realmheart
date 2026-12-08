#include "ui/companion/CompanionPanel.hpp"

#include "ui/LayerSurface.hpp"

#include <gdk/gdk.h>
#include <gdk-pixbuf/gdk-pixbuf.h>

#include <utility>
#include <vector>

namespace realmheart::ui::companion {
namespace {

using services::companion::PanelBlock;
using services::companion::PanelBlockKind;
using services::companion::PanelDocument;
using services::companion::PanelImage;
using services::companion::PanelRun;

GtkTextTag* ensure_tag(GtkTextTagTable* table, const char* name) {
    if (GtkTextTag* tag = gtk_text_tag_table_lookup(table, name)) {
        return tag;
    }
    GtkTextTag* tag = gtk_text_tag_new(name);
    gtk_text_tag_table_add(table, tag);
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

} // namespace

CompanionPanel::CompanionPanel(GtkApplication* application, int monitor_index)
    : application_(application), monitor_index_(monitor_index) {
    build_window();
}

CompanionPanel::~CompanionPanel() {
    if (window_ != nullptr) {
        gtk_window_destroy(GTK_WINDOW(window_));
        window_ = nullptr;
    }
}

void CompanionPanel::build_window() {
    window_ = gtk_application_window_new(application_);
    gtk_window_set_decorated(GTK_WINDOW(window_), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(window_), FALSE);
    gtk_window_set_title(GTK_WINDOW(window_), "Companion");
    gtk_widget_add_css_class(window_, "realmheart-companion-panel-window");
    gtk_window_set_default_size(GTK_WINDOW(window_), 760, 560);

    LayerSurfaceSpec spec;
    spec.surface_namespace = "realmheart-companion-panel";
    spec.layer = LayerSurfaceLevel::Overlay;
    spec.keyboard_mode = LayerKeyboardMode::OnDemand;
    spec.anchor_left = true;
    spec.anchor_right = true;
    spec.anchor_top = true;
    spec.anchor_bottom = true;
    spec.margin_left = 180;
    spec.margin_right = 180;
    spec.margin_top = 140;
    spec.margin_bottom = 140;
    spec.monitor_index = monitor_index_;
    apply_layer_surface(GTK_WINDOW(window_), spec);

    auto* outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_add_css_class(outer, "realmheart-companion-panel-frame");
    gtk_widget_set_margin_start(outer, 20);
    gtk_widget_set_margin_end(outer, 20);
    gtk_widget_set_margin_top(outer, 16);
    gtk_widget_set_margin_bottom(outer, 16);

    auto* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    title_label_ = gtk_label_new("");
    gtk_widget_add_css_class(title_label_, "realmheart-companion-panel-title");
    gtk_label_set_xalign(GTK_LABEL(title_label_), 0.0f);
    gtk_widget_set_hexpand(title_label_, TRUE);
    auto* close_button = gtk_button_new_with_label("Close");
    gtk_widget_add_css_class(close_button, "realmheart-companion-panel-close");
    g_signal_connect(close_button, "clicked", G_CALLBACK(on_close_clicked), this);
    gtk_box_append(GTK_BOX(header), title_label_);
    gtk_box_append(GTK_BOX(header), close_button);
    gtk_box_append(GTK_BOX(outer), header);

    auto* scrolled = gtk_scrolled_window_new();
    gtk_widget_set_vexpand(scrolled, TRUE);
    text_view_ = GTK_TEXT_VIEW(gtk_text_view_new());
    gtk_widget_add_css_class(GTK_WIDGET(text_view_), "realmheart-companion-panel-text");
    gtk_text_view_set_editable(text_view_, FALSE);
    gtk_text_view_set_cursor_visible(text_view_, FALSE);
    gtk_text_view_set_wrap_mode(text_view_, GTK_WRAP_WORD_CHAR);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled), GTK_WIDGET(text_view_));
    gtk_box_append(GTK_BOX(outer), scrolled);

    // Centred column: outer fills the anchored surface, inner box takes a
    // bounded width in the middle (same pattern as the home widget).
    auto* column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_size_request(column, 760, -1);
    gtk_widget_set_halign(column, GTK_ALIGN_CENTER);
    gtk_widget_set_vexpand(column, TRUE);
    gtk_box_append(GTK_BOX(column), outer);
    gtk_window_set_child(GTK_WINDOW(window_), column);

    auto* keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key_pressed), this);
    gtk_widget_add_controller(window_, keys);
    g_signal_connect(text_view_, "activate-link", G_CALLBACK(on_activate_link), this);
}

bool CompanionPanel::visible() const {
    return window_ != nullptr && gtk_widget_get_mapped(window_) != FALSE;
}

void CompanionPanel::hide() {
    if (window_ != nullptr) {
        gtk_widget_set_visible(window_, FALSE);
    }
}

void CompanionPanel::show_document(const PanelDocument& document, const std::string& title) {
    if (window_ == nullptr) {
        build_window();
    }
    const std::string effective_title = !title.empty() ? title : document.title;
    gtk_label_set_text(GTK_LABEL(title_label_), effective_title.c_str());
    render(document);
    gtk_window_present(GTK_WINDOW(window_));
}

GtkTextTag* CompanionPanel::link_tag(const std::string& url) {
    GtkTextBuffer* buffer = gtk_text_view_get_buffer(text_view_);
    if (tag_table_ == nullptr) {
        tag_table_ = gtk_text_buffer_get_tag_table(buffer);
    }
    const std::string name = "link:" + url;
    if (GtkTextTag* existing = gtk_text_tag_table_lookup(tag_table_, name.c_str())) {
        return existing;
    }
    GtkTextTag* tag = gtk_text_tag_new(name.c_str());
    tag_int(tag, "underline", PANGO_UNDERLINE_SINGLE);
    tag_string(tag, "foreground", "#8ab4f8");
    gtk_text_tag_table_add(tag_table_, tag);
    return tag;
}

void CompanionPanel::insert_runs(GtkTextBuffer* buffer, GtkTextIter* iter,
                                 const std::vector<PanelRun>& runs) {
    if (tag_table_ == nullptr) {
        tag_table_ = gtk_text_buffer_get_tag_table(buffer);
    }
    GtkTextTag* bold = ensure_tag(tag_table_, "panel-bold");
    tag_int(bold, "weight", PANGO_WEIGHT_BOLD);
    GtkTextTag* italic = ensure_tag(tag_table_, "panel-italic");
    tag_int(italic, "style", PANGO_STYLE_ITALIC);
    GtkTextTag* code = ensure_tag(tag_table_, "panel-code");
    tag_string(code, "font", "monospace");
    GtkTextTag* underline = ensure_tag(tag_table_, "panel-underline");
    tag_int(underline, "underline", PANGO_UNDERLINE_SINGLE);

    for (const PanelRun& run : runs) {
        if (run.text.empty()) {
            continue;
        }
        GtkTextIter start = *iter;
        gtk_text_buffer_insert(buffer, iter, run.text.data(), static_cast<int>(run.text.size()));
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
        if (!run.link_url.empty()) {
            gtk_text_buffer_apply_tag(buffer, link_tag(run.link_url), &start, &end);
        }
    }
}

GtkWidget* CompanionPanel::make_image_widget(const PanelImage& image) {
    auto* box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_hexpand(box, TRUE);
    gtk_widget_set_size_request(box, 480, -1);
    GtkPicture* picture = GTK_PICTURE(gtk_picture_new());
    gtk_picture_set_can_shrink(picture, TRUE);
    gtk_picture_set_content_fit(picture, GTK_CONTENT_FIT_CONTAIN);
    bool loaded = false;
    if (!image.bytes.empty()) {
        GBytes* bytes = g_bytes_new(image.bytes.data(), image.bytes.size());
        GError* error = nullptr;
        GdkTexture* texture = gdk_texture_new_from_bytes(bytes, &error);
        g_bytes_unref(bytes);
        if (texture != nullptr) {
            gtk_picture_set_paintable(picture, GDK_PAINTABLE(texture));
            g_object_unref(texture);
            loaded = true;
        }
        if (error != nullptr) {
            g_warning("companion-panel: image decode failed: %s", error->message);
            g_error_free(error);
        }
    } else if (!image.path.empty()) {
        gtk_picture_set_filename(picture, image.path.c_str());
        loaded = true; // paintable may arrive asynchronously; broken file shows placeholder
    }
    gtk_widget_set_size_request(GTK_WIDGET(picture), 480, 320);
    gtk_box_append(GTK_BOX(box), GTK_WIDGET(picture));
    if (!image.alt.empty()) {
        auto* caption = gtk_label_new(image.alt.c_str());
        gtk_widget_add_css_class(caption, "realmheart-companion-panel-caption");
        gtk_label_set_wrap(GTK_LABEL(caption), TRUE);
        gtk_box_append(GTK_BOX(box), caption);
    }
    if (!loaded) {
        gtk_widget_set_visible(GTK_WIDGET(picture), FALSE);
    }
    return box;
}

GtkWidget* CompanionPanel::make_table_widget(const PanelBlock& block) {
    auto* grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 4);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 16);
    gtk_widget_add_css_class(grid, "realmheart-companion-panel-table");
    // TextView child anchors allocate the minimum by default: force a sane
    // width so wrapped labels do not collapse to one character per line.
    gtk_widget_set_hexpand(grid, TRUE);
    gtk_widget_set_size_request(grid, 640, -1);
    int row_index = 0;
    for (const auto& row : block.rows) {
        int col_index = 0;
        for (const auto& cell : row) {
            auto* label = gtk_label_new("");
            gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
            gtk_label_set_wrap(GTK_LABEL(label), TRUE);
            gtk_widget_set_hexpand(label, TRUE);
            std::string text;
            for (const PanelRun& run : cell) {
                text += run.text;
            }
            gtk_label_set_text(GTK_LABEL(label), text.c_str());
            if (row_index == 0) {
                gtk_widget_add_css_class(label, "realmheart-companion-panel-table-head");
            }
            gtk_grid_attach(GTK_GRID(grid), label, col_index, row_index, 1, 1);
            ++col_index;
        }
        ++row_index;
    }
    return grid;
}

void CompanionPanel::render(const PanelDocument& document) {
    GtkTextBuffer* buffer = gtk_text_view_get_buffer(text_view_);
    tag_table_ = gtk_text_buffer_get_tag_table(buffer);
    gtk_text_buffer_set_text(buffer, "", 0);

    GtkTextTag* h1 = ensure_tag(tag_table_, "panel-h1");
    tag_double(h1, "scale", 1.6);
    tag_int(h1, "weight", PANGO_WEIGHT_BOLD);
    GtkTextTag* h2 = ensure_tag(tag_table_, "panel-h2");
    tag_double(h2, "scale", 1.35);
    tag_int(h2, "weight", PANGO_WEIGHT_BOLD);
    GtkTextTag* h3 = ensure_tag(tag_table_, "panel-h3");
    tag_double(h3, "scale", 1.18);
    tag_int(h3, "weight", PANGO_WEIGHT_BOLD);
    GtkTextTag* code_tag = ensure_tag(tag_table_, "panel-code");
    tag_string(code_tag, "font", "monospace");
    GtkTextTag* heading_tag = ensure_tag(tag_table_, "panel-heading");
    tag_int(heading_tag, "weight", PANGO_WEIGHT_BOLD);

    GtkTextIter iter;
    gtk_text_buffer_get_end_iter(buffer, &iter);
    const auto insert_child = [&](GtkWidget* child) {
        GtkTextChildAnchor* anchor = gtk_text_buffer_create_child_anchor(buffer, &iter);
        gtk_text_view_add_child_at_anchor(text_view_, child, anchor);
    };

    for (const PanelBlock& block : document.blocks) {
        switch (block.kind) {
        case PanelBlockKind::Heading: {
            GtkTextIter start = iter;
            insert_runs(buffer, &iter, block.runs);
            GtkTextTag* tag = block.level <= 1 ? h1 : (block.level == 2 ? h2 : (block.level == 3 ? h3 : heading_tag));
            gtk_text_buffer_apply_tag(buffer, tag, &start, &iter);
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        }
        case PanelBlockKind::Paragraph:
            insert_runs(buffer, &iter, block.runs);
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        case PanelBlockKind::List: {
            int number = 1;
            for (const auto& item : block.items) {
                const std::string prefix = block.ordered ? std::to_string(number++) + ". " : "• ";
                gtk_text_buffer_insert(buffer, &iter, prefix.c_str(), -1);
                insert_runs(buffer, &iter, item);
                gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            }
            gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            break;
        }
        case PanelBlockKind::CodeBlock: {
            GtkTextIter start = iter;
            gtk_text_buffer_insert(buffer, &iter, block.code.data(),
                                   static_cast<int>(block.code.size()));
            gtk_text_buffer_apply_tag(buffer, code_tag, &start, &iter);
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        }
        case PanelBlockKind::Table:
            gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            insert_child(make_table_widget(block));
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        case PanelBlockKind::Image:
            gtk_text_buffer_insert(buffer, &iter, "\n", -1);
            insert_child(make_image_widget(block.image));
            gtk_text_buffer_insert(buffer, &iter, "\n\n", -1);
            break;
        case PanelBlockKind::HorizontalRule:
            gtk_text_buffer_insert(buffer, &iter, "────────────────\n\n", -1);
            break;
        }
    }
}

gboolean CompanionPanel::on_activate_link(GtkTextView* /*view*/, GtkTextIter* iter, gpointer data) {
    auto* self = static_cast<CompanionPanel*>(data);
    (void)self;
    GSList* tags = gtk_text_iter_get_tags(iter);
    for (GSList* node = tags; node != nullptr; node = node->next) {
        auto* tag = GTK_TEXT_TAG(node->data);
        gchar* name = nullptr;
        g_object_get(tag, "name", &name, nullptr);
        if (name != nullptr && std::string(name).starts_with("link:")) {
            const std::string url = std::string(name).substr(5);
            GError* error = nullptr;
            if (!g_app_info_launch_default_for_uri(url.c_str(), nullptr, &error) && error != nullptr) {
                g_warning("companion-panel: could not open link: %s", error->message);
                g_error_free(error);
            }
        }
        g_free(name);
    }
    g_slist_free(tags);
    return TRUE; // handled: never navigate in-panel (§5.4)
}

void CompanionPanel::on_close_clicked(GtkButton* /*button*/, gpointer data) {
    static_cast<CompanionPanel*>(data)->hide();
}

gboolean CompanionPanel::on_key_pressed(GtkEventControllerKey* /*controller*/, guint keyval,
                                        guint /*keycode*/, GdkModifierType /*state*/, gpointer data) {
    if (keyval == GDK_KEY_Escape) {
        static_cast<CompanionPanel*>(data)->hide();
        return TRUE;
    }
    return FALSE;
}

} // namespace realmheart::ui::companion
