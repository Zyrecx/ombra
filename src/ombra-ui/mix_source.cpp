#include "ombra-ui/mix_source.h"

#include "ombra/limiter.h"
#include "ombra/log.h"

#include <mfapi.h>
#include <mferror.h>
#include <mfreadwrite.h>
#include <wrl/implements.h>

#include <algorithm>
#include <cmath>
#include <mutex>
#include <string>
#include <vector>

namespace ombra_ui {

namespace {

using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

constexpr UINT32  kRate      = 48000;
constexpr UINT32  kChannels  = 2;
constexpr int64_t kChunk     = kRate / 50;            // 20 ms: how fine a level change lands
constexpr int64_t kPreroll   = kRate / 20;            // an AAC frame needs the one before it
constexpr float   kGainStep  = 1.0f / (kRate / 100);  // a level crosses 0..1 in 10 ms, or it clicks

int64_t ToFrames(LONGLONG hns) { return static_cast<int64_t>(std::llround(static_cast<double>(hns) * kRate / 1e7)); }
LONGLONG ToHns(int64_t frames) { return static_cast<LONGLONG>(frames) * 10'000'000 / kRate; }

HRESULT PcmType(ComPtr<IMFMediaType>& type) {
    HRESULT hr = MFCreateMediaType(&type);
    if (FAILED(hr)) return hr;
    type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
    type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kChannels);
    type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kRate);
    type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
    type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kChannels * 4);
    type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, kRate * kChannels * 4);
    return type->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
}

bool IsKind(IMFStreamDescriptor* sd, const GUID& kind) {
    ComPtr<IMFMediaTypeHandler> types;
    GUID major{};
    return SUCCEEDED(sd->GetMediaTypeHandler(&types)) && SUCCEEDED(types->GetMajorType(&major)) && major == kind;
}

// The clip's tracks decoded and mixed from any time on. One caller at a time.
class Mixer {
public:
    HRESULT Open(const std::wstring& path, std::shared_ptr<TrackGains> gains) {
        gains_ = std::move(gains);
        HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader_);
        if (FAILED(hr)) return hr;
        reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        ComPtr<IMFMediaSource> source;
        ComPtr<IMFPresentationDescriptor> pd;
        if (FAILED(hr = reader_->GetServiceForStream(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), GUID_NULL, IID_PPV_ARGS(&source))) ||
            FAILED(hr = source->CreatePresentationDescriptor(&pd)))
            return hr;
        DWORD streams = 0;
        pd->GetStreamDescriptorCount(&streams);
        hr = MF_E_INVALIDSTREAMNUMBER;
        for (DWORD i = 0; i < streams; ++i) {
            BOOL on = FALSE;
            ComPtr<IMFStreamDescriptor> sd;
            if (FAILED(pd->GetStreamDescriptorByIndex(i, &on, &sd)) || !IsKind(sd.Get(), MFMediaType_Audio)) continue;
            Track t;
            t.stream = i;
            sd->GetStreamIdentifier(&t.id);
            ComPtr<IMFMediaType> pcm;
            HRESULT opened = PcmType(pcm);
            if (SUCCEEDED(opened)) opened = reader_->SetCurrentMediaType(i, nullptr, pcm.Get());
            t.ended = t.broken = FAILED(opened);  // silent, but it keeps its place
            if (!t.broken) reader_->SetStreamSelection(i, TRUE);
            if (FAILED(hr)) hr = opened;
            tracks_.push_back(std::move(t));
        }
        // Media Foundation numbers them from the last in the file to the first.
        std::sort(tracks_.begin(), tracks_.end(), [](const Track& a, const Track& b) { return a.id > b.id; });
        for (size_t i = 0; i < tracks_.size() && i < TrackGains::kMax; ++i) tracks_[i].gain = gains_->gain[i];
        return hr;
    }

    void Seek(int64_t frame) {
        PROPVARIANT at;
        PropVariantInit(&at);
        at.vt = VT_I8;
        at.hVal.QuadPart = ToHns((std::max<int64_t>)(0, frame - kPreroll));
        reader_->SetCurrentPosition(GUID_NULL, at);
        for (size_t i = 0; i < tracks_.size(); ++i) {
            tracks_[i].pcm.clear();
            tracks_[i].ended = tracks_[i].broken;
            if (i < TrackGains::kMax) tracks_[i].gain = gains_->gain[i];
        }
        limiter_.Reset();
        next_ = frame;
    }

    int64_t Next() const { return next_; }

    // `count` frames from Next() on, silence where a track has nothing.
    void Read(float* out, int64_t count) {
        std::fill(out, out + count * kChannels, 0.0f);
        for (size_t i = 0; i < tracks_.size(); ++i) {
            Track& t = tracks_[i];
            Fill(t, next_ + count);
            const float to = i < TrackGains::kMax ? gains_->gain[i].load() : 1.0f;
            const int64_t have = static_cast<int64_t>(t.pcm.size() / kChannels);
            for (int64_t k = 0; k < count; ++k) {
                t.gain += std::clamp(to - t.gain, -kGainStep, kGainStep);
                const int64_t p = next_ + k - t.start;
                if (p < 0 || p >= have) continue;
                for (UINT32 c = 0; c < kChannels; ++c) out[k * kChannels + c] += t.pcm[static_cast<size_t>(p) * kChannels + c] * t.gain;
            }
            const int64_t used = std::clamp<int64_t>(next_ + count - t.start, 0, have);
            t.pcm.erase(t.pcm.begin(), t.pcm.begin() + used * kChannels);
            t.start += used;
        }
        limiter_.Run(out, static_cast<size_t>(count), kChannels);
        next_ += count;
    }

private:
    struct Track {
        DWORD              stream = 0, id = 0;
        std::vector<float> pcm;        // decoded, not yet mixed
        int64_t            start = 0;  // the frame pcm begins at
        bool               ended = false, broken = false;
        float              gain  = 1.0f;  // on its way to the one asked for
    };

    void Fill(Track& t, int64_t until) {
        while (!t.ended && (t.pcm.empty() || t.start + static_cast<int64_t>(t.pcm.size() / kChannels) < until)) {
            DWORD flags = 0;
            LONGLONG time = 0;
            ComPtr<IMFSample> sample;
            if (FAILED(reader_->ReadSample(t.stream, 0, nullptr, &flags, &time, &sample)) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM)))
                t.ended = true;
            if (!sample) continue;
            ComPtr<IMFMediaBuffer> buffer;
            BYTE* p = nullptr;
            DWORD bytes = 0;
            if (FAILED(sample->ConvertToContiguousBuffer(&buffer)) || FAILED(buffer->Lock(&p, nullptr, &bytes))) continue;
            const int64_t at = ToFrames(time);
            if (t.pcm.empty()) t.start = at;
            // Placed by its own time where that differs by more than rounding (a gap in the track).
            const int64_t end = t.start + static_cast<int64_t>(t.pcm.size() / kChannels);
            if (at > end + 2) t.pcm.resize(static_cast<size_t>(at - t.start) * kChannels, 0.0f);
            const auto* f = reinterpret_cast<const float*>(p);
            t.pcm.insert(t.pcm.end(), f, f + bytes / sizeof(float));
            buffer->Unlock();
        }
    }

    std::shared_ptr<TrackGains> gains_;
    ComPtr<IMFSourceReader>     reader_;
    std::vector<Track>          tracks_;
    ombra::PeakLimiter          limiter_;  // as a save's (clip_audio_join.cpp)
    int64_t                     next_ = 0;
};

class MixSource;

class MixStream final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFMediaStream, IMFMediaEventGenerator> {
public:
    HRESULT RuntimeClassInitialize(MixSource* source, IMFStreamDescriptor* sd) {
        source_ = source;
        sd_ = sd;
        return MFCreateEventQueue(&events_);
    }
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** e) override { return events_->GetEvent(flags, e); }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) override { return events_->BeginGetEvent(cb, state); }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** e) override { return events_->EndGetEvent(r, e); }
    STDMETHODIMP QueueEvent(MediaEventType t, REFGUID g, HRESULT hr, const PROPVARIANT* v) override { return events_->QueueEventParamVar(t, g, hr, v); }
    STDMETHODIMP GetMediaSource(IMFMediaSource** out) override;
    STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** out) override { return sd_.CopyTo(out); }
    STDMETHODIMP RequestSample(IUnknown* token) override;
    IMFMediaEventQueue* Events() { return events_.Get(); }

private:
    ComPtr<IMFMediaEventQueue>  events_;
    ComPtr<IMFStreamDescriptor> sd_;
    MixSource*                  source_ = nullptr;  // it holds this stream; both end at Shutdown
};

// The mixed track alone. MFCreateAggregateSource puts it beside the clip's video.
class MixSource final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFMediaSource, IMFMediaEventGenerator, IMFGetService, IMFRateSupport, IMFRateControl, IMFAsyncCallback> {
public:
    HRESULT RuntimeClassInitialize(std::unique_ptr<Mixer> mixer, LONGLONG duration) {
        mixer_ = std::move(mixer);
        end_ = ToFrames(duration);
        HRESULT hr = MFCreateEventQueue(&events_);
        ComPtr<IMFMediaType> type;
        if (SUCCEEDED(hr)) hr = PcmType(type);
        if (FAILED(hr)) return hr;
        ComPtr<IMFStreamDescriptor> sd;
        ComPtr<IMFMediaTypeHandler> types;
        if (FAILED(hr = MFCreateStreamDescriptor(1, 1, type.GetAddressOf(), &sd)) || FAILED(hr = sd->GetMediaTypeHandler(&types)) ||
            FAILED(hr = types->SetCurrentMediaType(type.Get())) || FAILED(hr = MFCreatePresentationDescriptor(1, sd.GetAddressOf(), &pd_)))
            return hr;
        pd_->SelectStream(0);
        pd_->SetUINT64(MF_PD_DURATION, static_cast<UINT64>(duration));
        if (FAILED(hr = MFAllocateSerialWorkQueue(MFASYNC_CALLBACK_QUEUE_MULTITHREADED, &queue_))) return hr;
        return Microsoft::WRL::MakeAndInitialize<MixStream>(&stream_, this, sd.Get());
    }
    ~MixSource() override {
        if (queue_) MFUnlockWorkQueue(queue_);
    }

    // IMFMediaEventGenerator
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** e) override { return events_->GetEvent(flags, e); }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) override { return events_->BeginGetEvent(cb, state); }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** e) override { return events_->EndGetEvent(r, e); }
    STDMETHODIMP QueueEvent(MediaEventType t, REFGUID g, HRESULT hr, const PROPVARIANT* v) override { return events_->QueueEventParamVar(t, g, hr, v); }

    // IMFMediaSource
    STDMETHODIMP GetCharacteristics(DWORD* flags) override {
        *flags = MFMEDIASOURCE_CAN_PAUSE | MFMEDIASOURCE_CAN_SEEK;
        return S_OK;
    }
    STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** out) override { return pd_->Clone(out); }
    STDMETHODIMP Start(IMFPresentationDescriptor*, const GUID*, const PROPVARIANT* at) override {
        const std::lock_guard lock(mutex_);
        if (shut_) return MF_E_SHUTDOWN;
        const bool seek = at->vt == VT_I8, was_running = state_ != State::Stopped;
        if (seek || !was_running) {
            position_ = seek ? ToFrames(at->hVal.QuadPart) : 0;
            moved_ = true;
            ++generation_;
            tokens_.clear();
        }
        state_ = State::Started;
        events_->QueueEventParamUnk(announced_ ? MEUpdatedStream : MENewStream, GUID_NULL, S_OK, static_cast<IMFMediaStream*>(stream_.Get()));
        announced_ = true;
        const bool seeked = seek && was_running;
        events_->QueueEventParamVar(seeked ? MESourceSeeked : MESourceStarted, GUID_NULL, S_OK, at);
        stream_->Events()->QueueEventParamVar(seeked ? MEStreamSeeked : MEStreamStarted, GUID_NULL, S_OK, at);
        for (size_t i = 0; i < tokens_.size(); ++i) MFPutWorkItem(queue_, this, nullptr);  // asked for while paused
        return S_OK;
    }
    STDMETHODIMP Stop() override {
        const std::lock_guard lock(mutex_);
        if (shut_) return MF_E_SHUTDOWN;
        state_ = State::Stopped;
        ++generation_;
        tokens_.clear();
        events_->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
        stream_->Events()->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
        return S_OK;
    }
    STDMETHODIMP Pause() override {
        const std::lock_guard lock(mutex_);
        if (shut_) return MF_E_SHUTDOWN;
        if (state_ != State::Started) return MF_E_INVALID_STATE_TRANSITION;
        state_ = State::Paused;
        events_->QueueEventParamVar(MESourcePaused, GUID_NULL, S_OK, nullptr);
        stream_->Events()->QueueEventParamVar(MEStreamPaused, GUID_NULL, S_OK, nullptr);
        return S_OK;
    }
    STDMETHODIMP Shutdown() override {
        const std::lock_guard lock(mutex_);
        if (shut_) return MF_E_SHUTDOWN;
        shut_ = true;
        ++generation_;
        tokens_.clear();
        stream_->Events()->Shutdown();
        events_->Shutdown();
        return S_OK;
    }

    // IMFGetService: the engine sets its speed through these.
    STDMETHODIMP GetService(REFGUID service, REFIID riid, void** out) override {
        return service == MF_RATE_CONTROL_SERVICE ? QueryInterface(riid, out) : MF_E_UNSUPPORTED_SERVICE;
    }
    STDMETHODIMP GetSlowestRate(MFRATE_DIRECTION d, BOOL, float* rate) override {
        *rate = 0.0f;
        return d == MFRATE_REVERSE ? MF_E_REVERSE_UNSUPPORTED : S_OK;
    }
    STDMETHODIMP GetFastestRate(MFRATE_DIRECTION d, BOOL, float* rate) override {
        *rate = 8.0f;
        return d == MFRATE_REVERSE ? MF_E_REVERSE_UNSUPPORTED : S_OK;
    }
    STDMETHODIMP IsRateSupported(BOOL, float rate, float* nearest) override {
        if (nearest) *nearest = std::clamp(rate, 0.0f, 8.0f);
        return rate < 0.0f ? MF_E_REVERSE_UNSUPPORTED : rate > 8.0f ? MF_E_UNSUPPORTED_RATE : S_OK;
    }
    STDMETHODIMP SetRate(BOOL thin, float rate) override {
        const std::lock_guard lock(mutex_);
        if (shut_) return MF_E_SHUTDOWN;
        if (thin) return MF_E_THINNING_UNSUPPORTED;
        rate_ = rate;
        PROPVARIANT v;
        PropVariantInit(&v);
        v.vt = VT_R4;
        v.fltVal = rate;
        return events_->QueueEventParamVar(MESourceRateChanged, GUID_NULL, S_OK, &v);
    }
    STDMETHODIMP GetRate(BOOL* thin, float* rate) override {
        const std::lock_guard lock(mutex_);
        if (thin) *thin = FALSE;
        *rate = rate_;
        return S_OK;
    }

    HRESULT Request(IUnknown* token) {
        const std::lock_guard lock(mutex_);
        if (shut_) return MF_E_SHUTDOWN;
        if (state_ == State::Stopped) return MF_E_MEDIA_SOURCE_WRONGSTATE;
        tokens_.push_back(token);
        return state_ == State::Started ? MFPutWorkItem(queue_, this, nullptr) : S_OK;
    }

    // IMFAsyncCallback, on the serial queue: one sample per request.
    STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
    STDMETHODIMP Invoke(IMFAsyncResult*) override {
        ComPtr<IUnknown> token;
        uint64_t generation = 0;
        int64_t  from = -1;
        {
            const std::lock_guard lock(mutex_);
            if (shut_ || state_ != State::Started || tokens_.empty()) return S_OK;
            token = tokens_.front();
            tokens_.erase(tokens_.begin());
            generation = generation_;
            if (moved_) from = position_;
            moved_ = false;
        }
        // Decoding is outside the lock: a seek or a close never waits for it.
        if (from >= 0) mixer_->Seek(from);
        const int64_t at = mixer_->Next(), count = (std::min)(kChunk, end_ - at);
        ComPtr<IMFSample> sample;
        if (count > 0) {
            ComPtr<IMFMediaBuffer> buffer;
            BYTE* p = nullptr;
            const DWORD bytes = static_cast<DWORD>(count * kChannels * sizeof(float));
            if (FAILED(MFCreateMemoryBuffer(bytes, &buffer)) || FAILED(buffer->Lock(&p, nullptr, nullptr))) return S_OK;
            mixer_->Read(reinterpret_cast<float*>(p), count);
            buffer->Unlock();
            buffer->SetCurrentLength(bytes);
            if (FAILED(MFCreateSample(&sample))) return S_OK;
            sample->AddBuffer(buffer.Get());
            sample->SetSampleTime(ToHns(at));
            sample->SetSampleDuration(ToHns(at + count) - ToHns(at));
            if (token) sample->SetUnknown(MFSampleExtension_Token, token.Get());
        }
        const std::lock_guard lock(mutex_);
        if (shut_ || generation != generation_) return S_OK;  // from before a seek
        if (sample) return stream_->Events()->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.Get());
        stream_->Events()->QueueEventParamVar(MEEndOfStream, GUID_NULL, S_OK, nullptr);
        return events_->QueueEventParamVar(MEEndOfPresentation, GUID_NULL, S_OK, nullptr);
    }

private:
    enum class State { Stopped, Started, Paused };
    std::mutex                        mutex_;
    ComPtr<IMFMediaEventQueue>        events_;
    ComPtr<IMFPresentationDescriptor> pd_;
    ComPtr<MixStream>                 stream_;
    std::unique_ptr<Mixer>            mixer_;  // the serial queue's alone
    DWORD                             queue_ = 0;
    State                             state_ = State::Stopped;
    std::vector<ComPtr<IUnknown>>     tokens_;  // requests not yet answered
    uint64_t                          generation_ = 0;
    int64_t                           position_ = 0, end_ = 0;
    bool                              moved_ = false, announced_ = false, shut_ = false;
    float                             rate_ = 1.0f;
};

STDMETHODIMP MixStream::GetMediaSource(IMFMediaSource** out) {
    *out = source_;
    (*out)->AddRef();
    return S_OK;
}
STDMETHODIMP MixStream::RequestSample(IUnknown* token) { return source_->Request(token); }

// The clip without its audio streams: left in, the engine would play one of them beside the mix.
class PictureOnly final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFMediaSource, IMFMediaEventGenerator, IMFGetService> {
public:
    explicit PictureOnly(ComPtr<IMFMediaSource> clip) : clip_(std::move(clip)) {}
    STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** e) override { return clip_->GetEvent(flags, e); }
    STDMETHODIMP BeginGetEvent(IMFAsyncCallback* cb, IUnknown* state) override { return clip_->BeginGetEvent(cb, state); }
    STDMETHODIMP EndGetEvent(IMFAsyncResult* r, IMFMediaEvent** e) override { return clip_->EndGetEvent(r, e); }
    STDMETHODIMP QueueEvent(MediaEventType t, REFGUID g, HRESULT hr, const PROPVARIANT* v) override { return clip_->QueueEvent(t, g, hr, v); }
    STDMETHODIMP GetCharacteristics(DWORD* flags) override { return clip_->GetCharacteristics(flags); }
    STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** out) override {
        ComPtr<IMFPresentationDescriptor> all;
        HRESULT hr = clip_->CreatePresentationDescriptor(&all);
        if (FAILED(hr)) return hr;
        DWORD count = 0;
        all->GetStreamDescriptorCount(&count);
        std::vector<ComPtr<IMFStreamDescriptor>> kept;
        std::vector<IMFStreamDescriptor*> raw;
        for (DWORD i = 0; i < count; ++i) {
            BOOL on = FALSE;
            ComPtr<IMFStreamDescriptor> sd;
            if (SUCCEEDED(all->GetStreamDescriptorByIndex(i, &on, &sd)) && IsKind(sd.Get(), MFMediaType_Video)) kept.push_back(sd);
        }
        for (const auto& sd : kept) raw.push_back(sd.Get());
        ComPtr<IMFPresentationDescriptor> pd;
        if (FAILED(hr = MFCreatePresentationDescriptor(static_cast<DWORD>(raw.size()), raw.data(), &pd))) return hr;
        all->CopyAllItems(pd.Get());
        if (!raw.empty()) pd->SelectStream(0);
        *out = pd.Detach();
        return S_OK;
    }
    STDMETHODIMP Start(IMFPresentationDescriptor* asked, const GUID* format, const PROPVARIANT* at) override {
        // The clip only takes a descriptor of its own.
        ComPtr<IMFPresentationDescriptor> all;
        HRESULT hr = clip_->CreatePresentationDescriptor(&all);
        if (FAILED(hr)) return hr;
        DWORD count = 0, wanted = 0;
        all->GetStreamDescriptorCount(&count);
        asked->GetStreamDescriptorCount(&wanted);
        for (DWORD i = 0; i < count; ++i) {
            BOOL on = FALSE;
            DWORD id = 0;
            ComPtr<IMFStreamDescriptor> sd;
            if (FAILED(hr = all->GetStreamDescriptorByIndex(i, &on, &sd))) return hr;
            sd->GetStreamIdentifier(&id);
            bool take = false;
            for (DWORD k = 0; k < wanted; ++k) {
                BOOL chosen = FALSE;
                DWORD same = 0;
                ComPtr<IMFStreamDescriptor> a;
                if (SUCCEEDED(asked->GetStreamDescriptorByIndex(k, &chosen, &a)) && SUCCEEDED(a->GetStreamIdentifier(&same)) && same == id) take = chosen;
            }
            take ? all->SelectStream(i) : all->DeselectStream(i);
        }
        return clip_->Start(all.Get(), format, at);
    }
    STDMETHODIMP Stop() override { return clip_->Stop(); }
    STDMETHODIMP Pause() override { return clip_->Pause(); }
    STDMETHODIMP Shutdown() override { return clip_->Shutdown(); }
    STDMETHODIMP GetService(REFGUID service, REFIID riid, void** out) override {
        ComPtr<IMFGetService> inner;
        const HRESULT hr = clip_.As(&inner);
        return FAILED(hr) ? hr : inner->GetService(service, riid, out);
    }

private:
    ComPtr<IMFMediaSource> clip_;
};

HRESULT OpenMixed(const std::wstring& path, const std::shared_ptr<TrackGains>& gains, IUnknown** out) {
    ComPtr<IMFSourceResolver> resolver;
    HRESULT hr = MFCreateSourceResolver(&resolver);
    MF_OBJECT_TYPE kind = MF_OBJECT_INVALID;
    ComPtr<IUnknown> object;
    if (SUCCEEDED(hr)) hr = resolver->CreateObjectFromURL(path.c_str(), MF_RESOLUTION_MEDIASOURCE | MF_RESOLUTION_CONTENT_DOES_NOT_HAVE_TO_MATCH_EXTENSION_OR_MIME_TYPE, nullptr, &kind, &object);
    ComPtr<IMFMediaSource> clip;
    if (SUCCEEDED(hr)) hr = object.As(&clip);
    if (FAILED(hr)) return hr;
    ComPtr<IMFPresentationDescriptor> pd;
    UINT64 duration = 0;
    if (FAILED(hr = clip->CreatePresentationDescriptor(&pd))) return hr;
    pd->GetUINT64(MF_PD_DURATION, &duration);
    auto mixer = std::make_unique<Mixer>();
    ComPtr<MixSource> mix;
    ComPtr<IMFCollection> both;
    ComPtr<IMFMediaSource> joined;
    if (FAILED(hr = mixer->Open(path, gains)) ||
        FAILED(hr = Microsoft::WRL::MakeAndInitialize<MixSource>(&mix, std::move(mixer), static_cast<LONGLONG>(duration))) || FAILED(hr = MFCreateCollection(&both)) ||
        FAILED(hr = both->AddElement(static_cast<IMFMediaSource*>(mix.Get()))) || FAILED(hr = both->AddElement(static_cast<IMFMediaSource*>(Make<PictureOnly>(clip).Get()))) ||
        FAILED(hr = MFCreateAggregateSource(both.Get(), &joined))) {
        if (hr != MF_E_INVALIDSTREAMNUMBER) ombra::Log::Warn("clips: the audio tracks can't be mixed (0x%08lX); playing the clip as it is", static_cast<unsigned long>(hr));
        *out = clip.Detach();
        return S_OK;
    }
    *out = joined.Detach();
    return S_OK;
}

class MixExtension final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFMediaEngineExtension> {
public:
    explicit MixExtension(std::shared_ptr<TrackGains> gains) : gains_(std::move(gains)) {}
    STDMETHODIMP CanPlayType(BOOL, BSTR, MF_MEDIA_ENGINE_CANPLAY* answer) override {
        *answer = MF_MEDIA_ENGINE_CANPLAY_MAYBE;
        return S_OK;
    }
    STDMETHODIMP BeginCreateObject(BSTR url, IMFByteStream*, MF_OBJECT_TYPE type, IUnknown** cancel, IMFAsyncCallback* callback, IUnknown* state) override {
        if (cancel) *cancel = nullptr;
        if (type != MF_OBJECT_MEDIASOURCE) return MF_E_UNEXPECTED;
        ComPtr<IUnknown> source;
        const HRESULT opened = OpenMixed(url, gains_, &source);
        ComPtr<IMFAsyncResult> result;
        const HRESULT hr = MFCreateAsyncResult(source.Get(), callback, state, &result);
        if (FAILED(hr)) return hr;
        result->SetStatus(opened);
        return MFInvokeCallback(result.Get());
    }
    STDMETHODIMP CancelObjectCreation(IUnknown*) override { return S_OK; }
    STDMETHODIMP EndCreateObject(IMFAsyncResult* result, IUnknown** out) override {
        *out = nullptr;
        const HRESULT hr = result->GetStatus();
        return FAILED(hr) ? hr : result->GetObject(out);
    }

private:
    std::shared_ptr<TrackGains> gains_;
};

}  // namespace

ComPtr<IMFMediaEngineExtension> MakeMixExtension(std::shared_ptr<TrackGains> gains) { return Make<MixExtension>(std::move(gains)); }

}  // namespace ombra_ui
