#include "ombra-ui/clip_pictures.h"

#include "ombra-ui/ffmpeg_clip.h"

#include <algorithm>
#include <cmath>
#include <optional>

#include <sys/resource.h>
#include <unistd.h>

namespace ombra_ui {

struct ClipPictureReader::Impl {
    AVFormatContext* file = nullptr;
    AVCodecContext*  codec = nullptr;
    AVStream*        video = nullptr;
    AVPacket*        packet = av_packet_alloc();
    AVFrame*         frame = av_frame_alloc();  // the last one decoded
    SwsContext*      scaler = nullptr;
    uint32_t         want_w = 0, want_h = 0;
    std::optional<ClipCrop> crop;
    bool            ended = false;  // every packet went in

    ~Impl() {
        sws_freeContext(scaler);
        av_frame_free(&frame);
        av_packet_free(&packet);
        avcodec_free_context(&codec);
        avformat_close_input(&file);
    }

    bool Open(const std::wstring& path) {
        if (!packet || !frame || OpenClipFile(&file, path) < 0) return false;
        const int index = av_find_best_stream(file, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (index < 0) return false;
        video = file->streams[index];
        for (unsigned i = 0; i < file->nb_streams; ++i)
            if (file->streams[i] != video) file->streams[i]->discard = AVDISCARD_ALL;

        const AVCodec* decoder = avcodec_find_decoder(video->codecpar->codec_id);
        codec = decoder ? avcodec_alloc_context3(decoder) : nullptr;
        if (!codec || avcodec_parameters_to_context(codec, video->codecpar) < 0) return false;
        codec->pkt_timebase = video->time_base;
        // Threads per frame would hold the first picture back until several more went in.
        codec->thread_type = FF_THREAD_SLICE;
        codec->thread_count = 4;
        // The same for dav1d. Not for the others: with B-frames their pictures would come out of order.
        if (codec->codec_id == AV_CODEC_ID_AV1) codec->flags |= AV_CODEC_FLAG_LOW_DELAY;
        if (avcodec_open2(codec, decoder, nullptr) < 0) return false;
        crop.emplace(video->codecpar);
        return true;
    }

    enum class Next { kFrame, kEnd, kFailed };

    // The next picture into `frame`. A damaged packet is passed over, as the one after it may do.
    Next Decode(const std::atomic<bool>& stop) {
        // More packets than a decoder holds back before its first picture (H.264 and HEVC: 16). Without a
        // limit, a clip it can't decode would be read to its end for every picture.
        constexpr int kPacketsWithoutPicture = 64;
        bool damaged = false;
        for (int i = 0; i < kPacketsWithoutPicture && !stop; ++i) {
            const int got = avcodec_receive_frame(codec, frame);
            if (got == 0) return Next::kFrame;
            if (got == AVERROR_EOF) return damaged ? Next::kFailed : Next::kEnd;
            if (got == AVERROR_INVALIDDATA) {
                damaged = true;
                continue;
            }
            if (got != AVERROR(EAGAIN) || ended) return Next::kFailed;
            const int read = av_read_frame(file, packet);
            if (read < 0) {
                if (read != AVERROR_EOF) damaged = true;
                ended = true;
                avcodec_send_packet(codec, nullptr);  // what it still holds comes out
                continue;
            }
            if (packet->stream_index == video->index && avcodec_send_packet(codec, packet) < 0) damaged = true;
            av_packet_unref(packet);
        }
        return Next::kFailed;
    }

    bool Scale(ClipPicture& out) {
        if (!crop->Apply(frame, video->codecpar)) return false;
        const int fw = frame->width, fh = frame->height;
        if (fw <= 0 || fh <= 0) return false;
        const double k = std::min(1.0, std::max(static_cast<double>(want_w) / fw, static_cast<double>(want_h) / fh));
        const int    w = std::max(2, static_cast<int>(std::ceil(fw * k / 2.0)) * 2);
        const int    h = std::max(2, static_cast<int>(std::ceil(fh * k / 2.0)) * 2);
        scaler = sws_getCachedContext(scaler, fw, fh, static_cast<AVPixelFormat>(frame->format), w, h, AV_PIX_FMT_BGRA,
                                      SWS_AREA, nullptr, nullptr, nullptr);
        if (!scaler) return false;
        SetScalerColors(scaler, frame);
        const size_t row = static_cast<size_t>(w) * 4;
        out.bgra.resize(row * h + 64);  // swscale may write a little past the end of a row
        uint8_t* const to[4]     = {out.bgra.data()};
        const int      stride[4] = {static_cast<int>(row)};
        const bool     ok        = sws_scale(scaler, frame->data, frame->linesize, 0, fh, to, stride) == h;
        out.bgra.resize(ok ? row * h : 0);
        out.w = static_cast<uint32_t>(w);
        out.h = static_cast<uint32_t>(h);
        return ok;
    }
};

ClipPictureReader::ClipPictureReader(const std::wstring& path, uint32_t w, uint32_t h) : impl_(std::make_unique<Impl>()) {
    impl_->want_w = w;
    impl_->want_h = h;
    if (!impl_->Open(path)) impl_.reset();
}

ClipPictureReader::~ClipPictureReader() = default;

bool ClipPictureReader::IsOpen() const { return impl_ != nullptr; }

bool ClipPictureReader::Read(double at_s, bool on, const std::atomic<bool>& stop, ClipPicture& out) {
    out = {};
    if (!impl_) return false;
    Impl& r = *impl_;
    const int64_t want = ClipStart(r.video) + static_cast<int64_t>(at_s / av_q2d(r.video->time_base));
    if (!on) {
        if (av_seek_frame(r.file, r.video->index, want, AVSEEK_FLAG_BACKWARD) < 0) return false;
        avcodec_flush_buffers(r.codec);
        r.ended = false;
    }
    using Next = ClipPictureReader::Impl::Next;
    if (r.Decode(stop) != Next::kFrame) return false;
    while (on && r.frame->best_effort_timestamp < want) {
        AVFrame* last = av_frame_clone(r.frame);
        if (!last) return false;
        const Next next = r.Decode(stop);
        if (next == Next::kEnd) {  // the clip ends before at_s: its last frame
            av_frame_unref(r.frame);
            av_frame_move_ref(r.frame, last);
        }
        av_frame_free(&last);
        if (next == Next::kFailed) return false;
        if (next == Next::kEnd) break;
    }
    return !stop && r.Scale(out);
}

bool ClipThumbnail(const std::wstring& path, uint32_t w, uint32_t h, ClipPicture& out) {
    const std::atomic<bool> stop{false};
    return ClipPictureReader(path, w, h).Read(0.0, false, stop, out);
}

void LowerThreadPriority() { setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 5); }

}  // namespace ombra_ui
