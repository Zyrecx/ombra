// encode.preset "auto": when to move the encoder to a faster preset. A pure judgement over windowed
// pacer counters, so the watchdog owns no policy and tests need no encoder.
#pragma once

#include "ombra/latency.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace ombra {

// The encoder is overloaded when the slowest few percent of encodes use most of one frame period:
// the pacer encodes synchronously, so a tick that runs past its period is a late or dropped frame.
constexpr double kPresetBudgetShare = 0.8;
constexpr double kPresetSlowQuantile = 0.95;
// Footage a verdict needs: fewer ticks (a static screen, a start) says nothing.
constexpr double kPresetWindowSeconds = 6.0;

// Whether `window` (counters since the last reset) shows an encoder that can't keep up at `fps`.
// Footage is the time its encodes cover, a frame period each or longer if the encode took longer: an
// encoder too slow for even half the frames has few encodes, and is the one that most needs a verdict.
inline bool EncoderOverBudget(const TickCounters& window, double fps) {
    if (fps <= 0) return false;
    const double period_ms = 1000.0 / fps;
    double covered_ms = 0;
    for (size_t i = 0; i < LatencyHistogram::kBucketCount; ++i)
        covered_ms += static_cast<double>(window.encode.counts[i]) * std::max(period_ms, LatencyHistogram::EdgeMs(i));
    if (covered_ms < kPresetWindowSeconds * 1000.0 * 0.5) return false;
    return window.encode.Percentile(kPresetSlowQuantile) > period_ms * kPresetBudgetShare;
}

// Auto only speeds up, after two over-budget windows in a row (the supervisor's); a slower preset
// would be tried against the same load that forced the step. The stepped preset holds across encoder
// rebuilds until encode.preset changes.
constexpr int kPresetOverWindows  = 2;
// Clean windows in a row that clear an overloaded verdict: a load near the line must not make the
// status condition come and go every window.
constexpr int kPresetClearWindows = 5;

// The overloaded verdict after a window. `stuck`: nothing faster is in reach (an explicit preset, or
// Auto at p1) and the encoder runs the preset asked for. Streaks count windows in a row.
inline bool PresetOverloadedAfter(bool was, int over_streak, int clean_streak, bool stuck) {
    if (!stuck) return false;
    if (over_streak >= kPresetOverWindows) return true;
    return was && clean_streak < kPresetClearWindows;
}

}  // namespace ombra
