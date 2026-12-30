#pragma once

// Small pictures read from a clip's file: the grid's thumbnails and the editor's timeline. Decoded
// in software, so a sleeping GPU stays asleep. clip_pictures_win.cpp and clip_pictures_linux.cpp.

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ombra_ui {

struct ClipPicture {
    std::vector<uint8_t> bgra;  // rows top down, w * 4 bytes each; empty: none
    uint32_t w = 0, h = 0;
};

// A clip's thumbnail, no smaller than w x h unless the video is. On Windows it is Explorer's own.
bool ClipThumbnail(const std::wstring& path, uint32_t w, uint32_t h, ClipPicture& out);

// Pictures at chosen times of one clip, each covering w x h, never enlarged. Used by one thread,
// from making it to its end; the file stays open meanwhile.
class ClipPictureReader {
public:
    ClipPictureReader(const std::wstring& path, uint32_t w, uint32_t h);
    ~ClipPictureReader();
    ClipPictureReader(const ClipPictureReader&) = delete;
    ClipPictureReader& operator=(const ClipPictureReader&) = delete;

    bool IsOpen() const;
    // The keyframe before at_s, or, with `on`, the frame at at_s, read on from where the last one
    // ended. False also once `stop` is set.
    bool Read(double at_s, bool on, const std::atomic<bool>& stop, ClipPicture& out);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Puts the calling thread behind the rest of the system's work, for good.
void LowerThreadPriority();

}  // namespace ombra_ui
