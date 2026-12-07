#include "ui/sidebar/AudioStreamsPanel.hpp"

#include "ui/sidebar/VerticalRevealClip.hpp"

#include "core/TaskExecutor.hpp"
#include "services/AudioStreams.hpp"
#include "ui/bar/widgets/ThemedSvgIcon.hpp"
#include "ui/components/SliderWidget.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

namespace realmheart::ui::sidebar {
namespace {

using namespace std::chrono_literals;

realmheart::core::CommandOptions audio_stream_options() {
    realmheart::core::CommandOptions options;
    options.deadline = 4s;
    options.terminate_grace = 250ms;
    return options;
}

GtkWidget* make_icon(const char* path, int pixels, const char* css_class = nullptr) {
    realmheart::ui::bar::widgets::ThemedSvgIcon icon(path, pixels);
    if (css_class != nullptr) icon.add_css_class(css_class);
    return icon.widget();
}

GtkWidget* make_label(const char* text, const char* css_class = nullptr) {
    GtkWidget* label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0.0F);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    if (css_class != nullptr) gtk_widget_add_css_class(label, css_class);
    return label;
}

void clear_list_children(GtkWidget* box) {
    if (box == nullptr) return;
    GtkWidget* child = gtk_widget_get_first_child(box);
    while (child != nullptr) {
        GtkWidget* next = gtk_widget_get_next_sibling(child);
        gtk_box_remove(GTK_BOX(box), child);
        child = next;
    }
}

// App icon for a stream row: themed icon by sender-provided name when
// resolvable, otherwise the bundled speaker/microphone glyph.
GtkWidget* stream_app_icon(const services::AudioStreamInfo& stream, int pixels) {
    if (!stream.icon_name.empty()) {
        if (GtkIconTheme* theme = gtk_icon_theme_get_for_display(gdk_display_get_default());
            theme != nullptr && gtk_icon_theme_has_icon(theme, stream.icon_name.c_str())) {
            if (auto* paintable = gtk_icon_theme_lookup_icon(
                    theme, stream.icon_name.c_str(), nullptr, pixels, 1,
                    GTK_TEXT_DIR_NONE, GTK_ICON_LOOKUP_NONE
                );
                paintable != nullptr) {
                auto* image = gtk_image_new_from_paintable(GDK_PAINTABLE(paintable));
                gtk_image_set_pixel_size(GTK_IMAGE(image), pixels);
                gtk_widget_set_size_request(image, pixels, pixels);
                gtk_widget_add_css_class(image, "realmheart-audio-stream-icon");
                g_object_unref(paintable);
                return image;
            }
        }
    }
    return make_icon(
        stream.is_input
            ? "Realmheart-Icons/microphone.svg"
            : "Realmheart-Icons/speaker-2.svg",
        pixels,
        "realmheart-audio-stream-icon"
    );
}

} // namespace

struct AudioStreamsPanel::LifetimeState {
    std::atomic<bool> alive{true};
    std::atomic<std::uint64_t> generation{0};
    std::mutex operation_mutex;
    AudioStreamsPanel* owner = nullptr; // GTK main thread only
};

AudioStreamsPanel::AudioStreamsPanel(GtkWidget* overlay_host, bool inputs_only)
    : overlay_host_(overlay_host),
      inputs_only_(inputs_only),
      lifetime_(std::make_shared<LifetimeState>()) {
    lifetime_->owner = this;
    build();
}

AudioStreamsPanel::~AudioStreamsPanel() {
    lifetime_->alive = false;
    lifetime_->owner = nullptr;
    stream_sliders_.clear();
    if (overlay_host_ != nullptr && revealer_ != nullptr) {
        gtk_overlay_remove_overlay(GTK_OVERLAY(overlay_host_), revealer_);
    }
    revealer_ = nullptr;
    content_ = nullptr;
}

void AudioStreamsPanel::build() {
    content_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(content_, "realmheart-connectivity-panel");
    gtk_widget_add_css_class(content_, "realmheart-audio-streams-panel");
    gtk_widget_set_size_request(content_, 342, 356);
    gtk_widget_set_overflow(content_, GTK_OVERFLOW_HIDDEN);

    revealer_ = realmheart_vertical_reveal_clip_new(content_, 1010, 960, 16);
    gtk_widget_add_css_class(revealer_, "realmheart-connectivity-revealer");
    gtk_widget_set_halign(revealer_, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(revealer_, GTK_ALIGN_CENTER);
    gtk_widget_set_can_target(revealer_, FALSE);
    gtk_widget_set_visible(revealer_, FALSE);
    g_signal_connect(revealer_, "concealed", G_CALLBACK(+[](
        RealmheartVerticalRevealClip*, gpointer data
    ) {
        auto* self = static_cast<AudioStreamsPanel*>(data);
        if (!self->requested_visible_ && self->revealer_ != nullptr) {
            gtk_widget_set_visible(self->revealer_, FALSE);
        }
    }), this);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay_host_), revealer_);
    gtk_overlay_set_clip_overlay(GTK_OVERLAY(overlay_host_), revealer_, TRUE);

    GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(header, "realmheart-manager-header");
    gtk_box_append(GTK_BOX(header), make_icon(
        inputs_only_
            ? "Realmheart-Icons/microphone.svg"
            : "Realmheart-Icons/speaker-2.svg",
        20
    ));
    GtkWidget* heading = make_label(
        inputs_only_ ? "MICROPHONE APPS" : "PLAYBACK APPS",
        "realmheart-manager-title"
    );
    gtk_widget_set_hexpand(heading, TRUE);
    gtk_box_append(GTK_BOX(header), heading);
    GtkWidget* close_button = gtk_button_new_with_label("×");
    gtk_widget_add_css_class(close_button, "realmheart-manager-close-button");
    g_signal_connect(close_button, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
        static_cast<AudioStreamsPanel*>(data)->hide();
    }), this);
    gtk_box_append(GTK_BOX(header), close_button);
    gtk_box_append(GTK_BOX(content_), header);

    GtkWidget* toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_add_css_class(toolbar, "realmheart-manager-toolbar");
    status_ = make_label("Ready", "realmheart-manager-status");
    gtk_widget_set_hexpand(status_, TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(status_), 22);
    gtk_box_append(GTK_BOX(toolbar), status_);

    spinner_ = gtk_spinner_new();
    gtk_widget_set_visible(spinner_, FALSE);
    gtk_box_append(GTK_BOX(toolbar), spinner_);

    GtkWidget* refresh_button = gtk_button_new_with_label("Refresh");
    gtk_widget_add_css_class(refresh_button, "realmheart-manager-quiet-button");
    g_signal_connect(refresh_button, "clicked", G_CALLBACK(+[](GtkButton*, gpointer data) {
        static_cast<AudioStreamsPanel*>(data)->refresh();
    }), this);
    gtk_box_append(GTK_BOX(toolbar), refresh_button);
    gtk_box_append(GTK_BOX(content_), toolbar);

    GtkWidget* scroller = gtk_scrolled_window_new();
    gtk_widget_add_css_class(scroller, "realmheart-manager-scroller");
    gtk_scrolled_window_set_policy(
        GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC
    );
    gtk_widget_set_vexpand(scroller, TRUE);
    list_ = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(list_, "realmheart-manager-list");
    gtk_widget_add_css_class(list_, "realmheart-audio-list");
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), list_);
    gtk_box_append(GTK_BOX(content_), scroller);

    set_status(
        inputs_only_ ? "Microphone streams unavailable" : "Playback streams unavailable",
        true
    );
}

void AudioStreamsPanel::show() {
    if (visible()) return;
    requested_visible_ = true;
    gtk_widget_set_visible(revealer_, TRUE);
    gtk_widget_set_can_target(revealer_, TRUE);
    realmheart_vertical_reveal_clip_set_revealed(
        REALMHEART_VERTICAL_REVEAL_CLIP(revealer_), TRUE
    );
    refresh();
}

void AudioStreamsPanel::hide() {
    if (!visible()) return;
    requested_visible_ = false;
    gtk_widget_set_can_target(revealer_, FALSE);
    realmheart_vertical_reveal_clip_set_revealed(
        REALMHEART_VERTICAL_REVEAL_CLIP(revealer_), FALSE
    );
}

bool AudioStreamsPanel::visible() const {
    return requested_visible_;
}

GtkWidget* AudioStreamsPanel::widget() const {
    return revealer_;
}

void AudioStreamsPanel::toggle() {
    if (visible()) hide();
    else show();
}

void AudioStreamsPanel::refresh() {
    const auto lifetime = lifetime_;
    const std::uint64_t generation = lifetime->generation.fetch_add(1) + 1;
    set_busy(true);
    realmheart::core::shared_task_executor().post([lifetime, generation] {
        services::AudioStreamList streams;
        {
            std::lock_guard lock(lifetime->operation_mutex);
            if (!lifetime->alive.load() || lifetime->generation.load() != generation) return;
            streams = services::list_audio_streams(audio_stream_options());
        }
        struct Result {
            std::shared_ptr<LifetimeState> lifetime;
            std::uint64_t generation;
            services::AudioStreamList streams;
        };
        g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE,
            +[](gpointer raw) -> gboolean {
                auto* result = static_cast<Result*>(raw);
                auto& lifetime = *result->lifetime;
                if (lifetime.alive.load() && lifetime.owner != nullptr &&
                    lifetime.generation.load() == result->generation) {
                    lifetime.owner->render(result->streams);
                }
                return G_SOURCE_REMOVE;
            },
            new Result{lifetime, generation, std::move(streams)},
            +[](gpointer raw) { delete static_cast<Result*>(raw); }
        );
    });
}

GtkWidget* AudioStreamsPanel::make_stream_row(const services::AudioStreamInfo& stream) {
    GtkWidget* card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_add_css_class(card, "realmheart-audio-row");

    GtkWidget* head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_append(GTK_BOX(head), stream_app_icon(stream, 18));

    GtkWidget* copy = gtk_box_new(GTK_ORIENTATION_VERTICAL, 1);
    gtk_widget_set_hexpand(copy, TRUE);
    gtk_box_append(GTK_BOX(copy), make_label(
        stream.app_name.c_str(), "realmheart-audio-stream-name"
    ));
    if (!stream.media_name.empty() && stream.media_name != stream.app_name) {
        gtk_box_append(GTK_BOX(copy), make_label(
            stream.media_name.c_str(), "realmheart-audio-stream-media"
        ));
    }
    gtk_box_append(GTK_BOX(head), copy);

    GtkWidget* mute_button = gtk_button_new_with_label(stream.muted ? "Unmute" : "Mute");
    gtk_widget_add_css_class(mute_button, "realmheart-manager-quiet-button");
    gtk_widget_add_css_class(mute_button, "realmheart-audio-mute-button");
    if (stream.muted) {
        gtk_widget_add_css_class(mute_button, "active");
    }
    gtk_widget_set_focusable(mute_button, FALSE);
    g_object_set_data(
        G_OBJECT(mute_button),
        "realmheart-audio-stream-index",
        GUINT_TO_POINTER(stream.index)
    );
    g_object_set_data(
        G_OBJECT(mute_button),
        "realmheart-audio-stream-input",
        GINT_TO_POINTER(stream.is_input ? 1 : 0)
    );
    g_object_set_data(
        G_OBJECT(mute_button),
        "realmheart-audio-stream-muted",
        GINT_TO_POINTER(stream.muted ? 1 : 0)
    );
    g_signal_connect_data(
        mute_button,
        "clicked",
        G_CALLBACK(+[](GtkButton* button, gpointer data) {
            auto& state = **static_cast<std::shared_ptr<LifetimeState>*>(data);
            if (!state.alive.load() || state.owner == nullptr) return;
            const auto index = static_cast<std::uint32_t>(GPOINTER_TO_UINT(
                g_object_get_data(G_OBJECT(button), "realmheart-audio-stream-index")
            ));
            const bool is_input = GPOINTER_TO_INT(
                g_object_get_data(G_OBJECT(button), "realmheart-audio-stream-input")
            ) != 0;
            const bool muted = GPOINTER_TO_INT(
                g_object_get_data(G_OBJECT(button), "realmheart-audio-stream-muted")
            ) != 0;
            state.owner->toggle_mute(is_input, index, !muted);
        }),
        new std::shared_ptr<LifetimeState>(lifetime_),
        +[](gpointer data, GClosure*) {
            delete static_cast<std::shared_ptr<LifetimeState>*>(data);
        },
        G_CONNECT_DEFAULT
    );
    gtk_box_append(GTK_BOX(head), mute_button);
    gtk_box_append(GTK_BOX(card), head);

    const bool is_input = stream.is_input;
    const std::uint32_t index = stream.index;
    const double initial = std::clamp(stream.volume_percent, 0.0, 100.0);
    auto slider = std::make_unique<components::SliderWidget>(
        "",
        0,
        100,
        initial,
        [is_input, index](double value) -> std::optional<double> {
            if (!services::set_audio_stream_volume(
                    is_input, index, value, audio_stream_options())) {
                return std::nullopt;
            }
            return value;
        },
        components::SliderWidget::ConfirmedCallback{},
        stream_app_icon(stream, 18)
    );
    slider->set_layout(components::SliderLayout{
        .row_height = 28,
        .row_spacing = 7,
        .icon_size = 18,
        .label_width = 0,
        .value_width = 34,
    });
    gtk_box_append(GTK_BOX(card), slider->get_widget());
    stream_sliders_.push_back(std::move(slider));
    return card;
}

void AudioStreamsPanel::render(const services::AudioStreamList& streams) {
    stream_sliders_.clear();
    clear_list_children(list_);

    const auto append_section = [this](
        const char* title,
        const std::vector<services::AudioStreamInfo>& entries,
        bool available,
        const char* empty_text
    ) {
        gtk_box_append(GTK_BOX(list_), make_label(
            title, "realmheart-audio-section-title"
        ));
        if (!available) {
            gtk_box_append(GTK_BOX(list_), make_label(
                "Stream list unavailable", "realmheart-audio-empty"
            ));
            return;
        }
        if (entries.empty()) {
            gtk_box_append(GTK_BOX(list_), make_label(
                empty_text, "realmheart-audio-empty"
            ));
            return;
        }
        for (const auto& stream : entries) {
            gtk_box_append(GTK_BOX(list_), make_stream_row(stream));
        }
    };

    if (inputs_only_) {
        append_section(
            "MICROPHONE INPUT",
            streams.inputs,
            streams.inputs_available,
            "No apps are using the microphone"
        );
    } else {
        append_section(
            "PLAYBACK",
            streams.outputs,
            streams.outputs_available,
            "No apps are playing audio"
        );
    }

    set_busy(false);
    const bool available = inputs_only_
        ? streams.inputs_available
        : streams.outputs_available;
    if (!available) {
        set_status("pactl is unavailable", true);
    } else {
        const std::size_t count = inputs_only_
            ? streams.inputs.size()
            : streams.outputs.size();
        set_status(
            std::to_string(count) + (inputs_only_ ? " capturing" : " playing")
        );
    }
}

void AudioStreamsPanel::toggle_mute(bool is_input, std::uint32_t index, bool muted) {
    const auto lifetime = lifetime_;
    const std::uint64_t generation = lifetime->generation.fetch_add(1) + 1;
    set_busy(true);
    realmheart::core::shared_task_executor().post([lifetime, generation, is_input, index, muted] {
        bool success = false;
        {
            std::lock_guard lock(lifetime->operation_mutex);
            if (!lifetime->alive.load() || lifetime->generation.load() != generation) return;
            success = services::set_audio_stream_muted(
                is_input, index, muted, audio_stream_options()
            );
        }
        g_idle_add_full(
            G_PRIORITY_DEFAULT_IDLE,
            +[](gpointer raw) -> gboolean {
                using Payload = std::tuple<
                    std::shared_ptr<LifetimeState>, std::uint64_t, bool>;
                auto* payload = static_cast<Payload*>(raw);
                auto& lifetime = *std::get<0>(*payload);
                const std::uint64_t generation = std::get<1>(*payload);
                const bool success = std::get<2>(*payload);
                if (lifetime.alive.load() && lifetime.owner != nullptr &&
                    lifetime.generation.load() == generation) {
                    if (success) {
                        lifetime.owner->refresh();
                    } else {
                        lifetime.owner->set_busy(false);
                        lifetime.owner->set_status("Could not change stream mute", true);
                    }
                }
                return G_SOURCE_REMOVE;
            },
            new std::tuple<std::shared_ptr<LifetimeState>, std::uint64_t, bool>{
                lifetime, generation, success
            },
            +[](gpointer raw) {
                delete static_cast<std::tuple<
                    std::shared_ptr<LifetimeState>, std::uint64_t, bool>*>(raw);
            }
        );
    });
}

void AudioStreamsPanel::set_busy(bool busy) {
    if (spinner_ == nullptr) return;
    gtk_widget_set_visible(spinner_, busy);
    if (busy) gtk_spinner_start(GTK_SPINNER(spinner_));
    else gtk_spinner_stop(GTK_SPINNER(spinner_));
}

void AudioStreamsPanel::set_status(const std::string& message, bool error) {
    if (status_ == nullptr) return;
    gtk_label_set_text(GTK_LABEL(status_), message.c_str());
    gtk_widget_remove_css_class(status_, "error");
    if (error) gtk_widget_add_css_class(status_, "error");
}

} // namespace realmheart::ui::sidebar
