// The audio of a clip saved with changes: parts joined, a track louder or quieter, tracks mixed into
// one. AAC frames are 1024 samples and each overlaps the next, so none of that can be done by copying
// frames: the tracks it touches are decoded, put together to the sample and encoded again.
#pragma once

#include "ombra/clip_file.h"
#include "ombra/clip_save_plan.h"
#include "ombra/mux.h"

#include <string>
#include <vector>

namespace ombra {

// [start_s, end_s) of the source, playing from out_s of the output.
struct JoinSpan {
    double start_s = 0.0;
    double end_s   = 0.0;
    double out_s   = 0.0;
};

// Whether JoinClipAudio takes the clip's kept tracks, asked before the video is encoded. False with
// `error` set.
bool CanJoinClipAudio(const ClipInfo& info, size_t parts, const std::vector<bool>* keep_audio, const AudioLevels& levels,
                      std::string& error);

// Every kept audio track of `src` (as TrimClip's `keep_audio`), `spans` in output order. Each span is
// placed by its own out_s, so an error can't add up over many joins; silence where a track has
// nothing. A few milliseconds fade at each join, or it clicks. A track with nothing in any span is
// left out. What goes over full scale is turned down (limiter.h). The caller has COM initialized.
// False with `error` set.
bool JoinClipAudio(const std::wstring& src, const std::vector<JoinSpan>& spans, const std::vector<bool>* keep_audio,
                   const AudioLevels& levels, std::vector<MuxAudioTrack>& out, std::string& error);

}  // namespace ombra
