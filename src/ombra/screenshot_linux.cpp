// FFmpeg's PNG encoder: the engine has FFmpeg for its sound already, and GTK is the overlay's alone.
#include "ombra/screenshot.h"

#include "ombra/files.h"
#include "ombra/log.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
}

#include <climits>
#include <memory>

namespace ombra {

namespace {

bool Failed(const char* what, int err) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(err, text, sizeof(text));
    Log::Warn("screenshot: %s failed (%s)", what, text);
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

bool WriteBgraPng(const std::wstring& path, uint32_t width, uint32_t height, uint32_t row_pitch, const std::vector<uint8_t>& bgra) {
    if (width == 0 || height == 0 || width > INT_MAX / 4 || height > INT_MAX || row_pitch < width * 4 ||
        bgra.size() < static_cast<size_t>(row_pitch) * height) {
        Log::Warn("screenshot: WriteBgraPng called with inconsistent dimensions");
        return false;
    }
    const AVCodec* const codec = avcodec_find_encoder(AV_CODEC_ID_PNG);
    if (!codec) return Failed("finding the PNG encoder", AVERROR_ENCODER_NOT_FOUND);
    const std::unique_ptr<AVCodecContext, FreeContext> context(avcodec_alloc_context3(codec));
    const std::unique_ptr<AVFrame, FreeFrame>          frame(av_frame_alloc());
    const std::unique_ptr<AVPacket, FreePacket>        packet(av_packet_alloc());
    if (!context || !frame || !packet) return Failed("allocating", AVERROR(ENOMEM));

    context->width        = static_cast<int>(width);
    context->height       = static_cast<int>(height);
    context->pix_fmt      = AV_PIX_FMT_RGB24;  // no alpha: a screenshot is opaque
    context->time_base    = {1, 1};
    context->thread_count = 1;
    if (const int err = avcodec_open2(context.get(), codec, nullptr); err < 0) return Failed("avcodec_open2", err);

    frame->width  = context->width;
    frame->height = context->height;
    frame->format = context->pix_fmt;
    if (const int err = av_frame_get_buffer(frame.get(), 0); err < 0) return Failed("av_frame_get_buffer", err);
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t* from = bgra.data() + static_cast<size_t>(y) * row_pitch;
        uint8_t*       to   = frame->data[0] + static_cast<ptrdiff_t>(y) * frame->linesize[0];
        for (uint32_t x = 0; x < width; ++x, from += 4, to += 3) {
            to[0] = from[2];
            to[1] = from[1];
            to[2] = from[0];
        }
    }
    if (const int err = avcodec_send_frame(context.get(), frame.get()); err < 0) return Failed("avcodec_send_frame", err);
    if (const int err = avcodec_send_frame(context.get(), nullptr); err < 0) return Failed("flushing", err);
    if (const int err = avcodec_receive_packet(context.get(), packet.get()); err < 0) return Failed("avcodec_receive_packet", err);

    DiskFile file(path, DiskFile::Mode::kCreate);
    if (!file.IsOpen()) {
        Log::Warn("screenshot: could not open \"%ls\" for write (error %d)", path.c_str(), LastFileError());
        return false;
    }
    if (file.Write(packet->data, static_cast<size_t>(packet->size))) return true;
    Log::Warn("screenshot: could not write \"%ls\" (error %d)", path.c_str(), LastFileError());
    file.Close();
    RemoveFile(path);  // half a picture
    return false;
}

}  // namespace ombra
