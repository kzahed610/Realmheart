#pragma once

#include "services/AudioStreams.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <gtk/gtk.h>
#include <memory>
#include <mutex>
#include <vector>

namespace realmheart::ui::components {
class SliderWidget;
}

namespace realmheart::ui::sidebar {

class AudioStreamsPanel {
public:
    // Two instances exist side by side: playback (sink-inputs) opened from
    // the volume slider icon, microphone inputs (source-outputs) from the
    // microphone slider icon. inputs_only selects which section renders.
    explicit AudioStreamsPanel(GtkWidget* overlay_host, bool inputs_only = false);
    ~AudioStreamsPanel();

    AudioStreamsPanel(const AudioStreamsPanel&) = delete;
    AudioStreamsPanel& operator=(const AudioStreamsPanel&) = delete;

    void show();
    void hide();
    void toggle();
    [[nodiscard]] bool visible() const;
    [[nodiscard]] GtkWidget* widget() const;
    void refresh();

private:
    struct LifetimeState;

    void build();
    void render(const services::AudioStreamList& streams);
    GtkWidget* make_stream_row(const services::AudioStreamInfo& stream);
    void toggle_mute(bool is_input, std::uint32_t index, bool muted);
    void set_busy(bool busy);
    void set_status(const std::string& message, bool error = false);

    GtkWidget* overlay_host_ = nullptr;
    GtkWidget* revealer_ = nullptr;
    GtkWidget* content_ = nullptr;
    GtkWidget* list_ = nullptr;
    GtkWidget* status_ = nullptr;
    GtkWidget* spinner_ = nullptr;
    bool inputs_only_ = false;
    std::vector<std::unique_ptr<components::SliderWidget>> stream_sliders_;
    bool requested_visible_ = false;
    std::shared_ptr<LifetimeState> lifetime_;
};

} // namespace realmheart::ui::sidebar
