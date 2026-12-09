#include "services/companion/VoiceVad.hpp"

#include <iostream>
#include <string>
#include <vector>

namespace {

int checks = 0;
int failures = 0;

void require(bool condition, const std::string& label) {
    ++checks;
    if (!condition) {
        ++failures;
        std::cerr << "FAIL: " << label << '\n';
    }
}

using namespace realmheart::services::companion;

std::vector<std::int16_t> silence_ms(int ms) {
    return std::vector<std::int16_t>(static_cast<std::size_t>(ms) * 16u, 0);
}

std::vector<std::int16_t> tone_ms(int ms, double amplitude = 0.1) {
    const auto value = static_cast<std::int16_t>(amplitude * 32767.0);
    return std::vector<std::int16_t>(static_cast<std::size_t>(ms) * 16u, value);
}

void append(std::vector<std::int16_t>& dst, const std::vector<std::int16_t>& src) {
    dst.insert(dst.end(), src.begin(), src.end());
}

} // namespace

int main() {
    // Pure silence: no segments, no speech, trailing silence grows.
    {
        VadSegmenter vad;
        const auto audio = silence_ms(1000);
        const auto done = vad.feed(audio.data(), audio.size());
        require(done.empty(), "silence emits no segments");
        require(!vad.has_speech() && !vad.in_speech(), "silence is not speech");
        require(vad.trailing_silence_ms() >= 900, "trailing silence tracked");
    }
    // Speech burst surrounded by silence: one segment, pre-roll included.
    {
        VadSegmenter vad;
        std::vector<std::int16_t> audio;
        append(audio, silence_ms(300));
        append(audio, tone_ms(600));
        append(audio, silence_ms(600));
        auto done = vad.feed(audio.data(), 4000); // first 250ms only
        require(done.empty(), "no segment mid-speech");
        done = vad.feed(audio.data() + 4000, audio.size() - 4000);
        require(done.size() == 1, "one segment after burst + hangover");
        if (done.size() == 1) {
            const int ms = static_cast<int>(done[0].samples.size()) / 16;
            require(ms >= 500 && ms <= 1200, "segment length sane (burst + preroll + tail)");
        }
        require(vad.has_speech(), "has_speech after burst");
    }
    // Short blip below min_segment_ms is dropped as noise.
    {
        VadSegmenter vad(VadConfig{.min_segment_ms = 200});
        std::vector<std::int16_t> audio;
        append(audio, silence_ms(200));
        append(audio, tone_ms(60));
        append(audio, silence_ms(600));
        const auto done = vad.feed(audio.data(), audio.size());
        require(done.empty(), "short blip dropped");
    }
    // Two bursts separated by long silence: two segments.
    {
        VadSegmenter vad;
        std::vector<std::int16_t> audio;
        append(audio, silence_ms(200));
        append(audio, tone_ms(400));
        append(audio, silence_ms(800));
        append(audio, tone_ms(400));
        append(audio, silence_ms(600));
        const auto done = vad.feed(audio.data(), audio.size());
        require(done.size() == 2, "two bursts two segments");
    }
    // Flush mid-speech returns the partial segment.
    {
        VadSegmenter vad;
        std::vector<std::int16_t> audio;
        append(audio, silence_ms(200));
        append(audio, tone_ms(500));
        const auto done = vad.feed(audio.data(), audio.size());
        require(done.empty(), "no auto segment while still loud");
        const auto flushed = vad.flush();
        require(flushed.has_value(), "flush returns partial segment");
        require(!vad.flush().has_value(), "second flush empty");
    }
    // Reset clears state.
    {
        VadSegmenter vad;
        const auto audio = tone_ms(500);
        const auto ignored = vad.feed(audio.data(), audio.size());
        (void)ignored;
        vad.reset();
        require(!vad.has_speech() && !vad.in_speech(), "reset clears speech state");
        require(vad.trailing_silence_ms() == 0, "reset clears trailing silence");
    }
    // Quiet tone below onset never triggers.
    {
        VadSegmenter vad;
        std::vector<std::int16_t> audio;
        append(audio, silence_ms(200));
        append(audio, tone_ms(800, 0.01)); // RMS 0.01 < speech 0.035
        append(audio, silence_ms(400));
        const auto done = vad.feed(audio.data(), audio.size());
        require(done.empty(), "quiet tone below onset ignored");
    }
    // Room noise between phrases (RMS ~0.012) must close segments:
    // speech at 0.06 with 0.012 pauses segments normally.
    {
        VadSegmenter vad;
        std::vector<std::int16_t> audio;
        append(audio, tone_ms(300, 0.012)); // room tone
        append(audio, tone_ms(600, 0.06));  // speech
        append(audio, tone_ms(800, 0.012)); // pause at room level
        const auto done = vad.feed(audio.data(), audio.size());
        require(done.size() == 1, "room-noise pauses close segments");
    }
    // Partial-block feeding (odd frame sizes) still works.
    {
        VadSegmenter vad;
        std::vector<std::int16_t> audio;
        append(audio, silence_ms(200));
        append(audio, tone_ms(500));
        append(audio, silence_ms(600));
        std::size_t total = 0;
        std::vector<VadSegment> all;
        for (std::size_t pos = 0; pos < audio.size(); pos += 333) {
            const std::size_t take = std::min<std::size_t>(333, audio.size() - pos);
            auto done = vad.feed(audio.data() + pos, take);
            total += done.size();
            for (auto& seg : done) {
                all.push_back(std::move(seg));
            }
        }
        require(total == 1, "odd frames still segment once");
    }

    std::cout << "VoiceVad tests passed (" << checks << " checks)\n";
    return failures == 0 ? 0 : 1;
}
