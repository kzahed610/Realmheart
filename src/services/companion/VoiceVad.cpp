#include "services/companion/VoiceVad.hpp"

#include <algorithm>
#include <cmath>

namespace realmheart::services::companion {

VadSegmenter::VadSegmenter(VadConfig config) : config_(config) {
    block_buffer_.reserve(static_cast<std::size_t>(kBlockSamples));
    preroll_.reserve(static_cast<std::size_t>(config_.preroll_ms * 16));
}

double VadSegmenter::block_rms(const std::int16_t* samples) const {
    double sum = 0.0;
    for (int i = 0; i < kBlockSamples; ++i) {
        const double value = static_cast<double>(samples[i]) / 32768.0;
        sum += value * value;
    }
    return std::sqrt(sum / static_cast<double>(kBlockSamples));
}

std::optional<VadSegment> VadSegmenter::flush() {
    if (!in_speech_ && segment_.empty()) {
        return std::nullopt;
    }
    in_speech_ = false;
    loud_blocks_ = 0;
    quiet_blocks_ = 0;
    if (speech_blocks_ * kBlockMs < config_.min_segment_ms) {
        segment_.clear();
        segment_blocks_ = 0;
        speech_blocks_ = 0;
        return std::nullopt;
    }
    VadSegment done;
    done.samples = std::move(segment_);
    segment_.clear();
    segment_blocks_ = 0;
    speech_blocks_ = 0;
    ++segments_emitted_;
    return done;
}

void VadSegmenter::reset() {
    block_buffer_.clear();
    preroll_.clear();
    segment_.clear();
    in_speech_ = false;
    loud_blocks_ = 0;
    quiet_blocks_ = 0;
    trailing_silence_blocks_ = 0;
    segment_blocks_ = 0;
    speech_blocks_ = 0;
    segments_emitted_ = 0;
    last_rms_ = 0.0;
}

std::vector<VadSegment> VadSegmenter::feed(const std::int16_t* samples, std::size_t count) {
    std::vector<VadSegment> completed;
    samples_fed_ += count;
    const std::size_t preroll_cap =
        static_cast<std::size_t>(config_.preroll_ms) * 16u; // 16 samples per ms
    const int hangover_blocks = std::max(1, config_.hangover_ms / kBlockMs);
    const int max_segment_blocks = config_.max_segment_ms / kBlockMs;

    std::size_t pos = 0;
    while (pos < count) {
        const std::size_t take =
            std::min<std::size_t>(static_cast<std::size_t>(kBlockSamples) - block_buffer_.size(),
                                  count - pos);
        block_buffer_.insert(block_buffer_.end(), samples + pos, samples + pos + take);
        pos += take;
        if (block_buffer_.size() < static_cast<std::size_t>(kBlockSamples)) {
            continue;
        }
        const double rms = block_rms(block_buffer_.data());
        last_rms_ = rms;

        if (!in_speech_) {
            // Rolling pre-roll so segment onsets keep their first phoneme.
            preroll_.insert(preroll_.end(), block_buffer_.begin(), block_buffer_.end());
            if (preroll_.size() > preroll_cap) {
                preroll_.erase(preroll_.begin(),
                               preroll_.begin() + static_cast<std::ptrdiff_t>(
                                                        preroll_.size() - preroll_cap));
            }
            if (rms > config_.speech_rms) {
                ++loud_blocks_;
            } else {
                loud_blocks_ = 0;
                ++trailing_silence_blocks_;
            }
            if (loud_blocks_ >= std::max(1, config_.onset_blocks)) {
                in_speech_ = true;
                quiet_blocks_ = 0;
                trailing_silence_blocks_ = 0;
                speech_blocks_ = loud_blocks_;
                segment_ = preroll_;
                segment_blocks_ = static_cast<int>(preroll_.size()) / kBlockSamples;
                preroll_.clear();
            }
        } else {
            segment_.insert(segment_.end(), block_buffer_.begin(), block_buffer_.end());
            ++segment_blocks_;
            if (rms < config_.silence_rms) {
                ++quiet_blocks_;
                ++trailing_silence_blocks_;
            } else {
                quiet_blocks_ = 0;
                trailing_silence_blocks_ = 0;
                ++speech_blocks_;
            }
            const bool hangover_done = quiet_blocks_ >= hangover_blocks;
            const bool capped = segment_blocks_ >= max_segment_blocks;
            if (hangover_done || capped) {
                if (auto done = flush(); done.has_value()) {
                    completed.push_back(std::move(*done));
                }
                trailing_silence_blocks_ = hangover_done ? trailing_silence_blocks_ : 0;
            }
        }
        block_buffer_.clear();
    }
    return completed;
}

} // namespace realmheart::services::companion
