#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace realmheart::services::companion {

// Energy-VAD utterance segmenter for 16 kHz mono s16 PCM. Fed small frames;
// emits completed speech segments (bursts). Deterministic and clock-free:
// all timing derives from samples fed, which keeps it unit-testable.
struct VadConfig {
    // Thresholds tuned against the target laptop mic (measured live:
    // room noise floor ~0.002-0.015 RMS, normal speech 0.03-0.25).
    double speech_rms = 0.035; // onset threshold (normalized RMS)
    double silence_rms = 0.022; // offset threshold (hysteresis below onset)
    int onset_blocks = 2; // consecutive loud 10ms blocks to enter speech
    int hangover_ms = 200; // trailing quiet tolerated inside a segment
    int preroll_ms = 200; // audio kept from just before onset
    int max_segment_ms = 20000; // hard cap per segment
    int min_segment_ms = 200; // shorter bursts are treated as noise
};

struct VadSegment {
    std::vector<std::int16_t> samples;
};

class VadSegmenter {
public:
    explicit VadSegmenter(VadConfig config = {});

    // Feed PCM; returns any segments completed by these frames.
    [[nodiscard]] std::vector<VadSegment> feed(const std::int16_t* samples,
                                               std::size_t count);
    // Flush the in-progress segment (if long enough); used at utterance end.
    [[nodiscard]] std::optional<VadSegment> flush();

    void reset();

    [[nodiscard]] bool in_speech() const { return in_speech_; }
    [[nodiscard]] bool has_speech() const { return segments_emitted_ > 0 || in_speech_; }
    [[nodiscard]] int trailing_silence_ms() const { return trailing_silence_blocks_ * kBlockMs; }
    [[nodiscard]] double last_rms() const { return last_rms_; }
    [[nodiscard]] std::uint64_t samples_fed() const { return samples_fed_; }

private:
    static constexpr int kBlockSamples = 160; // 10 ms at 16 kHz
    static constexpr int kBlockMs = 10;

    [[nodiscard]] double block_rms(const std::int16_t* samples) const;

    VadConfig config_;
    std::vector<std::int16_t> block_buffer_; // partial 10ms block accumulator
    std::vector<std::int16_t> preroll_;      // rolling pre-onset audio
    std::vector<std::int16_t> segment_;      // in-progress segment
    bool in_speech_ = false;
    int loud_blocks_ = 0;
    int quiet_blocks_ = 0;
    int trailing_silence_blocks_ = 0;
    int segment_blocks_ = 0;
    int speech_blocks_ = 0; // blocks at/above silence threshold within segment
    std::uint64_t segments_emitted_ = 0;
    std::uint64_t samples_fed_ = 0;
    double last_rms_ = 0.0;
};

} // namespace realmheart::services::companion
