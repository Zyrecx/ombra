// Holds mixed or raised audio under full scale: a peak lowers the level at once, which then comes
// back over ~100 ms, so a loud moment is turned down rather than cut flat. Samples that never go
// over pass through unchanged. The clip preview and a save use the same one.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace ombra {

class PeakLimiter {
public:
    // Interleaved, 1.0 full scale.
    void Run(float* samples, size_t frames, size_t channels) {
        for (size_t i = 0; i < frames; ++i, samples += channels) {
            float peak = 0.0f;
            for (size_t c = 0; c < channels; ++c) peak = (std::max)(peak, std::abs(samples[c]));
            level_ += (1.0f - level_) * kReturn;
            if (peak * level_ > 1.0f) level_ = 1.0f / peak;
            for (size_t c = 0; c < channels; ++c) samples[c] *= level_;
        }
    }
    void Reset() { level_ = 1.0f; }

private:
    static constexpr float kReturn = 1.0f / 4800.0f;  // of what is left, per frame at 48 kHz
    float level_ = 1.0f;
};

}  // namespace ombra
