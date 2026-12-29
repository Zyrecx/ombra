// Unsaved edits of saved clips (the kept range, the parts cut out, the audio tracks' levels, the crop), in
// clip-edits.json in the data folder: ombra-ui ends with its overlay, so an edit held only in
// memory would be lost to every alt-tab. UI thread only; ombra-ui is the file's one writer.
#pragma once

#include "ombra/clip_ranges.h"
#include "ombra/video_codec.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ombra {

enum class CropShape { Original, Vertical, Square, Free };  // Vertical: 9:16

// The part of the picture that is kept, in the clip's own pixels. Original: all of it.
struct ClipCrop {
    CropShape shape = CropShape::Original;
    uint32_t  x = 0, y = 0, w = 0, h = 0;

    bool On() const { return shape != CropShape::Original && w && h; }
    bool operator==(const ClipCrop&) const = default;
};

// Encoders refuse smaller pictures (NVENC H.264: 145 x 49).
constexpr uint32_t kMinCropPx = 160;
// The largest frame of `shape` in a `w` x `h` picture, centred on `keep`'s centre when that is on.
// Free starts from `keep`, else the whole picture. Even numbers throughout.
ClipCrop CropFor(CropShape shape, uint32_t w, uint32_t h, const ClipCrop& keep = {});
// `crop` moved and cut to lie inside the picture, on even pixels, no smaller than kMinCropPx a side
// and in its shape. Original for a picture too small to crop.
ClipCrop FitCrop(ClipCrop crop, uint32_t w, uint32_t h);

// `from` with the edges on side (`ex`, `ey`) moved by (`dx`, `dy`) picture pixels, the others staying
// where they are: -1 left or top, 1 right or bottom, 0 neither. (0, 0) moves the frame whole. A shape
// other than Free keeps its shape and takes corners only.
ClipCrop DragCrop(const ClipCrop& from, int ex, int ey, double dx, double dy, uint32_t w, uint32_t h);

constexpr float kMaxTrackGain = 2.0f;

struct ClipEdit {
    double            in = 0.0, out = 0.0;  // seconds, presentation time
    std::vector<bool> tracks;               // per audio track, file order: whether it is kept
    // The clip split at these times, in order, whatever in and out are: moving an end over a split
    // and back loses nothing. `removed`: per part, one more than the splits; empty when no split.
    std::vector<double> splits;
    std::vector<bool>   removed;
    // Per audio track, 1 as recorded; what is past the end is 1. Apart from `tracks`, so switching a
    // track back on brings its level back.
    std::vector<float>  gains;
    ClipCrop            crop;

    float Gain(size_t track) const { return track < gains.size() ? gains[track] : 1.0f; }
    void  SetGain(size_t track, float gain);  // 0 to kMaxTrackGain
    float Heard(size_t track) const { return track < tracks.size() && !tracks[track] ? 0.0f : Gain(track); }
    // A kept track that isn't at its recorded level, so its audio has to be encoded again.
    bool  LevelsChanged() const;

    size_t    Parts() const { return splits.size() + 1; }
    size_t    PartAt(double s) const;                      // a split belongs to the part after it
    ClipRange Part(size_t part, double duration_s) const;  // whole, not cut to in and out
    bool      Removed(size_t part) const { return part < removed.size() && removed[part]; }
    // What a save writes and the preview plays: the parts not removed, inside in and out.
    std::vector<ClipRange> Kept(double duration_s, double min_s) const;

    // Each changes nothing and says false where it can't: a split nearer than `min_s` to another one,
    // to in or to out; removing the last part that is kept.
    bool SplitAt(double s, double min_s);
    bool SetRemoved(size_t part, bool remove, double duration_s, double min_s);

    bool operator==(const ClipEdit&) const = default;
};

// What the last save to a size used, offered again on the next clip.
struct SizeChoice {
    uint32_t                  mb = 50;
    std::optional<VideoCodec> codec;  // H.264 or AV1; none chosen: the clip's own
    bool operator==(const SizeChoice&) const = default;
};

class ClipEdits {
public:
    void Load();
    // `path`'s edit. None when the file's size isn't the one the edit was made on: Replace gives a
    // new file the original's name and times.
    std::optional<ClipEdit> Find(const std::wstring& path) const;
    // Whether Find has one for `path` at `bytes`, without asking the disk.
    bool Has(const std::wstring& path, uint64_t bytes) const;
    // These write the file when something changed.
    void Keep(const std::wstring& path, const ClipEdit& edit);
    void Drop(const std::wstring& path);
    void Move(const std::wstring& from, const std::wstring& to);  // the clip was renamed
    const SizeChoice& Size() const { return size_; }
    void SetSize(const SizeChoice& size);

private:
    struct Entry {
        std::wstring path;
        uint64_t     bytes = 0;
        ClipEdit     edit;
    };
    void Reload();  // when the last Load couldn't read the file, so a write doesn't empty it
    bool Erase(const std::wstring& path);
    void Write() const;
    std::vector<Entry> entries_;  // oldest first
    SizeChoice         size_;
    bool               unread_ = false;  // the file is there but couldn't be read
};

std::wstring ClipEditsPath();  // empty without a data folder

// The clip that was open when the user switched away from the overlay, for the next one to open it
// again: clip-left.json in the data folder.
struct LeftClip {
    std::wstring path;
    double       at_s = 0.0;  // the playhead
    int          size = 0;    // ClipsScreen::SizeGoal
};
// Past this the overlay opens on Home as usual: long after, it is wanted for something else.
constexpr uint64_t kLeftClipMs = 10 * 60 * 1000;
void KeepLeftClip(const LeftClip& clip, uint64_t now_ms);  // any clock that outlives the process
// Once: the file goes, whatever it says. None past kLeftClipMs or when the clip is gone.
std::optional<LeftClip> TakeLeftClip(uint64_t now_ms);

}  // namespace ombra
