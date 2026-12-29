#pragma once

// The Clips screen's preview: Media Foundation's IMFMediaEngine in frame-server mode, drawing into
// a texture on the overlay's own D3D11 device (so Direct2D draws it with no copy). It demuxes,
// decodes (DXVA where the GPU can), plays every audio track and keeps them in sync; this class only
// pumps frames out of it. One engine per overlay session, reused for every clip: creating and
// destroying one per clip leaked ~3 MB each time (probe, 2026-10-19), switching sources didn't.
//
// UI thread only, but for a worker that takes the frames due between two Ticks (Pull).

#include "ombra-ui/mix_source.h"

#include <windows.h>
#include <d3d11.h>
#include <mfmediaengine.h>
#include <wrl/client.h>

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ombra_ui {

class ClipPlayer {
public:
    ClipPlayer();
    ~ClipPlayer();
    ClipPlayer(const ClipPlayer&) = delete;
    ClipPlayer& operator=(const ClipPlayer&) = delete;

    enum class State { Empty, Loading, Ready, Failed };

    // `device` must have been created with D3D11_CREATE_DEVICE_VIDEO_SUPPORT; it's made
    // multithread-protected here (the engine decodes on its own threads). False: no preview.
    // `gains`: the level of each audio track, changed at any time by whoever holds it.
    bool Init(ID3D11Device* device, std::shared_ptr<TrackGains> gains = std::make_shared<TrackGains>());
    bool Initialized() const { return engine_ != nullptr; }

    // Starts loading `path`, paused at the first frame. State() turns Ready or Failed. A Seek, a
    // Play or a SetAudioTrackEnabled before then takes effect once it is Ready.
    void Open(const std::wstring& path);
    void Close();  // stops and unloads; the engine stays for the next Open

    State GetState() const { return state_; }
    const std::wstring& Error() const { return error_; }

    void Play();
    void Pause();
    bool Playing() const;
    void Seek(double seconds);  // exact: lands on the frame showing at `seconds`, not a nearby keyframe
    double Position() const;
    bool Seeking() const { return engine_ && state_ == State::Ready && engine_->IsSeeking(); }
    bool Ended() const { return engine_ && state_ == State::Ready && engine_->IsEnded(); }
    double Duration() const;
    void SetMuted(bool muted);
    bool Muted() const { return muted_; }
    void SetVolume(double volume);  // 0..1, all tracks together
    double Volume() const { return volume_; }
    // Preview speed, 1 = normal. Kept across Open like the volume; a save is never affected.
    void SetRate(double rate);
    double Rate() const { return rate_; }
    // While playing, reaching `end` jumps back to `start` (the trim range plays on a loop).
    void SetLoop(double start, double end) { loop_start_ = start; loop_end_ = end; }

    // Frame timer: polls the engine's events and, when a new frame is due, copies it into a
    // texture sized to fit `max_w` x `max_h` (aspect kept). True when anything visible changed.
    bool Tick(UINT max_w, UINT max_h);
    ID3D11Texture2D* Frame() const { return frame_.Get(); }
    // Bumped whenever Frame() is replaced by a new texture (a cached D2D bitmap must be rebuilt).
    uint64_t FrameGeneration() const { return frame_generation_; }
    UINT VideoWidth() const { return video_w_; }
    UINT VideoHeight() const { return video_h_; }

    // True when Media Foundation has a decoder for `subtype` (MFVideoFormat_AV1: the Store's AV1
    // Video Extension; MFVideoFormat_HEVC: the HEVC Video Extensions).
    static bool HasDecoder(const GUID& subtype);

private:
    class Notify;
    bool EnsureFrame(UINT max_w, UINT max_h);
    void Pull(bool on);
    void PullFrames();  // the worker
    void ForgetPulled();
    void NotePacing(LONGLONG pts);
    void LogPacing();

    Microsoft::WRL::ComPtr<ID3D11Device>          device_;
    Microsoft::WRL::ComPtr<IMFDXGIDeviceManager>  manager_;
    Microsoft::WRL::ComPtr<IMFMediaEngine>        engine_;
    Microsoft::WRL::ComPtr<IMFMediaEngineEx>      engine_ex_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>       frame_;
    Notify*                                       notify_ = nullptr;
    bool                                          mf_started_ = false;

    State        state_ = State::Empty;
    std::wstring error_;
    UINT         video_w_ = 0, video_h_ = 0;
    uint64_t     frame_generation_ = 0;
    bool         muted_ = false;
    bool         have_frame_ = false;  // a frame was transferred since the last Open/Seek
    bool         play_when_ready_ = false;   // Play() arrived while loading
    double       volume_ = 1.0;
    double       rate_ = 1.0;
    double             start_at_ = 0.0;      // a seek asked for while loading
    double       loop_start_ = 0.0, loop_end_ = 0.0;

    // A clip with more frames than the screen has refreshes: left untaken, they put Media Foundation
    // behind and it skips to the next keyframe, a freeze of up to 2 s. A worker takes them while the clip
    // plays (its own thread, as the UI's can spend a whole refresh in Present); Tick draws the latest.
    std::thread           puller_;     // from the first Play on
    HANDLE                pull_on_ = nullptr, pull_quit_ = nullptr;
    std::mutex            pull_mu_;    // held while either thread takes a frame
    std::atomic<double>   pull_rate_{1.0};       // rate_, for the worker
    bool                  pulling_ = false;      // under pull_mu_
    LONGLONG              pulled_pts_ = -1;      // under pull_mu_: the frame taken since the last Tick, or -1

    // Playback pacing, logged when a stretch of playback ends (pause, seek, close): frames shown,
    // frames the clock skipped (a pts step over 1.5x the clip's frame step) and how evenly the
    // shown frames were spaced in wall time.
    struct Pacing {
        LONGLONG last_pts = -1;
        LONGLONG frame_step = 0;     // smallest pts step seen (100 ns)
        int64_t  last_qpc = 0;
        uint32_t frames = 0, skipped = 0;
        std::vector<float> wall_ms;  // interval before each shown frame
    } pacing_;
};

}  // namespace ombra_ui
