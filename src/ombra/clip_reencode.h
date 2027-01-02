// Frame-exact trims: [start_s, end_s) of a saved clip decoded on the GPU (Media Foundation's
// source reader, DXVA) and encoded again with the engine's encoders, on one adapter. A trim that
// starts on a keyframe doesn't need this: TrimClip copies the stream.
//
// Chosen over smart-cut (re-encoding only the lead-in GOP): NVENC re-encodes a 30 s 1080p30
// clip in ~1.5 s at VMAF ~99 against the source,
// and one path also serves crop and other export formats later.
//
// Runs in `ombra.exe export` (export_command.cpp), never inside the resident engine or the overlay.
#pragma once

#include "ombra/clip_edits.h"
#include "ombra/clip_file.h"
#include "ombra/clip_save_plan.h"
#include "ombra/clip_ranges.h"
#include "ombra/encoder.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

class FramePass;

struct ReencodeOptions {
    std::string    adapter = "auto";  // encode.adapter
    // encode.preset and friends. `codec` is ignored: the output keeps the source's codec when the
    // chosen encoder has it (x264 and a GPU without AV1 give H.264).
    EncoderOptions encoder;
    uint32_t       keyframe_sec = 2;  // encode.keyframe_sec, so the output trims again on its own keyframes
    std::string    av1_unaligned = "pad";
    // The part of the picture to keep, in the clip's pixels (FitCrop); off: all of it.
    ClipCrop       crop;
    // At most this many bytes, 0 for the source's own rate: a lower rate, a smaller picture where that
    // looks better (PlanSmallFile), the audio as one track. Encoded again if a try comes out larger.
    uint64_t       max_bytes = 0;
    std::optional<VideoCodec> codec;  // instead of the source's
    std::vector<float> gains;         // per audio track, 1 as recorded
    // The range starts on a keyframe and only the audio changes: the video's frames are copied.
    bool           copy_video = false;
    // False makes the decoder return system-memory frames, as one without DXVA for the clip does
    // (tests).
    bool           gpu_decode = true;
    // Changes the frames between decode and encode (frame_pass.h); the output runs at its rate.
    FramePass*     pass = nullptr;
    // A file already open for writing (a Win32 HANDLE, the caller's) that gets the clip instead of
    // `dst`; `dst` then only names the scratch file beside it.
    void*          output = nullptr;
};

// Called after every frame, with the ticks of the range written so far: `done` reaches `total` at the
// last one. Returning false cancels: the partial output is deleted and the result says "cancelled".
using ReencodeProgress = std::function<bool(uint32_t done, uint32_t total)>;

// As TrimClip, but the output starts at `start_s`, to the nearest tick, on the frame on screen then
// (a frame held since before it, as over a GPU hang, keeps only the rest of its time). The encoder
// probes must have run in this process (ProbeEncoders) for AMD or Intel to be eligible. Never dies.
TrimResult ReencodeClip(const std::wstring& src, const std::wstring& dst, double start_s, double end_s,
                        const std::vector<bool>* keep_audio, const ReencodeOptions& options,
                        const ReencodeProgress& progress = {});

// The same for several parts of the clip (any order, CleanRanges), joined with no gap: one encode
// over all of them, the audio decoded and joined to the sample (clip_audio_join.h). The result's
// start and end are the first part's start and the last one's end. A frame pass takes one part.
TrimResult ReencodeClip(const std::wstring& src, const std::wstring& dst, std::vector<ClipRange> ranges,
                        const std::vector<bool>* keep_audio, const ReencodeOptions& options,
                        const ReencodeProgress& progress = {});

}  // namespace ombra
