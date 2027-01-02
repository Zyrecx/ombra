#include "ombra-ui/clip_player.h"

#include "ombra-ui/mix_source.h"
#include "ombra-ui/ui/canvas_d2d.h"

#include "ombra/i18n.h"
#include "ombra/log.h"

#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfmediaengine.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <thread>
#include <vector>

namespace ombra_ui {

using Microsoft::WRL::ComPtr;

// Media Foundation's IMFMediaEngine in frame-server mode, drawing into a texture on the overlay's own
// D3D11 device (so Direct2D draws it with no copy). It demuxes, decodes (DXVA where the GPU can) and
// keeps sound and picture in sync; this class only pumps frames out of it. One engine per overlay
// session, reused for every clip: creating and destroying one per clip leaked ~3 MB each time (probe,
// 2026-10-19), switching sources didn't.
//
// On the UI thread, but for a worker that takes the frames due between two Ticks (Pull).
class MediaPlayer final : public ClipPlayer {
public:
    ~MediaPlayer() override;

    bool Init(ID3D11Device* device, std::shared_ptr<TrackGains> gains) override;
    bool Initialized() const override { return engine_ != nullptr; }
    void Open(const std::wstring& path) override;
    void Close() override;
    State GetState() const override { return state_; }
    const std::wstring& Error() const override { return error_; }
    void Play() override;
    void Pause() override;
    bool Playing() const override;
    void Seek(double seconds) override;
    double Position() const override;
    bool Seeking() const override { return engine_ && state_ == State::Ready && engine_->IsSeeking(); }
    bool Ended() const override { return engine_ && state_ == State::Ready && engine_->IsEnded(); }
    double Duration() const override;
    void SetMuted(bool muted) override;
    bool Muted() const override { return muted_; }
    void SetVolume(double volume) override;
    double Volume() const override { return volume_; }
    void SetRate(double rate) override;
    double Rate() const override { return rate_; }
    void SetLoop(double start, double end) override { loop_start_ = start; loop_end_ = end; }
    bool Tick(uint32_t max_w, uint32_t max_h) override;
    Image* Frame() const override { return have_frame_ ? image_.get() : nullptr; }  // sized to fit Tick's box, aspect kept
    uint32_t VideoWidth() const override { return video_w_; }
    uint32_t VideoHeight() const override { return video_h_; }

private:
    class Notify;
    bool EnsureFrame(UINT max_w, UINT max_h);
    void Pull(bool on);
    void PullFrames();  // the worker
    void ForgetPulled();
    void NotePacing(LONGLONG pts);
    void LogPacing();

    ComPtr<ID3D11Device>         device_;
    ComPtr<IMFDXGIDeviceManager> manager_;
    ComPtr<IMFMediaEngine>       engine_;
    ComPtr<IMFMediaEngineEx>     engine_ex_;
    ComPtr<ID3D11Texture2D>      frame_;
    std::shared_ptr<Image>       image_;  // frame_, to draw
    Notify*                      notify_ = nullptr;
    bool                         mf_started_ = false;

    State        state_ = State::Empty;
    std::wstring error_;
    UINT         video_w_ = 0, video_h_ = 0;
    bool         muted_ = false;
    bool         have_frame_ = false;       // a frame was transferred since the last Open
    bool         play_when_ready_ = false;  // Play() arrived while loading
    double       volume_ = 1.0;
    double       rate_ = 1.0;
    double       start_at_ = 0.0;           // a seek asked for while loading
    double       loop_start_ = 0.0, loop_end_ = 0.0;

    // A clip with more frames than the screen has refreshes: left untaken, they put Media Foundation
    // behind and it skips to the next keyframe, a freeze of up to 2 s. A worker takes them while the clip
    // plays (its own thread, as the UI's can spend a whole refresh in Present); Tick draws the latest.
    std::thread         puller_;  // from the first Play on
    HANDLE              pull_on_ = nullptr, pull_quit_ = nullptr;
    std::mutex          pull_mu_;           // held while either thread takes a frame
    std::atomic<double> pull_rate_{1.0};    // rate_, for the worker
    bool                pulling_ = false;   // under pull_mu_
    LONGLONG            pulled_pts_ = -1;   // under pull_mu_: the frame taken since the last Tick, or -1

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

std::unique_ptr<ClipPlayer> ClipPlayer::Make() { return std::make_unique<MediaPlayer>(); }

// The engine requires a callback; Tick polls GetReadyState/GetError instead of trusting events,
// which can belong to the previous source.
class MediaPlayer::Notify final : public IMFMediaEngineNotify {
public:
    STDMETHODIMP QueryInterface(REFIID riid, void** out) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEngineNotify)) {
            *out = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs_; }
    STDMETHODIMP_(ULONG) Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }
    STDMETHODIMP EventNotify(DWORD, DWORD_PTR, DWORD) override { return S_OK; }

private:
    std::atomic<ULONG> refs_{1};
};

MediaPlayer::~MediaPlayer() {
    if (puller_.joinable()) {
        SetEvent(pull_quit_);
        puller_.join();
    }
    if (pull_on_) CloseHandle(pull_on_);
    if (pull_quit_) CloseHandle(pull_quit_);
    if (engine_) engine_->Shutdown();
    engine_ex_.Reset();
    engine_.Reset();
    image_.reset();
    frame_.Reset();
    manager_.Reset();
    device_.Reset();
    if (notify_) notify_->Release();
    if (mf_started_) MFShutdown();
}

bool MediaPlayer::Init(ID3D11Device* device, std::shared_ptr<TrackGains> gains) {
    if (engine_) return true;
    if (!device || FAILED(MFStartup(MF_VERSION))) return false;
    mf_started_ = true;
    device_ = device;
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(device_.As(&mt))) mt->SetMultithreadProtected(TRUE);

    UINT token = 0;
    if (FAILED(MFCreateDXGIDeviceManager(&token, &manager_)) || FAILED(manager_->ResetDevice(device_.Get(), token))) {
        ombra::Log::Warn("clips: no DXGI device manager; preview unavailable");
        return false;
    }
    ComPtr<IMFMediaEngineClassFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))))
        return false;
    notify_ = new Notify();
    ComPtr<IMFAttributes> attr;
    MFCreateAttributes(&attr, 4);
    attr->SetUnknown(MF_MEDIA_ENGINE_EXTENSION, MakeMixExtension(std::move(gains)).Get());
    attr->SetUnknown(MF_MEDIA_ENGINE_DXGI_MANAGER, manager_.Get());
    attr->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, notify_);
    attr->SetUINT32(MF_MEDIA_ENGINE_VIDEO_OUTPUT_FORMAT, DXGI_FORMAT_B8G8R8A8_UNORM);
    const HRESULT hr = factory->CreateInstance(0, attr.Get(), &engine_);
    if (FAILED(hr)) {
        ombra::Log::Warn("clips: IMFMediaEngine creation failed (0x%08lX); preview unavailable", static_cast<unsigned long>(hr));
        engine_.Reset();
        return false;
    }
    engine_.As(&engine_ex_);
    engine_->SetMuted(muted_);
    engine_->SetVolume(volume_);
    SetRate(rate_);
    return true;
}

void MediaPlayer::Pull(bool on) {
    if (on && !puller_.joinable()) {
        if (!pull_on_) pull_on_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!pull_quit_) pull_quit_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!pull_on_ || !pull_quit_) return;
        puller_ = std::thread([this] { PullFrames(); });
    }
    if (!puller_.joinable()) return;
    std::lock_guard lock(pull_mu_);
    if (pulling_ == on) return;
    pulling_ = on;
    if (on) SetEvent(pull_on_);
    else ResetEvent(pull_on_);
}

void MediaPlayer::ForgetPulled() {
    std::lock_guard lock(pull_mu_);
    pulled_pts_ = -1;
}

void MediaPlayer::PullFrames() {
    ombra::Log::SetThreadName("clip-frames");
    constexpr double kEvery = 20000.0;  // 2 ms, in 100 ns: half a 240 fps clip's frame; as long as one still froze
    const HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) return;
    const HANDLE parked[2] = {pull_quit_, pull_on_}, due[2] = {pull_quit_, timer};
    while (WaitForMultipleObjects(2, parked, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) {
        const LARGE_INTEGER at{.QuadPart = -static_cast<LONGLONG>(kEvery / pull_rate_)};
        if (!SetWaitableTimer(timer, &at, 0, nullptr, nullptr, FALSE) ||
            WaitForMultipleObjects(2, due, FALSE, INFINITE) != WAIT_OBJECT_0 + 1)
            break;
        std::lock_guard lock(pull_mu_);
        LONGLONG pts = 0;
        if (pulling_ && engine_->OnVideoStreamTick(&pts) == S_OK) pulled_pts_ = pts;
    }
    CloseHandle(timer);
}

void MediaPlayer::Open(const std::wstring& path) {
    if (!engine_) return;
    Pull(false);
    ForgetPulled();
    LogPacing();
    state_ = State::Loading;
    play_when_ready_ = false;
    start_at_ = 0.0;
    error_.clear();
    have_frame_ = false;
    loop_start_ = loop_end_ = 0.0;
    engine_->Pause();
    BSTR url = SysAllocString(path.c_str());
    engine_->SetSource(url);
    SysFreeString(url);
}

void MediaPlayer::Close() {
    if (!engine_) return;
    Pull(false);
    ForgetPulled();
    LogPacing();
    engine_->Pause();
    // An empty source unloads the file (and its decoder surfaces) but keeps the engine.
    engine_->SetSource(nullptr);
    state_ = State::Empty;
    have_frame_ = false;
}

void MediaPlayer::Play() {
    if (!engine_) return;
    if (state_ == State::Loading) {  // Space right after opening a clip: play once it's loaded
        play_when_ready_ = true;
        return;
    }
    if (state_ != State::Ready) return;
    if (engine_->IsEnded()) engine_->SetCurrentTime(loop_end_ > loop_start_ ? loop_start_ : 0.0);
    engine_->Play();
    Pull(true);  // not left to Tick: the engine waiting at a cut's join plays before it is ticked
}

void MediaPlayer::Pause() {
    play_when_ready_ = false;
    Pull(false);  // a frame it took stays for the next Tick to draw: it is the one paused on
    if (engine_) engine_->Pause();
    LogPacing();
}

bool MediaPlayer::Playing() const {
    if (engine_ && state_ == State::Loading) return play_when_ready_;
    return engine_ && state_ == State::Ready && !engine_->IsPaused() && !engine_->IsEnded();
}

void MediaPlayer::Seek(double seconds) {
    if (state_ == State::Loading) start_at_ = (std::max)(0.0, seconds);
    if (!engine_ || state_ != State::Ready) return;
    LogPacing();
    const double t = std::clamp(seconds, 0.0, Duration());
    // Normal (exact) mode said explicitly: frame stepping relies on it, and approximate would snap
    // to a keyframe.
    if (!engine_ex_ || FAILED(engine_ex_->SetCurrentTimeEx(t, MF_MEDIA_ENGINE_SEEK_MODE_NORMAL))) engine_->SetCurrentTime(t);
    ForgetPulled();
}

double MediaPlayer::Position() const { return engine_ && state_ == State::Ready ? engine_->GetCurrentTime() : 0.0; }

double MediaPlayer::Duration() const {
    if (!engine_ || state_ != State::Ready) return 0.0;
    const double d = engine_->GetDuration();
    return std::isfinite(d) ? d : 0.0;
}

void MediaPlayer::SetMuted(bool muted) {
    muted_ = muted;
    if (engine_) engine_->SetMuted(muted);
}

void MediaPlayer::SetVolume(double volume) {
    volume_ = std::clamp(volume, 0.0, 1.0);
    if (engine_) engine_->SetVolume(volume_);
}

void MediaPlayer::SetRate(double rate) {
    rate_ = rate;
    pull_rate_ = rate;
    pacing_.last_pts = -1;
    if (!engine_) return;
    // The default rate is what a new source starts at; the other is the one playing now.
    engine_->SetDefaultPlaybackRate(rate_);
    engine_->SetPlaybackRate(rate_);
}

bool MediaPlayer::EnsureFrame(UINT max_w, UINT max_h) {
    if (!video_w_ || !video_h_ || !max_w || !max_h) return false;
    const double scale = (std::min)({1.0, double(max_w) / video_w_, double(max_h) / video_h_});
    const UINT w = (std::max)(2u, static_cast<UINT>(std::lround(video_w_ * scale)));
    const UINT h = (std::max)(2u, static_cast<UINT>(std::lround(video_h_ * scale)));
    if (frame_) {
        D3D11_TEXTURE2D_DESC d{};
        frame_->GetDesc(&d);
        if (d.Width == w && d.Height == h) return true;
        image_.reset();
        frame_.Reset();
    }
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = w;
    desc.Height = h;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &frame_))) return false;
    ComPtr<IDXGISurface> surface;
    if (SUCCEEDED(frame_.As(&surface))) image_ = ImageOf(surface.Get());
    if (!image_) {
        frame_.Reset();
        return false;
    }
    have_frame_ = false;  // a new texture holds nothing until the next transfer
    return true;
}

bool MediaPlayer::Tick(uint32_t max_w, uint32_t max_h) {
    if (!engine_ || state_ == State::Empty) return false;
    bool changed = false;

    // State comes from the engine itself, not from the notify flags: switching clips quickly, the
    // previous source's late events (an error from unloading it, its LOADEDDATA) would otherwise be
    // read as the new clip's.
    auto source_error = [this]() -> USHORT {
        ComPtr<IMFMediaError> err;
        if (FAILED(engine_->GetError(&err)) || !err) return MF_MEDIA_ENGINE_ERR_NOERROR;
        return err->GetErrorCode();
    };
    if (state_ == State::Loading) {
        if (const USHORT code = source_error(); code != MF_MEDIA_ENGINE_ERR_NOERROR) {
            ComPtr<IMFMediaError> err;
            engine_->GetError(&err);
            const HRESULT hr = err ? err->GetExtendedErrorCode() : E_FAIL;
            state_ = State::Failed;
            wchar_t buf[96];
            swprintf_s(buf, L"This clip can't be played (error %u, 0x%08lX)", code, static_cast<unsigned long>(hr));
            error_ = buf;
            ombra::Log::Warn("clips: media engine error %u hr=0x%08lX", code, static_cast<unsigned long>(hr));
            return true;
        }
        const USHORT ready = engine_->GetReadyState();
        if (ready < MF_MEDIA_ENGINE_READY_HAVE_METADATA) return false;
        DWORD w = 0, h = 0;
        engine_->GetNativeVideoSize(&w, &h);
        video_w_ = w;
        video_h_ = h;
        if (ready < MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA) return false;
        state_ = State::Ready;
        if (play_when_ready_) {
            play_when_ready_ = false;
            engine_->Play();
        }
        if (start_at_ > 0.0) Seek(start_at_);
        changed = true;
    }
    if (state_ != State::Ready) return changed;

    if (source_error() != MF_MEDIA_ENGINE_ERR_NOERROR) {
        state_ = State::Failed;
        Pull(false);
        error_ = N_(L"Playback stopped with an error");  // translated where it's drawn (clips_screen.cpp)
        return true;
    }
    if (loop_end_ > loop_start_ && !engine_->IsPaused() && engine_->GetCurrentTime() >= loop_end_) {
        engine_->SetCurrentTime(loop_start_);
        ForgetPulled();
        pacing_.last_pts = -1;
    }

    LONGLONG pts = 0;
    Pull(Playing());
    if (!EnsureFrame(max_w, max_h)) return changed;
    std::lock_guard lock(pull_mu_);  // the frame drawn is the one pts names
    bool new_frame = engine_->OnVideoStreamTick(&pts) == S_OK;
    if (!new_frame && pulled_pts_ >= 0) {
        new_frame = true;
        pts = pulled_pts_;
    }
    pulled_pts_ = -1;
    if (new_frame || !have_frame_) {
        D3D11_TEXTURE2D_DESC d{};
        frame_->GetDesc(&d);
        const MFVideoNormalizedRect src{0.0f, 0.0f, 1.0f, 1.0f};
        const RECT dst{0, 0, static_cast<LONG>(d.Width), static_cast<LONG>(d.Height)};
        const MFARGB border{0, 0, 0, 255};
        if (SUCCEEDED(engine_->TransferVideoFrame(frame_.Get(), &src, &dst, &border))) {
            have_frame_ = true;
            changed = true;
            if (new_frame && !engine_->IsPaused() && rate_ == 1.0) NotePacing(pts);
        }
    }
    return changed;
}

void MediaPlayer::NotePacing(LONGLONG pts) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    Pacing& p = pacing_;
    if (p.last_pts >= 0 && pts > p.last_pts) {
        const LONGLONG step = pts - p.last_pts;
        if (!p.frame_step || step < p.frame_step) p.frame_step = step;
        if (step * 2 > p.frame_step * 3) p.skipped += static_cast<uint32_t>((step + p.frame_step / 2) / p.frame_step - 1);
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        p.wall_ms.push_back(static_cast<float>(double(now.QuadPart - p.last_qpc) * 1000.0 / double(f.QuadPart)));
        ++p.frames;
    }
    p.last_pts = pts;
    p.last_qpc = now.QuadPart;
}

void MediaPlayer::LogPacing() {
    Pacing& p = pacing_;
    if (p.frames >= 30 && p.frame_step > 0) {
        std::vector<float> w = p.wall_ms;
        std::sort(w.begin(), w.end());
        double mean = 0.0, var = 0.0;
        for (float v : w) mean += v;
        mean /= double(w.size());
        for (float v : w) var += (v - mean) * (v - mean);
        ombra::Log::Info("clips: played %u frames at %.1f fps, %u skipped; interval mean %.1f sd %.1f "
                         "p5 %.1f p95 %.1f max %.1f ms",
                         p.frames, 1e7 / double(p.frame_step), p.skipped, mean, std::sqrt(var / double(w.size())),
                         w[w.size() * 5 / 100], w[w.size() * 95 / 100], w.back());
    }
    p = Pacing{};
}

bool ClipPlayer::HasDecoder(ombra::VideoCodec codec) {
    const GUID& subtype = codec == ombra::VideoCodec::AV1    ? MFVideoFormat_AV1
                          : codec == ombra::VideoCodec::HEVC ? MFVideoFormat_HEVC
                                                             : MFVideoFormat_H264;
    MFT_REGISTER_TYPE_INFO in{MFMediaType_Video, subtype};
    IMFActivate** acts = nullptr;
    UINT32 count = 0;
    if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_ALL, &in, nullptr, &acts, &count))) return false;
    for (UINT32 i = 0; i < count; ++i) acts[i]->Release();
    CoTaskMemFree(acts);
    return count > 0;
}

}  // namespace ombra_ui
