#pragma once

// The Clips screen's preview: decodes a clip, plays all its audio tracks as one mix and hands out the
// picture that is due. clip_player_win.cpp: Media Foundation's media engine, drawing on the overlay's
// D3D11 device. clip_player_linux.cpp: FFmpeg and PipeWire, the frames as GTK textures.
//
// UI thread only.

#include "ombra-ui/clip_mix.h"
#include "ombra-ui/ui/canvas.h"
#include "ombra/video_codec.h"

#include <cstdint>
#include <memory>
#include <string>

struct ID3D11Device;

namespace ombra_ui {

class ClipPlayer {
public:
    static std::unique_ptr<ClipPlayer> Make();
    virtual ~ClipPlayer() = default;
    ClipPlayer(const ClipPlayer&) = delete;
    ClipPlayer& operator=(const ClipPlayer&) = delete;

    enum class State { Empty, Loading, Ready, Failed };

    // About how long after Play from a pause the picture and the sound begin to move.
    static constexpr double kStartS = 0.045;

    // `device` (Windows; unused on Linux) must have been created with
    // D3D11_CREATE_DEVICE_VIDEO_SUPPORT; it's made multithread-protected here, as decoding has its own
    // threads. False: no preview.
    // `gains`: the level of each audio track, changed at any time by whoever holds it.
    virtual bool Init(ID3D11Device* device, std::shared_ptr<TrackGains> gains = std::make_shared<TrackGains>()) = 0;
    virtual bool Initialized() const = 0;

    // Starts loading `path`, paused at the first frame. GetState() turns Ready or Failed. A Seek or a
    // Play before then takes effect once it is Ready.
    virtual void Open(const std::wstring& path) = 0;
    virtual void Close() = 0;  // stops and lets go of the file; Open can follow

    virtual State GetState() const = 0;
    virtual const std::wstring& Error() const = 0;

    virtual void Play() = 0;  // at the end: from the loop's start
    virtual void Pause() = 0;
    virtual bool Playing() const = 0;
    virtual void Seek(double seconds) = 0;  // exact: lands on the frame showing at `seconds`, not a nearby keyframe
    virtual double Position() const = 0;
    virtual bool Seeking() const = 0;  // until the frame sought is there to draw
    virtual bool Ended() const = 0;
    virtual double Duration() const = 0;
    virtual void SetMuted(bool muted) = 0;
    virtual bool Muted() const = 0;
    virtual void SetVolume(double volume) = 0;  // 0..1, all tracks together
    virtual double Volume() const = 0;
    // Preview speed, 1 = normal, the pitch kept. Kept across Open like the volume; a save is never affected.
    virtual void SetRate(double rate) = 0;
    virtual double Rate() const = 0;
    // While playing, reaching `end` jumps back to `start` (the trim range plays on a loop).
    virtual void SetLoop(double start, double end) = 0;

    // Frame timer: follows the player's threads and takes the frame that is due, shown at up to
    // `max_w` x `max_h`. True when anything visible changed.
    virtual bool Tick(uint32_t max_w, uint32_t max_h) = 0;
    virtual Image* Frame() const = 0;  // null while there is none to show; may be another one after a Tick
    virtual uint32_t VideoWidth() const = 0;
    virtual uint32_t VideoHeight() const = 0;

    // Whether this system can decode `codec`. Windows needs the Store's AV1 Video Extension or HEVC
    // Video Extensions for those two.
    static bool HasDecoder(ombra::VideoCodec codec);

protected:
    ClipPlayer() = default;
};

}  // namespace ombra_ui
