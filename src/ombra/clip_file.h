// Reading and trimming saved clips: the MP4s MuxWriteMp4 writes (and ffmpeg stream copies of
// them). Not a general MP4 demuxer: one video track (avc1/hvc1/hev1/av01), AAC audio tracks, no B-frames,
// no fragments. Used by ombra-ui's Clips screen, off the UI thread.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "ombra/mux.h"
#include "ombra/video_codec.h"

namespace ombra {

struct ClipInfo {
    VideoCodec          codec = VideoCodec::H264;
    uint32_t            width = 0, height = 0;   // the sample entry's coded size
    // The image inside it (MuxPicture): smaller than the coded size where the encoder padded.
    uint32_t            picture_width = 0, picture_height = 0;
    double              fps = 0.0;
    double              duration_s = 0.0;        // the video track's
    uint64_t            video_bytes = 0;         // every video sample's size, summed
    size_t              video_frames = 0;        // fewer than duration_s * fps where a frame is held
    std::vector<double> keyframes_s;             // presentation time of every sync sample
    std::vector<std::string> audio_track_names;  // hdlr names ("Desktop", "Mic")
    // Per audio track: 48 kHz stereo AAC-LC, as every save's is. Another tool's clip may differ, and
    // then its parts can't be joined (clip_audio_join.h).
    std::vector<bool>   audio_joinable;
    // Presentation time of video media time 0 (the video edit list; 0 in every save). Media
    // Foundation ignores edit lists, so a decoded frame's presentation time is its sample time plus
    // this.
    double              video_offset_s = 0.0;
    // The "markers" tag's JSON (MarkersForFile, marker.h) as stored; empty: none.
    std::string         markers_json;
};

// Parses the moov box only (a few small reads). False with `error` set for anything this reader
// doesn't handle.
bool ReadClipInfo(const std::wstring& path, ClipInfo& out, std::string* error = nullptr);

struct TrimResult {
    bool        ok = false;
    double      start_s = 0.0;  // where the output really starts: a keyframe at or before the request
    double      end_s = 0.0;
    std::string error;
};

// The audio TrimClip would write for [start_s, end_s), for a writer that makes its own video
// (ReencodeClip). `first_at`: per track, where its first frame starts, in samples from start_s:
// negative by its lead-in, positive for a track that starts later. False with `error` set.
bool ReadClipAudio(const std::wstring& src, double start_s, double end_s, const std::vector<bool>* keep_audio,
                   std::vector<MuxAudioTrack>& out, std::string& error, std::vector<int64_t>* first_at = nullptr);

// Makes the audio of [start_s, end_s). False with `error` set.
using ClipAudioReader = std::function<bool(double start_s, double end_s, std::vector<MuxAudioTrack>& out, std::string& error)>;

// Writes [start_s, end_s) of `src` to `dst` without re-encoding: video from the last keyframe at
// or before start_s up to the first tick at or after end_s, every audio track cut to match (its
// first frame's lead-in trimmed by an edit list, as a save does). Holds the kept samples in memory.
// The source's markers come along, shifted to the output's start (CutFileMarkers).
// `keep_audio`, if given, says per audio track (file order, as ClipInfo::audio_track_names) whether
// it goes into the output; tracks past its end are kept.
// `read_audio` makes the audio instead, for a save that changes it (JoinClipAudio).
TrimResult TrimClip(const std::wstring& src, const std::wstring& dst, double start_s, double end_s,
                    const std::vector<bool>* keep_audio = nullptr, const ClipAudioReader& read_audio = {});

// What a moov says its tracks are, samples or not: a recording's opening moov (Mp4FragmentedWriter)
// has none, so ReadClipInfo can't read it, but it carries every format the finished file needs.
struct MoovFormats {
    VideoCodec           codec = VideoCodec::H264;
    uint32_t             width = 0, height = 0;  // the sample entry's coded size
    MuxPicture           picture;                // the clean aperture, else the coded size
    uint32_t             video_timescale = 0;
    std::vector<uint8_t> video_config;           // avcC / hvcC / av1C payload
    std::vector<MuxAudioTrack> audio;            // in file order; skip_samples from the edit list
    bool                 fragmented = false;     // has mvex
};
// `moov`: the moov box's payload. False with `error` for anything but one video track (avc1/hvc1/hev1/av01)
// followed by AAC tracks.
bool ParseMoovFormats(const uint8_t* moov, size_t size, MoovFormats& out, std::string* error = nullptr);

}  // namespace ombra
