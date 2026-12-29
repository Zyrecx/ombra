#include "ombra/clip_audio_join.h"

#include "ombra/aac_encoder.h"
#include "ombra/clip_file.h"
#include "ombra/limiter.h"

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mftransform.h>
#include <winrt/base.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <utility>

namespace ombra {

namespace {

using winrt::com_ptr;

constexpr int64_t kRate       = 48000;  // the only format AudioTrackHub writes, stereo
constexpr int64_t kFrame      = AacEncoder::kSamplesPerFrame;
constexpr int64_t kFade       = kRate * 4 / 1000;
constexpr double  kPrerollS   = 0.05;  // a frame needs the one before it; the decoder settles in two

// Microsoft's AAC decoder MFT (CLSID_CMSAACDecMFT, wmcodecdsp.h).
constexpr GUID kClsidAacMftDecoder = {
    0x32d186a7, 0x218f, 0x4c75, {0x88, 0x76, 0xdd, 0x77, 0x27, 0x3a, 0x89, 0x99}};

bool Fail(const char* what, HRESULT hr, std::string& error) {
    char buf[96];
    _snprintf_s(buf, sizeof(buf), _TRUNCATE, "decoding audio: %s failed (0x%08lX)", what, static_cast<unsigned long>(hr));
    error = buf;
    return false;
}

#define DEC_TRY(expr)                                            \
    do {                                                         \
        const HRESULT dec_hr_ = (expr);                          \
        if (FAILED(dec_hr_)) return Fail(#expr, dec_hr_, error); \
    } while (0)

class AacDecoder {
public:
    bool Open(const std::vector<uint8_t>& asc, std::string& error) {
        DEC_TRY(CoCreateInstance(kClsidAacMftDecoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(mft_.put())));
        com_ptr<IMFMediaType> in;
        DEC_TRY(MFCreateMediaType(in.put()));
        DEC_TRY(in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
        DEC_TRY(in->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC));
        DEC_TRY(in->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0));
        DEC_TRY(in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2));
        DEC_TRY(in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, static_cast<UINT32>(kRate)));
        std::vector<uint8_t> blob(12, 0);  // HEAACWAVEINFO past its WAVEFORMATEX: raw frames, no profile said
        blob.insert(blob.end(), asc.begin(), asc.end());
        DEC_TRY(in->SetBlob(MF_MT_USER_DATA, blob.data(), static_cast<UINT32>(blob.size())));
        DEC_TRY(mft_->SetInputType(0, in.get(), 0));
        for (DWORD i = 0;; ++i) {
            com_ptr<IMFMediaType> type;
            DEC_TRY(mft_->GetOutputAvailableType(0, i, type.put()));
            GUID   sub{};
            UINT32 bits = 0, channels = 0;
            type->GetGUID(MF_MT_SUBTYPE, &sub);
            type->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
            type->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
            if (sub != MFAudioFormat_PCM || bits != 16 || channels != 2) continue;
            DEC_TRY(mft_->SetOutputType(0, type.get(), 0));
            break;
        }
        MFT_OUTPUT_STREAM_INFO info{};
        DEC_TRY(mft_->GetOutputStreamInfo(0, &info));
        out_bytes_ = (std::max)(info.cbSize, static_cast<DWORD>(kFrame * 4));
        DEC_TRY(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0));
        DEC_TRY(mft_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0));
        return true;
    }

    // Appends the interleaved stereo samples decoded so far; input frame k gives samples k * 1024 on.
    bool Decode(const std::vector<uint8_t>& frame, std::vector<int16_t>& pcm, std::string& error) {
        com_ptr<IMFMediaBuffer> buffer;
        DEC_TRY(MFCreateMemoryBuffer(static_cast<DWORD>(frame.size()), buffer.put()));
        BYTE* p = nullptr;
        DEC_TRY(buffer->Lock(&p, nullptr, nullptr));
        std::memcpy(p, frame.data(), frame.size());
        buffer->Unlock();
        DEC_TRY(buffer->SetCurrentLength(static_cast<DWORD>(frame.size())));
        com_ptr<IMFSample> sample;
        DEC_TRY(MFCreateSample(sample.put()));
        DEC_TRY(sample->AddBuffer(buffer.get()));
        DEC_TRY(sample->SetSampleTime(fed_ * kFrame * 10'000'000 / kRate));
        DEC_TRY(sample->SetSampleDuration(kFrame * 10'000'000 / kRate));
        ++fed_;
        DEC_TRY(mft_->ProcessInput(0, sample.get(), 0));
        return Pull(pcm, error);
    }

    bool Finish(std::vector<int16_t>& pcm, std::string& error) {
        DEC_TRY(mft_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0));
        return Pull(pcm, error);
    }

private:
    bool Pull(std::vector<int16_t>& pcm, std::string& error) {
        for (;;) {
            com_ptr<IMFSample>      sample;
            com_ptr<IMFMediaBuffer> buffer;
            DEC_TRY(MFCreateSample(sample.put()));
            DEC_TRY(MFCreateMemoryBuffer(out_bytes_, buffer.put()));
            DEC_TRY(sample->AddBuffer(buffer.get()));
            MFT_OUTPUT_DATA_BUFFER output{};
            output.pSample       = sample.get();
            DWORD         status = 0;
            const HRESULT hr     = mft_->ProcessOutput(0, 1, &output, &status);
            if (output.pEvents) output.pEvents->Release();
            if (hr == MF_E_TRANSFORM_NEED_MORE_INPUT) return true;
            DEC_TRY(hr);
            BYTE* p   = nullptr;
            DWORD len = 0;
            DEC_TRY(buffer->Lock(&p, nullptr, &len));
            const auto* s = reinterpret_cast<const int16_t*>(p);
            pcm.insert(pcm.end(), s, s + len / sizeof(int16_t));
            buffer->Unlock();
        }
    }

    com_ptr<IMFTransform> mft_;
    DWORD                 out_bytes_ = 0;
    int64_t               fed_       = 0;
};

int64_t Samples(double s) { return std::llround(s * static_cast<double>(kRate)); }

// One output track being written, in order.
class Joined {
public:
    bool Open(uint32_t bitrate_bps, std::string& error) {
        // Below 128 kbps the encoder offers HE-AAC only.
        if (!encoder_.Open((std::max)(128u, bitrate_bps / 1000))) {
            error = "the audio encoder would not open";
            return false;
        }
        // A frame of silence ahead, skipped on playback: a decoder can't rebuild the very first one.
        const std::vector<float> zeros(static_cast<size_t>(kFrame) * 2, 0.0f);
        return Write(zeros, error);
    }
    // 1.0 full scale; past it is cut, so limit first.
    bool Write(const std::vector<float>& samples, std::string& error) {
        pcm_.resize(samples.size());
        for (size_t i = 0; i < samples.size(); ++i)
            pcm_[i] = static_cast<int16_t>(std::clamp(std::lround(samples[i] * 32768.0f), -32768l, 32767l));
        if (pcm_.empty() || encoder_.Encode(pcm_.data(), pcm_.size() / 2, frames_)) return true;
        error = "encoding the joined audio failed";
        return false;
    }
    bool Finish(MuxAudioTrack& track, std::string& error) {
        if (!encoder_.Drain(frames_)) { error = "encoding the joined audio failed"; return false; }
        track.asc         = encoder_.AudioSpecificConfig();
        track.bitrate_bps = encoder_.NegotiatedBitrateBps();
        track.skip_samples = static_cast<uint32_t>(kFrame);
        track.frames.reserve(frames_.size());
        for (AacEncoder::Frame& f : frames_) track.frames.push_back({std::move(f.data)});
        return true;
    }

private:
    AacEncoder                     encoder_;
    std::vector<AacEncoder::Frame> frames_;
    std::vector<int16_t>           pcm_;
};

// One track of the source, decoded and laid out as the output plays it: span after span, silence
// where it has nothing.
class TrackStream {
public:
    bool Open(const std::wstring& src, size_t tracks, size_t track, const std::vector<JoinSpan>& spans, std::string& error) {
        std::vector<bool> only(tracks, false);
        only[track] = true;
        for (const JoinSpan& span : spans) {
            Cut& c = cuts_.emplace_back();
            c.base = Samples(span.out_s);
            c.end  = Samples(span.out_s + (span.end_s - span.start_s));
            // From a little earlier, decoded and dropped.
            const double               from = (std::max)(0.0, span.start_s - kPrerollS);
            std::vector<MuxAudioTrack> cut;
            std::vector<int64_t>       first_at;
            if (!ReadClipAudio(src, from, span.end_s, &only, cut, error, &first_at)) return false;
            if (cut.empty()) continue;
            c.at    = c.base - Samples(span.start_s - from) + first_at[0];
            c.audio = std::move(cut[0]);
        }
        return true;
    }
    // Its name, language and rates; null when it has nothing in any span.
    const MuxAudioTrack* About() const {
        for (const Cut& c : cuts_)
            if (!c.audio.frames.empty()) return &c.audio;
        return nullptr;
    }

    // Adds the next samples to `out` (interleaved stereo), at `gain`.
    bool AddTo(std::vector<float>& out, float gain, std::string& error) {
        while (ready_.size() < out.size() && cut_ < cuts_.size())
            if (!More(error)) return false;
        const size_t have = (std::min)(ready_.size(), out.size());
        for (size_t i = 0; i < have; ++i) out[i] += ready_[i] / 32768.0f * gain;
        ready_.erase(ready_.begin(), ready_.begin() + static_cast<ptrdiff_t>(have));
        head_ += static_cast<int64_t>(out.size() / 2);
        return true;
    }

private:
    struct Cut {
        MuxAudioTrack audio;
        int64_t       base = 0, end = 0;  // where the span is in the output
        int64_t       at = 0;             // where the next decoded sample belongs
    };

    // Decodes the next frame.
    bool More(std::string& error) {
        Cut&       c     = cuts_[cut_];
        const bool ended = frame_ >= c.audio.frames.size();
        if (!c.audio.frames.empty()) {
            if (!decoder_) {
                decoder_ = std::make_unique<AacDecoder>();
                if (!decoder_->Open(c.audio.asc, error)) return false;
            }
            pcm_.clear();
            if (!(ended ? decoder_->Finish(pcm_, error) : decoder_->Decode(c.audio.frames[frame_].data, pcm_, error))) return false;
            Place(c);
        }
        ++frame_;
        if (!ended) return true;
        decoder_ = nullptr;
        frame_   = 0;
        ++cut_;
        return true;
    }

    void Place(Cut& c) {
        const int64_t ready = head_ + static_cast<int64_t>(ready_.size() / 2);  // up to here
        const int64_t have  = static_cast<int64_t>(pcm_.size() / 2);
        const int64_t skip  = std::clamp<int64_t>((std::max)(c.base, ready) - c.at, 0, have);
        const int64_t count = (std::min)(have, c.end - c.at) - skip;
        if (count > 0) {
            ready_.resize(static_cast<size_t>(c.at + skip - head_) * 2, 0);
            const bool fade_in = cut_ > 0, fade_out = cut_ + 1 < cuts_.size();
            for (int64_t k = 0; k < count; ++k) {
                const int64_t p    = c.at + skip + k;
                int64_t       gain = kFade;
                if (fade_in) gain = (std::min)(gain, p - c.base);
                if (fade_out) gain = (std::min)(gain, c.end - 1 - p);
                for (int ch = 0; ch < 2; ++ch)
                    ready_.push_back(static_cast<int16_t>(pcm_[static_cast<size_t>((skip + k) * 2 + ch)] * (std::max<int64_t>)(gain, 0) / kFade));
            }
        }
        c.at += have;
    }

    std::vector<Cut>            cuts_;
    size_t                      cut_ = 0, frame_ = 0;  // what is decoded next
    std::unique_ptr<AacDecoder> decoder_;
    std::vector<int16_t>        pcm_, ready_;  // ready_ begins at head_ of the output
    int64_t                     head_ = 0;
};

// `tracks` as one, each at its own level.
bool Render(std::vector<std::pair<TrackStream*, float>> tracks, int64_t total, uint32_t bitrate_bps, MuxAudioTrack& out, std::string& error) {
    Joined      joined;
    PeakLimiter limiter;
    if (!joined.Open(bitrate_bps, error)) return false;
    std::vector<float> block;
    for (int64_t done = 0; done < total;) {
        const int64_t count = (std::min)(total - done, kFrame * 8);
        block.assign(static_cast<size_t>(count) * 2, 0.0f);
        for (auto& [track, gain] : tracks)
            if (!track->AddTo(block, gain, error)) return false;
        limiter.Run(block.data(), static_cast<size_t>(count), 2);
        if (!joined.Write(block, error)) return false;
        done += count;
    }
    return joined.Finish(out, error);
}

}  // namespace

bool CanJoinClipAudio(const ClipInfo& info, size_t parts, const std::vector<bool>* keep_audio, const AudioLevels& levels, std::string& error) {
    for (size_t t = 0; t < info.audio_joinable.size(); ++t) {
        if (info.audio_joinable[t] || !AudioDecoded(t, info.audio_joinable.size(), parts, keep_audio, levels)) continue;
        error = "audio track \"" + info.audio_track_names[t] + "\" isn't 48 kHz stereo AAC";
        return false;
    }
    return true;
}

bool JoinClipAudio(const std::wstring& src, const std::vector<JoinSpan>& spans, const std::vector<bool>* keep_audio,
                   const AudioLevels& levels, std::vector<MuxAudioTrack>& out, std::string& error) {
    out.clear();
    ClipInfo info;
    if (spans.empty() || !ReadClipInfo(src, info, &error) || !CanJoinClipAudio(info, spans.size(), keep_audio, levels, error)) return false;
    const size_t  tracks = info.audio_track_names.size();
    const int64_t total  = Samples(spans.back().out_s + (spans.back().end_s - spans.back().start_s));
    std::vector<std::unique_ptr<TrackStream>>   mixed;
    std::vector<std::pair<TrackStream*, float>> parts;
    for (size_t t = 0; t < tracks; ++t) {
        if (!AudioKept(keep_audio, t)) continue;
        if (!AudioDecoded(t, tracks, spans.size(), keep_audio, levels)) {
            std::vector<bool>          only(tracks, false);
            std::vector<MuxAudioTrack> cut;
            only[t] = true;
            if (!ReadClipAudio(src, spans[0].start_s, spans[0].end_s, &only, cut, error)) return false;
            for (MuxAudioTrack& c : cut) out.push_back(std::move(c));
            continue;
        }
        auto stream = std::make_unique<TrackStream>();
        if (!stream->Open(src, tracks, t, spans, error)) return false;
        const MuxAudioTrack* about = stream->About();
        if (!about) continue;
        if (levels.mix) {
            parts.push_back({stream.get(), levels.Gain(t)});
            mixed.push_back(std::move(stream));
            continue;
        }
        MuxAudioTrack track;
        track.name        = about->name;
        track.language    = about->language;
        track.sample_rate = about->sample_rate;
        if (!Render({{stream.get(), levels.Gain(t)}}, total, about->bitrate_bps, track, error)) return false;
        out.push_back(std::move(track));
    }
    if (parts.empty()) return true;
    const MuxAudioTrack* about = parts[0].first->About();
    MuxAudioTrack        track;
    track.name        = parts.size() > 1 ? "Mix" : about->name;
    track.language    = about->language;
    track.sample_rate = about->sample_rate;
    if (!Render(parts, total, levels.mix_kbps * 1000, track, error)) return false;
    out.push_back(std::move(track));
    return true;
}

}  // namespace ombra
