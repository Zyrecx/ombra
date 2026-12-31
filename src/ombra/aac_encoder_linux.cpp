// FFmpeg's own AAC encoder ("aac", in every FFmpeg build), never libfdk_aac: its licence doesn't go
// with the GPL. Measured on low-passed noise at 192 kbps: about 1.3% of one core per track.
#include "ombra/aac_encoder.h"

#include "ombra/log.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
}

#include <algorithm>
#include <cerrno>

namespace ombra {

namespace {

constexpr int      kSampleRate = 48000;
constexpr uint32_t kMinKbps = 32, kMaxKbps = 320;  // as on Windows

bool Failed(const char* what, int err) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(err, text, sizeof(text));
    Log::Warn("aac: %s failed (%s)", what, text);
    return false;
}

struct FreeContext {
    void operator()(AVCodecContext* c) const { avcodec_free_context(&c); }
};
struct FreeFrame {
    void operator()(AVFrame* f) const { av_frame_free(&f); }
};
struct FreePacket {
    void operator()(AVPacket* p) const { av_packet_free(&p); }
};

}  // namespace

struct AacEncoder::Impl {
    std::unique_ptr<AVCodecContext, FreeContext> codec;
    std::unique_ptr<AVFrame, FreeFrame>          frame;
    std::unique_ptr<AVPacket, FreePacket>        packet;
    std::vector<int16_t>                         pending;  // less than one frame, interleaved
    int64_t                                      sent = 0;  // samples

    // One full frame of interleaved s16.
    bool Send(const int16_t* pcm) {
        // The encoder keeps a reference to the last frame's buffer: a new one only while it does.
        if (const int err = av_frame_make_writable(frame.get()); err < 0) return Failed("av_frame_make_writable", err);
        for (int ch = 0; ch < 2; ++ch) {
            auto* const plane = reinterpret_cast<float*>(frame->data[ch]);
            for (size_t i = 0; i < kSamplesPerFrame; ++i) plane[i] = static_cast<float>(pcm[i * 2 + ch]) / 32768.0f;
        }
        frame->pts = sent;
        sent += kSamplesPerFrame;
        if (const int err = avcodec_send_frame(codec.get(), frame.get()); err < 0) return Failed("avcodec_send_frame", err);
        return true;
    }

    bool Receive(std::vector<Frame>& out) {
        for (;;) {
            const int err = avcodec_receive_packet(codec.get(), packet.get());
            if (err == AVERROR(EAGAIN) || err == AVERROR_EOF) return true;
            if (err < 0) return Failed("avcodec_receive_packet", err);
            // The first packet is the encoder's run-in, stamped one frame before the input. Without it
            // frame k decodes to input frame k exactly: 0 samples off, from 96 to 320 kbps. The price is
            // that frame 0 has nothing to overlap with, so it should fade in (21 ms, not measured). Heard
            // only where a track's encoder restarts within a sound: a bitrate changed while recording.
            if (packet->pts >= 0) out.push_back({std::vector<uint8_t>(packet->data, packet->data + packet->size)});
            av_packet_unref(packet.get());
        }
    }
};

AacEncoder::AacEncoder() = default;
AacEncoder::~AacEncoder() { Close(); }

bool AacEncoder::Open(uint32_t bitrate_kbps) {
    Close();
    const AVCodec* const codec = avcodec_find_encoder_by_name("aac");
    if (!codec) return Failed("finding the encoder", AVERROR_ENCODER_NOT_FOUND);

    auto impl = std::make_unique<Impl>();
    impl->codec.reset(avcodec_alloc_context3(codec));
    impl->frame.reset(av_frame_alloc());
    impl->packet.reset(av_packet_alloc());
    if (!impl->codec || !impl->frame || !impl->packet) return Failed("allocating", AVERROR(ENOMEM));

    AVCodecContext* const c = impl->codec.get();
    c->sample_rate          = kSampleRate;
    c->sample_fmt           = AV_SAMPLE_FMT_FLTP;
    c->time_base            = {1, kSampleRate};
    c->bit_rate             = std::clamp(bitrate_kbps, kMinKbps, kMaxKbps) * 1000;
    c->thread_count         = 1;
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;  // the AudioSpecificConfig in extradata
    c->log_level_offset = 16;  // errors only: every close without Drain() warns of frames left
    av_channel_layout_default(&c->ch_layout, 2);
    if (const int err = avcodec_open2(c, codec, nullptr); err < 0) return Failed("avcodec_open2", err);
    if (c->frame_size != static_cast<int>(kSamplesPerFrame) || c->extradata_size <= 0)
        return Failed("the encoder's format", AVERROR_BUG);

    AVFrame* const f = impl->frame.get();
    f->nb_samples    = c->frame_size;
    f->format        = c->sample_fmt;
    f->sample_rate   = c->sample_rate;
    if (int err = av_channel_layout_copy(&f->ch_layout, &c->ch_layout); err < 0) return Failed("av_channel_layout_copy", err);
    if (int err = av_frame_get_buffer(f, 0); err < 0) return Failed("av_frame_get_buffer", err);

    asc_.assign(c->extradata, c->extradata + c->extradata_size);
    negotiated_bitrate_bps_ = static_cast<uint32_t>(c->bit_rate);
    impl_                   = std::move(impl);
    return true;
}

bool AacEncoder::Encode(const int16_t* interleaved, size_t frames, std::vector<Frame>& out) {
    if (!impl_) return false;
    constexpr size_t kFrameValues = size_t{kSamplesPerFrame} * 2;
    std::vector<int16_t>& pending = impl_->pending;
    const int16_t*       at       = interleaved;
    const int16_t* const end      = interleaved + frames * 2;
    while (at < end) {
        if (pending.empty() && static_cast<size_t>(end - at) >= kFrameValues) {
            if (!impl_->Send(at)) return false;
            at += kFrameValues;
        } else {
            const size_t n = std::min(kFrameValues - pending.size(), static_cast<size_t>(end - at));
            pending.insert(pending.end(), at, at + n);
            at += n;
            if (pending.size() < kFrameValues) break;
            if (!impl_->Send(pending.data())) return false;
            pending.clear();
        }
        if (!impl_->Receive(out)) return false;
    }
    return true;
}

bool AacEncoder::Drain(std::vector<Frame>& out) {
    if (!impl_) return false;
    if (!impl_->pending.empty()) {
        impl_->pending.resize(size_t{kSamplesPerFrame} * 2, 0);
        if (!impl_->Send(impl_->pending.data())) return false;
        impl_->pending.clear();
        if (!impl_->Receive(out)) return false;
    }
    if (const int err = avcodec_send_frame(impl_->codec.get(), nullptr); err < 0) return Failed("flushing", err);
    return impl_->Receive(out);
}

void AacEncoder::Close() { impl_.reset(); }

}  // namespace ombra
