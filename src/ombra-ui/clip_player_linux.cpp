#include "ombra-ui/clip_player.h"

#include "ombra-ui/clip_sound_linux.h"
#include "ombra-ui/draw_gpu_linux.h"
#include "ombra-ui/ffmpeg_clip.h"
#include "ombra-ui/ui/canvas_gsk.h"

#include "ombra/log.h"

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/imgutils.h>
}

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cwchar>
#include <deque>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace ombra_ui {

namespace {

constexpr double kNear = 0.001;  // s; the times asked for are rounded

struct Picture {
    std::shared_ptr<AVFrame> frame;
    double                   at = 0.0, length = 0.0;  // s; length 0 when the file doesn't say
};

std::shared_ptr<AVFrame> Hold(AVFrame* f) {
    return std::shared_ptr<AVFrame>(f, [](AVFrame* p) { av_frame_free(&p); });
}

// The GTK format that takes a frame as it is, or nothing.
std::optional<GdkMemoryFormat> FormatOf(const AVFrame* f) {
    if (f->format == AV_PIX_FMT_BGRA) return GDK_MEMORY_B8G8R8X8;
    if ((f->width | f->height) & 1) return std::nullopt;  // half a pixel of colour: GTK has no such size
    switch (f->format) {
        case AV_PIX_FMT_YUV420P:
        case AV_PIX_FMT_YUVJ420P: return GDK_MEMORY_G8_B8_R8_420;
        case AV_PIX_FMT_YUV420P10LE: return GDK_MEMORY_X6G10_X6B10_X6R10_420;
        case AV_PIX_FMT_NV12: return GDK_MEMORY_G8_B8R8_420;
        default: return std::nullopt;
    }
}

GdkColorState* ColorsOf(const AVFrame* f) {
    if (f->format == AV_PIX_FMT_BGRA) return gdk_color_state_ref(gdk_color_state_get_srgb());
    const AVColorSpace matrix = MatrixOf(f);
    const bool hdr = f->color_trc == AVCOL_TRC_SMPTE2084 || f->color_trc == AVCOL_TRC_ARIB_STD_B67;
    GdkCicpParams* p = gdk_cicp_params_new();
    gdk_cicp_params_set_color_primaries(p, hdr ? AVCOL_PRI_BT2020 : AVCOL_PRI_BT709);
    // Shown as they were captured, like every player does: a game's sRGB colours, though the file says BT.709.
    gdk_cicp_params_set_transfer_function(p, hdr ? static_cast<guint>(f->color_trc) : static_cast<guint>(AVCOL_TRC_IEC61966_2_1));
    gdk_cicp_params_set_matrix_coefficients(p, static_cast<guint>(matrix));
    gdk_cicp_params_set_range(p, f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P ? GDK_CICP_RANGE_FULL : GDK_CICP_RANGE_NARROW);
    GdkColorState* state = gdk_cicp_params_build_color_state(p, nullptr);
    g_object_unref(p);
    return state;
}

// The planes of a picture in the GPU's memory (AV_PIX_FMT_DRM_PRIME), as GTK names them.
struct GpuPlanes {
    struct Plane {
        int      fd;
        unsigned offset, stride;
    };
    uint32_t           fourcc = 0;
    uint64_t           modifier = 0;
    std::vector<Plane> planes;
};

// Nothing for one GTK wouldn't take. FFmpeg gives brightness and colour as layers of their own.
std::optional<GpuPlanes> PlanesOf(const AVFrame* f) {
    const auto* const d = reinterpret_cast<const AVDRMFrameDescriptor*>(f->data[0]);
    if (!d || d->nb_layers != 2 || ((f->width | f->height) & 1)) return std::nullopt;
    constexpr auto Code = [](const char (&c)[5]) {
        return static_cast<uint32_t>(c[0]) | static_cast<uint32_t>(c[1]) << 8 | static_cast<uint32_t>(c[2]) << 16 | static_cast<uint32_t>(c[3]) << 24;
    };
    GpuPlanes out;
    if (d->layers[0].format == Code("R8  ")) out.fourcc = Code("NV12");
    else if (d->layers[0].format == Code("R16 ")) out.fourcc = Code("P010");
    else return std::nullopt;
    out.modifier = d->objects[0].format_modifier;
    for (int l = 0; l < 2; ++l) {
        if (d->layers[l].nb_planes != 1) return std::nullopt;  // compressed, with planes of its own for that
        const AVDRMPlaneDescriptor& p = d->layers[l].planes[0];
        if (d->objects[p.object_index].format_modifier != out.modifier) return std::nullopt;
        out.planes.push_back({d->objects[p.object_index].fd, static_cast<unsigned>(p.offset), static_cast<unsigned>(p.pitch)});
    }
    return out;
}

std::shared_ptr<Image> ImageOnGpu(const std::shared_ptr<AVFrame>& frame) {
    const std::optional<GpuPlanes> gpu = PlanesOf(frame.get());
    GdkColorState* const           colors = gpu && !GpuFailuresForTest().draw.Fails() ? ColorsOf(frame.get()) : nullptr;
    if (!colors) return nullptr;
    GdkDmabufTextureBuilder* const b = gdk_dmabuf_texture_builder_new();
    gdk_dmabuf_texture_builder_set_display(b, gdk_display_get_default());
    gdk_dmabuf_texture_builder_set_width(b, static_cast<unsigned>(frame->width));
    gdk_dmabuf_texture_builder_set_height(b, static_cast<unsigned>(frame->height));
    gdk_dmabuf_texture_builder_set_fourcc(b, gpu->fourcc);
    gdk_dmabuf_texture_builder_set_modifier(b, gpu->modifier);
    gdk_dmabuf_texture_builder_set_n_planes(b, static_cast<unsigned>(gpu->planes.size()));
    for (unsigned i = 0; i < gpu->planes.size(); ++i) {
        gdk_dmabuf_texture_builder_set_fd(b, i, gpu->planes[i].fd);
        gdk_dmabuf_texture_builder_set_offset(b, i, gpu->planes[i].offset);
        gdk_dmabuf_texture_builder_set_stride(b, i, gpu->planes[i].stride);
    }
    gdk_dmabuf_texture_builder_set_color_state(b, colors);
    gdk_color_state_unref(colors);
    auto* const held = new std::shared_ptr<AVFrame>(frame);
    const auto  drop = [](void* p) { delete static_cast<std::shared_ptr<AVFrame>*>(p); };
    GError*     why = nullptr;
    GdkTexture* const texture = gdk_dmabuf_texture_builder_build(b, drop, held, &why);
    g_object_unref(b);
    if (texture) return ImageOf(texture);
    drop(held);
    ombra::Log::Warn("clips: a picture on the GPU can't be drawn (%s)", why ? why->message : "?");
    g_clear_error(&why);
    return nullptr;
}

// The frame as a texture that keeps it. No copy: its planes are in one buffer (Decoder::GetBuffer, dav1d, swscale).
std::shared_ptr<Image> ImageOfFrame(const std::shared_ptr<AVFrame>& frame) {
    const AVFrame* f = frame.get();
    if (f->format == AV_PIX_FMT_DRM_PRIME) return ImageOnGpu(frame);
    const std::optional<GdkMemoryFormat> format = FormatOf(f);
    if (!format || !f->buf[0] || f->buf[1]) return nullptr;
    GdkColorState* const colors = ColorsOf(f);
    if (!colors) return nullptr;
    auto* const held = new std::shared_ptr<AVFrame>(frame);
    GBytes* const bytes = g_bytes_new_with_free_func(f->buf[0]->data, f->buf[0]->size,
                                                     [](void* p) { delete static_cast<std::shared_ptr<AVFrame>*>(p); }, held);
    GdkMemoryTextureBuilder* b = gdk_memory_texture_builder_new();
    gdk_memory_texture_builder_set_bytes(b, bytes);
    gdk_memory_texture_builder_set_width(b, f->width);
    gdk_memory_texture_builder_set_height(b, f->height);
    gdk_memory_texture_builder_set_format(b, *format);
    gdk_memory_texture_builder_set_color_state(b, colors);
    for (unsigned i = 0; i < 4 && f->data[i]; ++i) {
        gdk_memory_texture_builder_set_offset(b, i, static_cast<gsize>(f->data[i] - f->buf[0]->data));
        gdk_memory_texture_builder_set_stride_for_plane(b, i, static_cast<gsize>(f->linesize[i]));
    }
    GdkTexture* const texture = gdk_memory_texture_builder_build(b);
    g_object_unref(b);
    g_bytes_unref(bytes);
    gdk_color_state_unref(colors);
    return ImageOf(texture);
}

// Decodes on its own thread, a few pictures ahead of the clock.
class Decoder {
public:
    // `gpu`: a device file to decode with (DecodeDevice), or empty. `drawn`: what GTK can draw from that GPU's memory.
    Decoder(const PlayClock& clock, std::string gpu, GdkDmabufFormats* drawn)
        : clock_(clock), gpu_(std::move(gpu)), drawn_(drawn ? gdk_dmabuf_formats_ref(drawn) : nullptr), thread_([this] { Run(); }) {}
    ~Decoder() {
        {
            const std::lock_guard lock(mutex_);
            quit_ = stop_ = true;
        }
        wake_.notify_one();
        thread_.join();
        av_buffer_unref(&device_);
        if (drawn_) gdk_dmabuf_formats_unref(drawn_);
    }

    struct Opened {
        int    error = 0;  // FFmpeg's
        double duration = 0.0;
    };

    // Another file, or none (it is let go of without a wait), at `seconds`. `seek` names this and every
    // later Seek, each its own.
    void Open(const std::wstring& path, uint32_t seek) {
        {
            const std::lock_guard lock(mutex_);
            path_ = path;
            reopen_ = stop_ = true;
            opened_.reset();
            landed_.reset();
            ahead_.clear();
            target_ = 0.0;
            seek_ = seek;
            gpu_off_ = false;
        }
        wake_.notify_one();
    }
    void Seek(double seconds, uint32_t seek) {
        {
            const std::lock_guard lock(mutex_);
            target_ = seconds;
            seek_ = seek;
        }
        wake_.notify_one();
    }
    // The rest of this clip on the CPU, from the next Seek.
    void LeaveGpu() { gpu_off_ = true; }
    void Wake() {
        { const std::lock_guard lock(mutex_); }
        wake_.notify_one();
    }

    std::optional<Opened> TakeOpened() {
        const std::lock_guard lock(mutex_);
        return std::exchange(opened_, std::nullopt);
    }
    // A finished seek's name and picture (empty: nothing could be decoded there).
    std::optional<std::pair<uint32_t, Picture>> TakeLanded() {
        const std::lock_guard lock(mutex_);
        return std::exchange(landed_, std::nullopt);
    }
    // The picture for `now`, if another one than the last is due. `since` is how far the clock went since
    // the last call: a clip as fast as the screen would now and then skip one and then show one twice, as
    // calls are never quite even, so a picture that is only just due, or about to be, follows the count.
    std::optional<Picture> TakeDue(double now, double since) {
        std::optional<Picture> due;
        {
            const std::lock_guard lock(mutex_);
            size_t n = 0;
            while (n < ahead_.size() && ahead_[n].at <= now) ++n;
            if (step_ > 0.0 && !ahead_.empty()) {
                const auto usual = static_cast<size_t>(std::llround((std::max)(0.0, since) / step_));
                const double slack = 0.3 * step_;
                if (n + 1 == usual && n < ahead_.size() && ahead_[n].at - now < slack) ++n;
                else if (n == usual + 1 && now - ahead_[n - 1].at < slack) --n;
            }
            if (n) {
                due = std::move(ahead_[n - 1]);
                ahead_.erase(ahead_.begin(), ahead_.begin() + static_cast<ptrdiff_t>(n));
            }
        }
        if (due) wake_.notify_one();
        return due;
    }

private:
    static constexpr size_t kAhead = 6;

    // ---- The thread's

    // How the planes' lines are sized is ported from FFmpeg n8.1 libavcodec/get_buffer.c
    // (update_frame_pool), LGPL-2.1-or-later.
    static int GetBuffer(AVCodecContext* c, AVFrame* f, int flags) {
        auto& self = *static_cast<Decoder*>(c->opaque);
        const auto format = static_cast<AVPixelFormat>(f->format);
        if (!(c->codec->capabilities & AV_CODEC_CAP_DR1) || (format != AV_PIX_FMT_YUV420P && format != AV_PIX_FMT_YUVJ420P && format != AV_PIX_FMT_YUV420P10LE))
            return avcodec_default_get_buffer2(c, f, flags);
        int w = f->width, h = f->height, align[AV_NUM_DATA_POINTERS]{};
        avcodec_align_dimensions2(c, &w, &h, align);
        int lines[4]{};
        for (bool even = false; !even; w += w & -w) {  // the planes keep their proportions
            if (const int bad = av_image_fill_linesizes(lines, format, w); bad < 0) return bad;
            even = true;
            for (int i = 0; i < 3; ++i) even &= lines[i] % (std::max)(align[i], 64) == 0;
        }
        ptrdiff_t strides[4];
        std::copy_n(lines, 4, strides);
        size_t sizes[4]{};
        if (const int bad = av_image_fill_plane_sizes(sizes, format, h, strides); bad < 0) return bad;
        constexpr size_t kPast = 128;  // decoders write a little past a plane
        size_t total = kPast;
        for (size_t& s : sizes) total += s ? (s = FFALIGN(s + kPast, 64)) : 0;
        {
            const std::lock_guard lock(self.pool_mutex_);  // frame threads ask at the same time
            if (!self.pool_ || self.pool_size_ != total) {
                av_buffer_pool_uninit(&self.pool_);  // goes when its last buffer comes back
                self.pool_ = av_buffer_pool_init(total, nullptr);
                self.pool_size_ = total;
            }
            f->buf[0] = self.pool_ ? av_buffer_pool_get(self.pool_) : nullptr;
        }
        if (!f->buf[0]) return AVERROR(ENOMEM);
        uint8_t* p = reinterpret_cast<uint8_t*>(FFALIGN(reinterpret_cast<uintptr_t>(f->buf[0]->data), 64));
        for (int i = 0; i < 3; ++i) {
            f->data[i] = p;
            f->linesize[i] = lines[i];
            p += sizes[i];
        }
        f->extended_data = f->data;
        return 0;
    }

    void CloseFile() {
        sws_freeContext(std::exchange(scaler_, nullptr));
        avcodec_free_context(&codec_);
        avformat_close_input(&file_);
        av_buffer_pool_uninit(&pool_);
        video_ = nullptr;
    }

    int OpenFile(const std::wstring& path) {
        file_ = avformat_alloc_context();
        if (!file_) return AVERROR(ENOMEM);
        file_->interrupt_callback = {[](void* self) { return static_cast<Decoder*>(self)->stop_.load() ? 1 : 0; }, this};
        if (const int bad = OpenClipFile(&file_, path); bad < 0) return bad;
        const int index = av_find_best_stream(file_, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        if (index < 0) return index;
        video_ = file_->streams[index];
        for (unsigned i = 0; i < file_->nb_streams; ++i)
            if (file_->streams[i] != video_) file_->streams[i]->discard = AVDISCARD_ALL;
        if (OpenOnGpu()) return 0;
        const AVCodec* decoder = avcodec_find_decoder(video_->codecpar->codec_id);
        return decoder ? OpenCodec(decoder, false) : AVERROR_DECODER_NOT_FOUND;
    }

    // True if the clip's first picture came out in the GPU's memory as GTK can draw it. Not every GPU has every
    // codec, size or number of bits, and only decoding one tells.
    bool OpenOnGpu() {
        if (gpu_.empty() || !drawn_) return false;
        if (const ClipCrop crop(video_->codecpar); crop.left || crop.top) return false;  // FFmpeg can't cut these there
        const AVCodec* decoder = nullptr;
        for (void* at = nullptr; const AVCodec* c = av_codec_iterate(&at);) {
            if (c->id != video_->codecpar->codec_id || !av_codec_is_decoder(c)) continue;
            for (int i = 0; const AVCodecHWConfig* way = avcodec_get_hw_config(c, i); ++i)
                if (way->device_type == AV_HWDEVICE_TYPE_VAAPI && (way->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) decoder = c;
            if (decoder) break;
        }
        if (!decoder) return false;
        if (!device_ && av_hwdevice_ctx_create(&device_, AV_HWDEVICE_TYPE_VAAPI, gpu_.c_str(), nullptr, 0) < 0) {
            ombra::Log::Info("clips: the GPU doesn't decode here, so the CPU does");
            gpu_.clear();
            return false;
        }
        Picture first;
        if (OpenCodec(decoder, true) >= 0 && Next(first) && Map(first) && first.frame->format == AV_PIX_FMT_DRM_PRIME)
            if (const auto p = PlanesOf(first.frame.get()); p && gdk_dmabuf_formats_contains(drawn_, p->fourcc, p->modifier)) {
                read_to_ = AV_NOPTS_VALUE;  // the first Find begins with a Jump
                return true;
            }
        first = {};
        avcodec_free_context(&codec_);
        av_seek_frame(file_, video_->index, 0, AVSEEK_FLAG_BACKWARD);
        return false;
    }

    int OpenCodec(const AVCodec* decoder, bool on_gpu) {
        on_gpu_ = on_gpu;
        codec_ = avcodec_alloc_context3(decoder);
        if (!codec_) return AVERROR(ENOMEM);
        if (const int bad = avcodec_parameters_to_context(codec_, video_->codecpar); bad < 0) return bad;
        codec_->pkt_timebase = video_->time_base;
        // Each holds pictures of its own. Past 8 a seek gets no faster (250 pictures of 1440p H.264: 0.45 s with 4,
        // 0.35 with 8 and with 16) and only costs memory.
        codec_->thread_count = on_gpu ? 1 : static_cast<int>(std::clamp(std::thread::hardware_concurrency(), 2u, 8u));
        if (on_gpu) {
            codec_->hw_device_ctx   = av_buffer_ref(device_);
            codec_->extra_hw_frames = static_cast<int>(kAhead) + 8;  // waiting, plus those found, shown and being drawn
        }
        codec_->opaque       = this;
        codec_->get_buffer2  = &GetBuffer;
        ended_ = false;
        last_ = {};
        read_to_ = AV_NOPTS_VALUE;
        return avcodec_open2(codec_, decoder, nullptr);
    }

    double Seconds(int64_t ticks) const { return static_cast<double>(ticks) * av_q2d(video_->time_base); }
    int64_t Ticks(double seconds) const { return ClipStart(video_) + std::llround(seconds / av_q2d(video_->time_base)); }

    // The next picture, to go through Map before it is drawn; false at the end, or when nothing can be decoded
    // any more (failed_ says so if the CPU may still do it). A damaged packet is passed over, as the one after
    // it may do.
    bool Next(Picture& out) {
        const auto stuck = [&] {
            failed_ = on_gpu_ && !stop_;
            return false;
        };
        if (!codec_) return false;
        constexpr int kPacketsWithoutPicture = 128;  // more than frame threads and a decoder's reordering hold back
        for (int i = 0; i < kPacketsWithoutPicture && !stop_;) {
            AVFrame* raw = av_frame_alloc();
            if (!raw) return false;
            std::shared_ptr<AVFrame> frame = Hold(raw);
            const int got = avcodec_receive_frame(codec_, raw);
            if (got == 0) {
                const int64_t ts = raw->best_effort_timestamp;
                out.at     = ts == AV_NOPTS_VALUE ? last_.at + last_.length : Seconds(ts - ClipStart(video_));
                out.length = Seconds(raw->duration);
                out.frame  = Ready(std::move(frame));
                if (!out.frame) return stuck();
                last_.at = out.at;
                last_.length = out.length;
                return true;
            }
            if (got == AVERROR_INVALIDDATA) {
                ++i;
                continue;
            }
            if (got == AVERROR_EOF || (ended_ && got == AVERROR(EAGAIN))) return false;
            if (got != AVERROR(EAGAIN)) return stuck();
            if (av_read_frame(file_, packet_.get()) < 0) {
                ended_ = true;
                avcodec_send_packet(codec_, nullptr);  // what it still holds comes out
                continue;
            }
            if (packet_->stream_index == video_->index) {
                ++i;
                if (packet_->dts != AV_NOPTS_VALUE) read_to_ = packet_->dts;
                const int sent = avcodec_send_packet(codec_, packet_.get());
                if (on_gpu_ && sent < 0 && sent != AVERROR(EAGAIN) && sent != AVERROR_INVALIDDATA) {  // the GPU's fault, not the file's
                    av_packet_unref(packet_.get());
                    return stuck();
                }
            }
            av_packet_unref(packet_.get());
        }
        return stuck();
    }

    // Cropped, and in a format GTK takes.
    std::shared_ptr<AVFrame> Ready(std::shared_ptr<AVFrame> frame) {
        if (frame->format == AV_PIX_FMT_VAAPI && (frame->crop_left || frame->crop_top)) return nullptr;  // FFmpeg can't cut these off there
        if (!ClipCrop(video_->codecpar).Apply(frame.get(), video_->codecpar)) return nullptr;
        if (frame->format == AV_PIX_FMT_VAAPI) return frame;  // Map does the rest, for those that are shown
        if (FormatOf(frame.get()) && !frame->buf[1]) return frame;
        std::shared_ptr<AVFrame> bgra = Hold(av_frame_alloc());
        if (!bgra) return nullptr;
        bgra->format = AV_PIX_FMT_BGRA;
        bgra->width  = frame->width;
        bgra->height = frame->height;
        scaler_ = sws_getCachedContext(scaler_, frame->width, frame->height, static_cast<AVPixelFormat>(frame->format), frame->width, frame->height,
                                       AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!scaler_ || av_frame_get_buffer(bgra.get(), 0) < 0) return nullptr;
        SetScalerColors(scaler_, frame.get());
        sws_scale(scaler_, frame->data, frame->linesize, 0, frame->height, bgra->data, bgra->linesize);
        return bgra;
    }

    // Makes a picture decoded on the GPU one to draw; others are already. False if it can't be.
    static bool Map(Picture& p) {
        AVFrame* const f = p.frame.get();
        if (!f || f->format != AV_PIX_FMT_VAAPI) return true;
        const AVPixelFormat kind = reinterpret_cast<const AVHWFramesContext*>(f->hw_frames_ctx->data)->sw_format;
        if (kind != AV_PIX_FMT_NV12 && kind != AV_PIX_FMT_P010) return false;
        std::shared_ptr<AVFrame> out = Hold(av_frame_alloc());
        if (!out || GpuFailuresForTest().map.Fails()) return false;
        out->format = AV_PIX_FMT_DRM_PRIME;
        if (av_hwframe_map(out.get(), f, AV_HWFRAME_MAP_READ | AV_HWFRAME_MAP_DIRECT) < 0 || av_frame_copy_props(out.get(), f) < 0) return false;
        out->width  = f->width;
        out->height = f->height;
        p.frame = std::move(out);
        return true;
    }

    // The rest of this clip without the GPU. A Jump must follow.
    void ToCpu() {
        ombra::Log::Warn("clips: the GPU can't go on with this clip, so the CPU does");
        avcodec_free_context(&codec_);
        const AVCodec* const decoder = avcodec_find_decoder(video_->codecpar->codec_id);
        if (!decoder || OpenCodec(decoder, false) < 0) avcodec_free_context(&codec_);
    }

    bool Jump(double to) { return JumpTo(Ticks(to + kNear)); }
    bool JumpTo(int64_t ticks) {
        if (!codec_ || av_seek_frame(file_, video_->index, ticks, AVSEEK_FLAG_BACKWARD) < 0) return false;
        avcodec_flush_buffers(codec_);
        ended_ = false;
        last_ = {};
        read_to_ = AV_NOPTS_VALUE;
        return true;
    }

    // Whether a keyframe at or before `to` lies past everything read so far.
    bool KeyframeAhead(double to) const {
        if (read_to_ == AV_NOPTS_VALUE) return true;
        const int          i = av_index_search_timestamp(video_, Ticks(to + kNear), AVSEEK_FLAG_BACKWARD);
        const AVIndexEntry* e = i < 0 ? nullptr : avformat_index_get_entry(video_, i);
        return e && e->timestamp > read_to_;
    }

    // To the keyframe before the one that a jump to `ticks` begins at, whose place then goes to `ticks`. False without one.
    bool JumpBefore(int64_t& ticks) {
        const int i = av_index_search_timestamp(video_, ticks, AVSEEK_FLAG_BACKWARD);
        const int before = i < 0 ? -1 : av_index_search_timestamp(video_, avformat_index_get_entry(video_, i)->timestamp - 1, AVSEEK_FLAG_BACKWARD);
        if (before < 0) return false;
        ticks = avformat_index_get_entry(video_, before)->timestamp;
        return JumpTo(ticks);
    }

    // The picture showing at `to`, ready to draw; the ones decoded past it go to ahead_.
    Picture Find(double to) {
        if (gpu_off_ && on_gpu_) {
            {
                const std::lock_guard lock(mutex_);
                ahead_.clear();
            }
            ToCpu();
        }
        failed_ = false;
        Picture p = Look(to);
        if (!failed_ && Map(p)) return p;
        ToCpu();
        return Look(to);
    }
    Picture Look(double to) {
        Picture showing, next;
        {
            const std::lock_guard lock(mutex_);
            while (!ahead_.empty() && ahead_.front().at <= to + kNear) {
                showing = std::move(ahead_.front());
                ahead_.pop_front();
            }
            if (showing.frame && !ahead_.empty()) return showing;  // a step forward
            ahead_.clear();
        }
        // Going on from here beats going back to the keyframe that the pictures here came from too.
        const bool on = !ended_ && read_to_ != AV_NOPTS_VALUE && last_.at <= to + kNear && !KeyframeAhead(to) && (showing.frame || last_.at + last_.length <= to + kNear);
        if (!on) {
            showing = {};
            if (!Jump(to)) return showing;
        }
        if (showing.frame && showing.length > 0.0 && showing.at + showing.length > to + kNear) return showing;
        int64_t from = Ticks(to + kNear);
        while (Next(next)) {
            if (next.at > to + kNear) {
                // Pictures shown just before a keyframe can lie behind it in the file, and need the one before it.
                if (!showing.frame && !on && JumpBefore(from)) continue;
                if (!showing.frame) return next;
                Keep(std::move(next));
                return showing;
            }
            showing = std::move(next);
            next = {};
            if (showing.length > 0.0 && showing.at + showing.length > to + kNear) return showing;
        }
        return showing;  // the clip's last
    }

    void Keep(Picture&& p) {
        if (!Map(p)) {
            failed_ = true;
            return;
        }
        const std::lock_guard lock(mutex_);
        if (last_.length > 0.0) step_ = last_.length;
        ahead_.push_back(std::move(p));
    }

    void Run() {
        ombra::Log::SetThreadName("clip-frames");
        uint32_t done = 0;    // the seek last finished
        bool     over = true;  // nothing more to decode from here on
        std::unique_lock lock(mutex_);
        for (;;) {
            // Playing with the queue full, the pictures the screen is too slow for make room.
            const auto room = [&] { return !over && ahead_.size() < kAhead; };
            const auto something = [&] { return quit_ || reopen_ || (file_ && seek_ != done) || room(); };
            while (!something()) {
                const PlayClock::Now c = clock_.Get();
                if (over || !c.running || ahead_.size() < 2) {
                    wake_.wait(lock);
                    continue;
                }
                const double late = ahead_[1].at + 0.3 * step_ - c.At(SteadyNs());
                if (late <= 0.0) ahead_.pop_front();
                else wake_.wait_for(lock, std::chrono::duration<double>((std::min)(late / c.rate, 1.0)));
            }
            if (quit_) break;
            if (reopen_) {
                const std::wstring path = path_;
                reopen_ = stop_ = false;
                ahead_.clear();
                lock.unlock();
                CloseFile();
                Opened o;
                if (!path.empty()) o.error = OpenFile(path);
                if (o.error < 0) CloseFile();
                else if (video_) o = Describe();
                lock.lock();
                over = true;
                done = seek_ - 1;
                if (!path.empty() && !reopen_) opened_ = o;
                continue;
            }
            if (seek_ != done) {
                const uint32_t seek = seek_;
                const double   to = target_;
                lock.unlock();
                Picture p = Find((std::max)(0.0, to));
                lock.lock();
                if (reopen_) continue;
                done = seek;
                over = false;
                landed_.emplace(seek, std::move(p));
                continue;
            }
            lock.unlock();
            const PlayClock::Now c = clock_.Get();
            // A decoder too slow for the clip goes on at the next keyframe, or it would never catch up.
            double next = last_.at + last_.length;
            if (const double now = c.At(SteadyNs()); c.running && now > last_.at + 0.3 && !ended_ && KeyframeAhead(now + 0.2)) Jump(next = now + 0.2);
            Picture p;
            failed_ = false;
            bool more = Next(p);
            if (more) Keep(std::move(p));
            if (failed_) {  // the CPU goes on from the same picture
                ToCpu();
                more = Jump(next);
                int64_t from = Ticks(next + kNear);
                bool    before = false;  // came by a picture before `next`, so none is missing (see Look)
                while (more && (more = Next(p))) {
                    if (p.at < next - kNear) before = true;
                    else if (before || p.at <= next + kNear || !JumpBefore(from)) break;
                }
                if (more) Keep(std::move(p));
            }
            lock.lock();
            if (!more) over = true;
        }
        lock.unlock();
        CloseFile();
    }

    Opened Describe() const {
        Opened o;
        o.duration = file_->duration > 0 ? static_cast<double>(file_->duration) / AV_TIME_BASE : Seconds((std::max<int64_t>)(0, video_->duration));
        return o;
    }

    const PlayClock& clock_;

    std::string             gpu_;  // the thread's, down to failed_
    GdkDmabufFormats* const drawn_;
    AVBufferRef*            device_ = nullptr;  // kept from clip to clip
    bool                    on_gpu_ = false;    // codec_ decodes there
    bool                    failed_ = false;    // a picture couldn't be had, though the clip goes on
    std::atomic<bool>       gpu_off_{false};    // GTK couldn't draw one from there

    std::mutex              mutex_;  // down to ahead_ and step_
    std::condition_variable wake_;
    std::wstring            path_;
    bool                    reopen_ = false, quit_ = false;
    std::atomic<bool>       stop_{false};  // breaks off what the thread is at
    double                  target_ = 0.0;
    uint32_t                seek_ = 0;
    std::optional<Opened>   opened_;
    std::optional<std::pair<uint32_t, Picture>> landed_;
    std::deque<Picture>     ahead_;
    double                  step_ = 0.0;  // from one picture to the next

    AVFormatContext* file_   = nullptr;
    AVCodecContext*  codec_  = nullptr;
    AVStream*        video_  = nullptr;
    SwsContext*      scaler_ = nullptr;
    std::unique_ptr<AVPacket, void (*)(AVPacket*)> packet_{av_packet_alloc(), [](AVPacket* p) { av_packet_free(&p); }};
    std::mutex       pool_mutex_;
    AVBufferPool*    pool_      = nullptr;
    size_t           pool_size_ = 0;
    Picture          last_;  // the last one decoded (its times only)
    int64_t          read_to_ = AV_NOPTS_VALUE;
    bool             ended_ = false;  // every packet went in

    std::thread thread_;  // last: it uses all of the above
};

class FilePlayer final : public ClipPlayer {
public:
    bool Init(ID3D11Device*, std::shared_ptr<TrackGains> gains) override {
        if (decoder_) return true;
        sound_   = std::make_unique<ClipSound>(clock_, std::move(gains));
        GdkDisplay* const display = DecodeDevice().empty() ? nullptr : gdk_display_get_default();
        decoder_ = std::make_unique<Decoder>(clock_, DecodeDevice(), display ? gdk_display_get_dmabuf_formats(display) : nullptr);
        SetVolume(volume_);
        return true;
    }
    bool Initialized() const override { return decoder_ != nullptr; }

    void Open(const std::wstring& path) override {
        if (!decoder_) return;
        Reset();
        state_ = State::Loading;
        seeking_ = true;
        decoder_->Open(path, ++seek_);
        sound_->Open(path);
        SetClock(0.0, true);
    }
    void Close() override {
        if (!decoder_ || state_ == State::Empty) return;
        Reset();
        decoder_->Open({}, ++seek_);
        sound_->Open({});
        SetClock(0.0, true);
    }

    State GetState() const override { return state_; }
    const std::wstring& Error() const override { return error_; }

    void Play() override {
        if (state_ == State::Loading) playing_ = true;
        if (state_ != State::Ready || Playing()) return;
        playing_ = true;
        if (Position() >= duration_) Seek(loop_end_ > loop_start_ ? loop_start_ : 0.0);
        else if (!seeking_) SetClock(at_, false, kStartS);
        else SetClock(at_, false);
    }
    void Pause() override {
        if (!playing_) return;
        const double at = state_ == State::Ready ? Position() : at_;
        playing_ = false;
        SetClock(at, true);
    }
    bool Playing() const override { return playing_ && !ended_ && (state_ == State::Loading || state_ == State::Ready); }

    void Seek(double seconds) override {
        if (state_ != State::Loading && state_ != State::Ready) return;
        const double to = std::clamp(seconds, 0.0, state_ == State::Ready ? duration_ : (std::max)(0.0, seconds));
        ended_ = false;
        seeking_ = true;
        decoder_->Seek(to, ++seek_);
        SetClock(to, true);
    }
    double Position() const override { return state_ == State::Ready ? (std::min)(clock_.Get().At(SteadyNs()), duration_) : 0.0; }
    bool Seeking() const override { return state_ == State::Ready && seeking_; }
    bool Ended() const override { return state_ == State::Ready && ended_; }
    double Duration() const override { return state_ == State::Ready ? duration_ : 0.0; }

    void SetMuted(bool muted) override {
        muted_ = muted;
        SetVolume(volume_);
    }
    bool Muted() const override { return muted_; }
    void SetVolume(double volume) override {
        volume_ = std::clamp(volume, 0.0, 1.0);
        if (sound_) sound_->SetLevel(muted_ ? 0.0f : static_cast<float>(volume_));
    }
    double Volume() const override { return volume_; }
    void SetRate(double rate) override {
        if (!(rate > 0.0) || rate == rate_) return;
        const double at = clock_.Get().At(SteadyNs());
        rate_ = rate;
        if (decoder_) SetClock(at, true);
    }
    double Rate() const override { return rate_; }
    void SetLoop(double start, double end) override { loop_start_ = start; loop_end_ = end; }

    bool Tick(uint32_t, uint32_t) override {  // the picture has the clip's size: GTK scales it
        if (state_ != State::Loading && state_ != State::Ready) return false;
        bool changed = false;
        auto landed = decoder_->TakeLanded();  // before the file it is from, which was known earlier
        if (const auto opened = decoder_->TakeOpened()) {
            if (opened->error < 0) return Fail(opened->error);
            duration_ = opened->duration;
        }
        if (landed) {
            changed = Show(landed->second);
            if (!changed && OnGpu(landed->second)) {
                decoder_->LeaveGpu();
                decoder_->Seek(at_, ++seek_);  // the same place again
            } else if (landed->first == seek_) {
                if (state_ == State::Loading) {
                    if (!changed) return Fail(AVERROR_INVALIDDATA);
                    state_ = State::Ready;
                    at_ = (std::min)(at_, duration_);
                }
                seeking_ = false;
                if (playing_) SetClock(at_, false);
            }
        }
        if (state_ != State::Ready || seeking_ || !Playing()) return changed;

        const double now = Position();
        // A part up to the clip's end can end a hair past what the file says is its length.
        const double loop_end = loop_end_ < duration_ + 0.05 ? (std::min)(loop_end_, duration_) : loop_end_;
        if (loop_end_ > loop_start_ && now >= loop_end) {
            Seek(loop_start_);
            return changed;
        }
        if (now >= duration_) {
            playing_ = false;
            ended_ = true;
            SetClock(duration_, true);
        }
        if (auto due = decoder_->TakeDue(now, now - ticked_at_)) {
            const bool shown = Show(*due);
            changed |= shown;
            if (!shown && OnGpu(*due)) {
                decoder_->LeaveGpu();
                if (!ended_) Seek(now);
                else decoder_->Seek(now, ++seek_);  // the last picture, and still at the end
                return changed;
            }
        }
        ticked_at_ = now;
        return changed;
    }

    Image* Frame() const override { return image_.get(); }
    uint32_t VideoWidth() const override { return w_; }
    uint32_t VideoHeight() const override { return h_; }

private:
    void Reset() {
        state_ = State::Empty;
        error_.clear();
        image_.reset();
        playing_ = ended_ = seeking_ = false;
        loop_start_ = loop_end_ = duration_ = 0.0;
        w_ = h_ = 0;
    }

    // The clock at `at`: held, or running `lead` seconds from now when the clip plays. `cue`: the sound
    // starts over from there; without it, it goes on with what it has decoded for that place.
    void SetClock(double at, bool cue, double lead = 0.0) {
        at_ = at;
        const bool run = playing_ && !seeking_ && !ended_ && state_ == State::Ready && at < duration_;
        clock_.Set({at, SteadyNs() + static_cast<int64_t>(lead * 1e9), rate_, run, playing_ && !ended_, cue ? ++cue_ : cue_});
        ticked_at_ = at;
        sound_->Wake();
        if (run) decoder_->Wake();
    }

    static bool OnGpu(const Picture& p) { return p.frame && p.frame->format == AV_PIX_FMT_DRM_PRIME; }

    bool Show(const Picture& p) {
        std::shared_ptr<Image> image = p.frame ? ImageOfFrame(p.frame) : nullptr;
        if (!image) return false;
        image_ = std::move(image);
        w_ = static_cast<uint32_t>(p.frame->width);
        h_ = static_cast<uint32_t>(p.frame->height);
        return true;
    }

    bool Fail(int error) {
        char why[AV_ERROR_MAX_STRING_SIZE]{};
        av_strerror(error, why, sizeof why);
        ombra::Log::Warn("clips: the clip can't be played (%s)", why);
        playing_ = false;
        state_ = State::Failed;
        SetClock(0.0, true);
        wchar_t buf[96];
        std::swprintf(buf, std::size(buf), L"This clip can't be played (error %d)", error);
        error_ = buf;
        return true;
    }

    PlayClock clock_;
    std::unique_ptr<ClipSound> sound_;
    std::unique_ptr<Decoder>   decoder_;

    State        state_ = State::Empty;
    std::wstring error_;
    std::shared_ptr<Image> image_;
    uint32_t w_ = 0, h_ = 0;
    double   duration_ = 0.0;
    double   at_ = 0.0;         // where the clock was last set
    double   ticked_at_ = 0.0;
    bool     playing_ = false;  // asked for; the end stops it
    bool     ended_ = false, seeking_ = false;
    bool     muted_ = false;
    double   volume_ = 1.0, rate_ = 1.0;
    double   loop_start_ = 0.0, loop_end_ = 0.0;
    uint32_t seek_ = 0, cue_ = 0;
};

}  // namespace

std::unique_ptr<ClipPlayer> ClipPlayer::Make() { return std::make_unique<FilePlayer>(); }

bool ClipPlayer::HasDecoder(ombra::VideoCodec codec) {
    const AVCodecID id = codec == ombra::VideoCodec::AV1    ? AV_CODEC_ID_AV1
                         : codec == ombra::VideoCodec::HEVC ? AV_CODEC_ID_HEVC
                                                            : AV_CODEC_ID_H264;
    const AVCodec* decoder = avcodec_find_decoder(id);
    // FFmpeg's own "av1" only drives graphics cards; the ones that decode by themselves are listed first.
    return decoder && std::string_view(decoder->name) != "av1";
}

}  // namespace ombra_ui
