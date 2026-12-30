// How much memory an audio track takes: what AudioTrackHub (audio_tracks.h) allocates, and what the settings
// page shows before anything is allocated (ComputeRingSizing), so startup, preview and live apply agree.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace ombra {

struct AudioTrackSizing {
    size_t  ring_capacity  = 0;  // per track, encoded bytes
    size_t  ring_overshoot = 0;
    int64_t max_age_qpc    = 0;  // AudioRingMaxAgeQpc(buffer.seconds); 0 = bytes only
};

inline constexpr uint32_t kAudioTrackSampleRate     = 48000;
inline constexpr uint32_t kAudioTrackMaxBitrateKbps = 320;  // the MF AAC encoder's top rate
inline constexpr double   kAudioStageSeconds        = 4.0;  // PCM kept per source until it is encoded
inline constexpr int64_t  kAudioStageFrames         = static_cast<int64_t>(kAudioStageSeconds * kAudioTrackSampleRate);

// Per-track ring sizing for `buffer_seconds` at `bitrate_kbps` (1.3x for container jitter, 2 s of pin headroom).
// Sized for the MFT's top rate whatever was asked: it picks the nearest rate it offers, which
// can be above the request, and a ring sized below its real rate evicts by bytes before age —
// a save's audio then starts late with no error. 320 kbps for 120 s is 6.2 MB a track.
inline AudioTrackSizing AudioTrackSizeFor(double buffer_seconds, uint32_t bitrate_kbps, int64_t max_age_qpc) {
    const double bytes_per_sec = (std::max)(bitrate_kbps, kAudioTrackMaxBitrateKbps) * 1000.0 / 8.0;
    AudioTrackSizing s;
    // + 12 s: AudioRingMaxAgeQpc's reach past the buffer (slack + the longest keyframe interval).
    s.ring_capacity  = static_cast<size_t>((buffer_seconds * 1.3 + 12.0) * bytes_per_sec) + 64 * 1024;
    s.ring_overshoot = static_cast<size_t>(2.0 * bytes_per_sec) + 64 * 1024;
    s.max_age_qpc    = max_age_qpc;
    return s;
}

// Staging bytes per source (stereo int16).
inline size_t AudioStageBytes() { return static_cast<size_t>(kAudioStageFrames) * 2 * sizeof(int16_t); }

}  // namespace ombra
