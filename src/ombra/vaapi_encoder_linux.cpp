// The shared surface follows OBS Studio 30.2.3, plugins/obs-ffmpeg/obs-ffmpeg-vaapi.c (GPL-2.0-or-later).
#include "ombra/vaapi_encoder.h"

#include "ombra/die.h"
#include "ombra/gpu_linux.h"
#include "ombra/log.h"
#include "ombra/nv12_draw_linux.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/opt.h>
#include <va/va.h>
}

#include <algorithm>
#include <cstdint>

namespace ombra {

namespace {

struct Free {
    void operator()(AVCodecContext* p) const { avcodec_free_context(&p); }
    void operator()(AVBufferRef* p) const { av_buffer_unref(&p); }
    void operator()(AVFrame* p) const { av_frame_free(&p); }
    void operator()(AVPacket* p) const { av_packet_free(&p); }
};
template <class T>
using Owned = std::unique_ptr<T, Free>;

std::string AvText(int status) {
    char text[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(status, text, sizeof(text));
    return text;
}

// The sizes the driver encodes `codec` at; nullopt when it has no encoder for it or doesn't say.
std::optional<IVideoEncoder::SizeRange> ReadSizeLimits(AVBufferRef* device, VideoCodec codec) {
    const auto* const base    = reinterpret_cast<const AVHWDeviceContext*>(device->data);
    const VADisplay   display = static_cast<const AVVAAPIDeviceContext*>(base->hwctx)->display;
    const VAProfile   profile = codec == VideoCodec::HEVC ? VAProfileHEVCMain : VAProfileH264High;
    for (const VAEntrypoint entry : {VAEntrypointEncSlice, VAEntrypointEncSliceLP}) {
        VAConfigID config = VA_INVALID_ID;
        if (vaCreateConfig(display, profile, entry, nullptr, 0, &config) != VA_STATUS_SUCCESS) continue;
        IVideoEncoder::SizeRange range{1, 1, 0, 0};
        if (auto* const hw = static_cast<AVVAAPIHWConfig*>(av_hwdevice_hwconfig_alloc(device))) {
            hw->config_id = config;
            if (AVHWFramesConstraints* sizes = av_hwdevice_get_hwframe_constraints(device, hw)) {
                range = {static_cast<uint32_t>(std::max(sizes->min_width, 1)),
                         static_cast<uint32_t>(std::max(sizes->min_height, 1)),
                         static_cast<uint32_t>(std::max(sizes->max_width, 0)),
                         static_cast<uint32_t>(std::max(sizes->max_height, 0))};
                av_hwframe_constraints_free(&sizes);
            }
            av_free(hw);
        }
        vaDestroyConfig(display, config);
        // A surface may be larger than a picture the encoder takes.
        VAConfigAttrib most[] = {{VAConfigAttribMaxPictureWidth, 0}, {VAConfigAttribMaxPictureHeight, 0}};
        if (vaGetConfigAttributes(display, profile, entry, most, 2) == VA_STATUS_SUCCESS) {
            const auto lower = [](uint32_t& to, uint32_t value) {
                if (value != 0 && value != VA_ATTRIB_NOT_SUPPORTED && (to == 0 || value < to)) to = value;
            };
            lower(range.max_width, most[0].value);
            lower(range.max_height, most[1].value);
        }
        if (range.max_width >= range.min_width && range.max_height >= range.min_height) return range;
    }
    return std::nullopt;
}

}  // namespace

struct VaapiEncoder::Gpu {
    std::shared_ptr<GpuDevice>               device;
    Nv12Draw                                 draw;
    std::vector<std::shared_ptr<GpuTexture>> slots;
    Owned<AVBufferRef>                       display, pool;
    Owned<AVFrame>                           surface;       // the one the encoder reads
    std::shared_ptr<GpuTexture>              luma, chroma;  // its memory
    Owned<AVCodecContext>                    encoder;
    Owned<AVPacket>                          packet;
};

VaapiEncoder::VaapiEncoder()  = default;
VaapiEncoder::~VaapiEncoder() = default;

void VaapiEncoder::Close() { gpu_.reset(); }

void VaapiEncoder::Fault(const std::string& what, int status) {
    fault_reason_ = status ? what + "  (" + AvText(status) + ")" : what;
    fault_code_   = status ? what + ":" + std::to_string(status) : what;
    faulted_.store(true, std::memory_order_release);
}

bool VaapiEncoder::OpenFailed(const std::string& what, int status) {
    Fault(what, status);
    if (!nonfatal_open_) die(fault_reason_.c_str());
    Log::Warn("encoder open failed  %s", fault_reason_.c_str());
    return false;
}

bool VaapiEncoder::TryOpen(GpuDevice* device, uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps,
                           uint32_t keyframe_sec, const EncoderOptions& options) {
    nonfatal_open_ = true;
    return Open(device, width, height, fps, bitrate_kbps, keyframe_sec, options);
}

bool VaapiEncoder::Fits(uint32_t width, uint32_t height) {
    size_limits_ = ReadSizeLimits(gpu_->display.get(), codec_);
    if (!size_limits_) return true;
    const SizeRange& r = *size_limits_;
    if (width >= r.min_width && height >= r.min_height && width <= r.max_width && height <= r.max_height) return true;
    OpenFailed("size " + std::to_string(width) + "x" + std::to_string(height) + " outside " + std::to_string(r.min_width) +
               "x" + std::to_string(r.min_height) + " to " + std::to_string(r.max_width) + "x" + std::to_string(r.max_height));
    fault_code_ = kFaultSizeOutOfRange;
    return false;
}

int VaapiEncoder::OpenCodec(const char* name, uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps,
                            uint32_t keyframe_sec, const EncoderOptions& options, bool low_power) {
    const AVCodec* const codec = avcodec_find_encoder_by_name(name);
    if (!codec) return AVERROR_ENCODER_NOT_FOUND;
    Owned<AVCodecContext> c(avcodec_alloc_context3(codec));
    if (!c) return AVERROR(ENOMEM);
    c->width         = static_cast<int>(width);
    c->height        = static_cast<int>(height);
    c->time_base     = {1, static_cast<int>(fps)};
    c->framerate     = {static_cast<int>(fps), 1};
    c->pix_fmt       = AV_PIX_FMT_VAAPI;
    c->hw_frames_ctx = av_buffer_ref(gpu_->pool.get());
    c->gop_size      = static_cast<int>(fps * keyframe_sec);
    c->max_b_frames  = 0;
    c->profile       = codec_ == VideoCodec::HEVC ? AV_PROFILE_HEVC_MAIN : AV_PROFILE_H264_HIGH;
    c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;  // the headers up front; every IDR frame has them too
    c->color_range            = AVCOL_RANGE_MPEG;
    c->colorspace             = AVCOL_SPC_BT709;
    c->color_primaries        = AVCOL_PRI_BT709;
    c->color_trc              = AVCOL_TRC_BT709;
    c->chroma_sample_location = AVCHROMA_LOC_CENTER;  // the chroma shader averages four pixels

    const bool cqp = options.rate_control == "cqp", cbr = options.rate_control == "cbr";
    if (cqp) {
        c->global_quality = std::max(static_cast<int>(options.cq), 1);  // 0 means "not set" to libavcodec
    } else {
        const int64_t bps = static_cast<int64_t>(bitrate_kbps) * 1000;
        c->bit_rate       = bps;
        c->rc_max_rate    = cbr                          ? bps
                            : options.max_bitrate_kbps > 0 ? static_cast<int64_t>(options.max_bitrate_kbps) * 1000
                                                           : bps + bps / 4;  // as the other GPU encoders
        if (c->rc_max_rate < bps) c->rc_max_rate = bps;  // libavcodec refuses less
        c->rc_buffer_size = static_cast<int>(bps);
    }
    av_opt_set(c->priv_data, "rc_mode", cqp ? "CQP" : cbr ? "CBR" : "VBR", 0);
    av_opt_set_int(c->priv_data, "async_depth", 1, 0);  // one frame in, one AU out
    av_opt_set_int(c->priv_data, "low_power", low_power ? 1 : 0, 0);
    av_opt_set(c->priv_data, "sei", "0", 0);  // no "made by" text in every key frame

    const int status = avcodec_open2(c.get(), codec, nullptr);
    if (status == 0) gpu_->encoder = std::move(c);
    return status;
}

bool VaapiEncoder::Open(GpuDevice* device, uint32_t width, uint32_t height, uint32_t fps, uint32_t bitrate_kbps,
                        uint32_t keyframe_sec, const EncoderOptions& options) {
    Close();
    gpu_     = std::make_unique<Gpu>();
    Gpu& g   = *gpu_;
    g.device = device->shared_from_this();
    if (device->Node().empty()) return OpenFailed("VAAPI needs a GPU");

    AVBufferRef* made   = nullptr;
    int          status = av_hwdevice_ctx_create(&made, AV_HWDEVICE_TYPE_VAAPI, device->Node().c_str(), nullptr, 0);
    g.display.reset(made);
    if (status < 0) return OpenFailed("the GPU's VAAPI driver won't open", status);
    codec_ = CodecFor(options.codec);
    if (!Fits(width, height)) return false;
    g.pool.reset(av_hwframe_ctx_alloc(g.display.get()));
    if (!g.pool) return OpenFailed("no memory for the encoder's surfaces");
    auto* const pool       = reinterpret_cast<AVHWFramesContext*>(g.pool->data);
    pool->format           = AV_PIX_FMT_VAAPI;
    pool->sw_format        = AV_PIX_FMT_NV12;
    pool->width            = static_cast<int>(width);
    pool->height           = static_cast<int>(height);
    status                 = av_hwframe_ctx_init(g.pool.get());
    if (status < 0) return OpenFailed("the encoder's surfaces", status);

    std::string error;
    g.surface.reset(av_frame_alloc());
    g.packet.reset(av_packet_alloc());
    const Owned<AVFrame> shared(av_frame_alloc());
    if (!g.surface || !g.packet || !shared) return OpenFailed("no memory for a frame");
    status = av_hwframe_get_buffer(g.pool.get(), g.surface.get(), 0);
    if (status < 0) return OpenFailed("an encoder surface", status);
    shared->format = AV_PIX_FMT_DRM_PRIME;
    status         = av_hwframe_map(shared.get(), g.surface.get(), AV_HWFRAME_MAP_WRITE);
    if (status < 0) return OpenFailed("sharing the encoder's surface", status);
    const auto& memory = *reinterpret_cast<const AVDRMFrameDescriptor*>(shared->data[0]);
    if (memory.nb_layers != 2 || memory.layers[0].nb_planes != 1 || memory.layers[1].nb_planes != 1)
        return OpenFailed("the encoder's surface isn't two planes");
    const auto plane = [&](int layer, GLenum format, uint32_t w, uint32_t h) {
        const AVDRMPlaneDescriptor&  p      = memory.layers[layer].planes[0];
        const AVDRMObjectDescriptor& object = memory.objects[p.object_index];
        return GpuTexture::Import(*device, format,
                                  {.fourcc   = memory.layers[layer].format,
                                   .modifier = object.format_modifier,
                                   .width    = w,
                                   .height   = h,
                                   .planes   = {{.fd     = object.fd,
                                                 .offset = static_cast<uint32_t>(p.offset),
                                                 .pitch  = static_cast<uint32_t>(p.pitch)}}},
                                  error);
    };
    g.luma = plane(0, GL_R8, width, height);
    if (g.luma) g.chroma = plane(1, GL_RG8, width / 2, height / 2);
    if (!g.chroma || !g.draw.Open(*device, error)) return OpenFailed(error);

    bool       low_power = false;
    const auto open      = [&] {
        const char* const name = codec_ == VideoCodec::HEVC ? "hevc_vaapi" : "h264_vaapi";
        low_power = false;
        status = OpenCodec(name, width, height, fps, bitrate_kbps, keyframe_sec, options, false);
        if (status >= 0) return;
        low_power = true;  // newer Intel GPUs have only this one
        if (OpenCodec(name, width, height, fps, bitrate_kbps, keyframe_sec, options, true) >= 0) status = 0;
    };
    open();
    if (status < 0 && codec_ == VideoCodec::HEVC) {
        Log::Warn("encoder  no HEVC through VAAPI here (%s), recording H.264", AvText(status).c_str());
        codec_ = VideoCodec::H264;
        if (!Fits(width, height)) return false;
        open();
    }
    if (status < 0) return OpenFailed("no VAAPI encoder opened", status);
    const AVCodecContext& c = *g.encoder;
    if (c.extradata_size <= 0) return OpenFailed("the VAAPI driver gives no codec headers");
    sequence_params_.assign(c.extradata, c.extradata + c.extradata_size);
    Log::Info("encoder  VAAPI %s %ux%u@%u on %s%s", codec_ == VideoCodec::HEVC ? "HEVC" : "H.264", width, height, fps,
              device->Node().c_str(), low_power ? ", low power" : "");
    return true;
}

bool VaapiEncoder::RegisterSlot(GpuTexture* texture, uint32_t, uint32_t) {
    if (!texture) return OpenFailed("the slot has no picture");
    gpu_->slots.push_back(texture->shared_from_this());
    return true;
}

IVideoEncoder::AccessUnit VaapiEncoder::EncodeSlot(uint32_t slot, uint32_t, uint32_t, uint64_t timestamp) {
    const auto failed = [&](const char* what, int status) {
        Fault(what, status);
        Log::Warn("encoder fault  %s", fault_reason_.c_str());
        return AccessUnit{.ok = false};
    };
    Gpu& g = *gpu_;
    g.draw.Draw(*g.slots[slot], *g.luma, *g.chroma);
    if (g.device->Lost()) return failed("the GPU was reset", 0);
    {
        const GpuUse use(*g.device);
        std::string  error;
        if (use.Ok() && GlFailed("the NV12 draw", error)) return failed(error.c_str(), 0);
    }
    g.surface->pts = static_cast<int64_t>(timestamp);
    int status     = avcodec_send_frame(g.encoder.get(), g.surface.get());
    if (status < 0) return failed("avcodec_send_frame", status);
    status = avcodec_receive_packet(g.encoder.get(), g.packet.get());
    if (status < 0) return failed("avcodec_receive_packet", status);
    return {g.packet->data, static_cast<size_t>(g.packet->size), (g.packet->flags & AV_PKT_FLAG_KEY) != 0, true};
}

void VaapiEncoder::UnlockLast() {
    if (gpu_) av_packet_unref(gpu_->packet.get());
}

}  // namespace ombra
