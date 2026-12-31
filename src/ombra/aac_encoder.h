// AAC encoding: Windows Media Foundation's built-in encoder (mfAACEnc.dll, an OS component: no codec
// pack, no bundled library) in aac_encoder_win.cpp, FFmpeg's own on Linux in aac_encoder_linux.cpp.
//
// Streaming: AudioTrackHub (audio_tracks.h) keeps one encoder per recorded track open while it
// records and feeds it PCM as it's captured, so a save only copies finished frames. Nothing here
// dies: a failure returns false and logs, and the caller drops that track's encoder.
//
// Frames are raw raw_data_blocks, never ADTS: MP4's mdat wants raw access units.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace ombra {

class AacEncoder {
public:
    AacEncoder();
    ~AacEncoder();
    AacEncoder(const AacEncoder&) = delete;
    AacEncoder& operator=(const AacEncoder&) = delete;

    // 48 kHz stereo s16 in, AAC-LC out at the supported bitrate closest to `bitrate_kbps` (Windows
    // only offers a fixed list, HE-AAC below 128). False on any failure, already logged.
    bool Open(uint32_t bitrate_kbps);

    // One encoded AAC access unit: a raw (non-ADTS) raw_data_block.
    struct Frame {
        std::vector<uint8_t> data;
    };

    // Feeds `frames` interleaved stereo sample frames and appends every AAC frame that is ready.
    // Output is in input order, one frame per kSamplesPerFrame input frames; the encoder may
    // hold the newest back until more input or Drain().
    bool Encode(const int16_t* interleaved, size_t frames, std::vector<Frame>& out);

    // Flushes the frames the encoder is holding (the last one zero-padded to a full frame). The
    // encoder is finished afterwards; Close() it.
    bool Drain(std::vector<Frame>& out);

    // What the MP4 esds box needs. Valid after Open().
    const std::vector<uint8_t>& AudioSpecificConfig() const { return asc_; }

    // What the encoder accepted, which may differ from what was asked for (see Open).
    uint32_t NegotiatedBitrateBps() const { return negotiated_bitrate_bps_; }

    static constexpr uint32_t kSamplesPerFrame = 1024;  // AAC-LC, fixed

    // Decoded frame k covers input frames [k*1024, (k+1)*1024), so AudioTrackHub stamps frame k with
    // the capture time of input frame k*1024 and no correction. Measured on Windows, not the textbook
    // 2112: encode an onset, decode the raw ADTS with ffmpeg (no initial_padding there), diff the
    // onset positions: 1 sample late, with an impulse 2. On Linux 0 (aac_encoder_linux.cpp).
    static constexpr int64_t kMeasuredPrimingDelaySamples = 1;

    void Close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;  // null until opened
    std::vector<uint8_t>  asc_;
    uint32_t              negotiated_bitrate_bps_ = 0;
};

}  // namespace ombra
