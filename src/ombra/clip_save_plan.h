// What a save of an edited clip has to do, worked out ahead: which audio tracks it encodes again and
// the picture size and rates that fit a file size. The overlay shows this and `ombra.exe export`
// does it, from the same functions.
#pragma once

#include "ombra/clip_file.h"
#include "ombra/video_codec.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ombra {

struct AudioLevels {
    std::vector<float> gains;            // per audio track in file order, 1 as recorded and past the end
    bool               mix = false;      // the kept tracks as one, which every player and site plays
    uint32_t           mix_kbps = 160;

    float Gain(size_t track) const { return track < gains.size() ? gains[track] : 1.0f; }
};

// Whether a save of `parts` parts decodes the track, rather than copying its frames. `keep_audio` as
// TrimClip's.
bool AudioDecoded(size_t track, size_t tracks, size_t parts, const std::vector<bool>* keep_audio, const AudioLevels& levels);
bool AudioKept(const std::vector<bool>* keep_audio, size_t track);

struct SmallFilePlan {
    bool     fits = false;  // false: too long for that size at any picture worth watching
    uint32_t width = 0, height = 0;
    uint32_t video_kbps = 0, audio_kbps = 0;
};
// The picture (`width` x `height` or a step down, never up) and the rates for `seconds` of video in at
// most `max_bytes`. `source_kbps`: the clip's own video rate, for `width` x `height` in `codec`; no more
// is spent. `audio`: whether there is any, as one track.
// `rate`: how much of the video rate to use, for another try after a file came out too big. The picture
// follows it down: an encoder has a least it needs for a picture, whatever rate it is asked for.
SmallFilePlan PlanSmallFile(uint64_t max_bytes, double seconds, uint32_t width, uint32_t height, double fps, VideoCodec codec,
                            uint32_t source_kbps, bool audio, double rate = 1.0);

// As much of the clip's own video rate as a `width` x `height` part of its picture takes.
uint32_t KeptKbps(const ClipInfo& info, uint32_t width, uint32_t height);
// PlanSmallFile for that part of the clip's picture.
SmallFilePlan PlanSmallClip(const ClipInfo& info, uint32_t width, uint32_t height, double seconds, uint64_t max_bytes,
                            VideoCodec codec, bool audio, double rate = 1.0);

}  // namespace ombra
